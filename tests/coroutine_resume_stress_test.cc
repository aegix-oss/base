#include "base/tests/resume_test_support.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <random>
#include <string_view>
#include <thread>
#include <vector>

#include "base/network/tcp_socket.h"
#include "base/network/udp_socket.h"

namespace {
using namespace std::chrono_literals;
using base::Executor;
using base::TimeDelta;
using base::coro::Task;
using Mode = base::CoroutineResumeMode;
using Peer = base::coro::SpawnScopeTestPeer;
using Clock = std::chrono::steady_clock;
constexpr auto fifo = Mode::kCorralFifo;
constexpr auto chained = Mode::kBaseChained;

struct Options {
  std::string_view mode = "mixed";
  std::string_view scenario = "quick";
  unsigned seed = 314159;
  unsigned producers = 8;
  unsigned operations = 64;
  unsigned seconds = 60;
  unsigned iterations = 1000;

  void Parse(std::string_view arg) {
    auto split = arg.find('=');
    REQUIRE(split != arg.npos);
    auto key = arg.substr(0, split);
    auto value = arg.substr(split + 1);
    if (key == "--mode") {
      REQUIRE(value == "mixed" || value == "corral_fifo" ||
              value == "base_chained");
      mode = value;
    } else if (key == "--scenario") {
      REQUIRE(value == "quick" || value == "queue" || value == "shutdown" ||
              value == "soak");
      scenario = value;
    } else {
      unsigned n = 0;
      auto end = value.data() + value.size();
      auto result = std::from_chars(value.data(), end, n);
      REQUIRE(result.ec == std::errc{} && result.ptr == end);
      if (key == "--seed") {
        seed = n;
      } else {
        REQUIRE(n > 0);
        if (key == "--producers" && n <= 32) producers = n;
        else if (key == "--seconds" && n <= 86400) seconds = n;
        else if (key == "--operations" && n <= 16384) operations = n;
        else if (key == "--iterations") iterations = n;
        else REQUIRE(false);
      }
    }
  }

  Mode Select(unsigned index) const {
    return mode == "base_chained" || (mode == "mixed" && index % 2)
               ? chained : fifo;
  }
};

Task<unsigned> Chain(unsigned depth, unsigned id) {
  if (!depth) co_return id;
  auto child = co_await Chain(depth - 1, id);
  co_return child + 1;
}

// Force a queue fallback as well as a consecutive chain in each run.
Task<void> CheckQueue(unsigned depth) {
  auto* ex = co_await corral::getExecutor();
  unsigned seen = 0;
  for (unsigned i = 0; i < 129; ++i)
    ex->schedule([&seen]() noexcept { ++seen; });
  REQUIRE(seen == 0);
  auto result = co_await Chain(depth, 1);
  REQUIRE(result == depth + 1 && seen == 129);
}

void Lifecycle(Mode mode, unsigned round) {
  Executor ex("", mode);
  bool destroyed = false;
  const bool cancel = (round & 1) != 0;
  auto run = [&]() -> Task<void> {
    struct Guard {
      bool& done;
      ~Guard() { REQUIRE(!done); done = true; }
    } guard{destroyed};
    REQUIRE(Peer::Bound(Peer::Scope(ex)) == (mode == chained));
    co_await CheckQueue(8);
    ex.Stop();
    if (cancel) {
      ex.event_loop().PostTask([&] { ex.Shutdown(); }).Detach();
      co_await ex.WaitFor(TimeDelta::Infinite());
      REQUIRE(false);
    } else {
      co_await ex.Yield();
    }
  };
  if (round & 2) {
    ex.Run(run);
  } else {
    ex.Start();
    // The owner may only stop after external submission has returned.
    std::promise<void> submitted;
    auto ready = submitted.get_future();
    ex.Spawn([&]() -> Task<void> {
      ready.wait();
      co_await run();
    });
    submitted.set_value();
    ex.Join();
  }
  REQUIRE(destroyed);
}

// One generation per connection. No borrowed storage survives async_close.
Task<void> Loopback(Executor& ex, unsigned generation) {
  base::IpAddress ip;
  REQUIRE(ip.FromString("127.0.0.1"));
  const base::SocketAddress local(ip, 0);
  auto listener = base::TcpSocket::Open(ex);
  auto client = base::TcpSocket::Open(ex);
  auto udp = base::UdpSocket::Open(ex);
  REQUIRE(listener.ok() && client.ok() && udp.ok());
  REQUIRE_OK((*listener)->Bind(local));
  REQUIRE_OK((*listener)->Listen());
  REQUIRE_OK((*udp)->Bind(local));
  std::unique_ptr<base::TcpSocket> server;
  co_await base::coro::allOf(
      [&]() -> Task<void> {
        REQUIRE_OK(co_await (*client)->async_connect(*(*listener)->LocalAddress()));
      },
      [&]() -> Task<void> {
        auto accepted = co_await (*listener)->async_accept();
        REQUIRE(accepted.ok());
        server = std::move(*accepted);
      });
  std::array<std::byte, 1200> bytes{};
  for (unsigned i = 0; i < bytes.size(); ++i)
    bytes[i] = std::byte((generation + i) % 251);
  auto sent = co_await (*client)->async_send(bytes);
  REQUIRE(sent.status.ok() && sent.bytes == bytes.size());
  size_t offset = 0;
  while (offset < bytes.size()) {
    auto data = co_await server->async_receive();
    REQUIRE(data.ok() && !data->empty() && data->size() <= bytes.size() - offset);
    REQUIRE(!std::memcmp(data->data(), bytes.data() + offset, data->size()));
    offset += data->size();
  }
  auto cancelled = co_await base::coro::anyOf(
      (*udp)->async_receive_batch(), ex.WaitFor(TimeDelta::FromMilliseconds(1)));
  REQUIRE(!std::get<0>(cancelled) && std::get<1>(cancelled));
  base::ConstBuffer view(bytes);
  const base::Datagram packet{{&view, 1}, *(*udp)->LocalAddress()};
  auto datagram = co_await (*udp)->async_send(packet);
  REQUIRE(datagram.status.ok() && datagram.bytes == bytes.size());
  auto batch = co_await (*udp)->async_receive_batch();
  REQUIRE(batch.ok() && batch->size() == 1);
  auto payload = batch->packets()[0].payload;
  REQUIRE(payload.size() == bytes.size());
  REQUIRE(!std::memcmp(payload.data(), bytes.data(), bytes.size()));
  REQUIRE_OK(co_await (*udp)->async_close());
  REQUIRE_OK(co_await server->async_close());
  REQUIRE_OK(co_await (*client)->async_close());
  REQUIRE_OK(co_await (*listener)->async_close());
}

struct Runner {
  Executor ex;
  std::atomic<unsigned long long> progress{0};
  std::atomic<unsigned> probes{0};
  std::vector<long long> latencies;
  unsigned submitted = 0;
  unsigned stalled = 0;
  unsigned last_completed = 0;

  explicit Runner(Mode mode) : ex("", mode) {
    ex.Start();
    ex.Invoke([&] { REQUIRE(Peer::Bound(Peer::Scope(ex)) == (mode == chained)); });
    ex.Spawn(CheckQueue, 32u);
    ex.Invoke([&] { Peer::CheckProgress(Peer::Scope(ex)); });
  }

  void Probe() {
    auto completed = probes.load();
    if (submitted > completed && completed == last_completed) {
      ++stalled;
      if (stalled == 5 || stalled >= 30) {
        std::cerr << "probe stalled, submitted=" << submitted
                  << " completed=" << completed << " tasks=" << progress.load()
                  << std::endl;
      }
      REQUIRE(stalled < 30);
    } else {
      stalled = 0;
    }
    last_completed = completed;
    auto generation = submitted++;
    ex.Spawn([this, generation, start = Clock::now()]() -> Task<void> {
      co_await Loopback(ex, generation);
      latencies.push_back(std::chrono::duration_cast<std::chrono::microseconds>(
                              Clock::now() - start).count());
      ++probes;
    });
  }

  void Stop() {
    ex.Stop();
    ex.Join();
    REQUIRE(probes == submitted && latencies.size() == submitted);
    if (latencies.empty()) return;
    std::sort(latencies.begin(), latencies.end());
    auto percentile = [&](size_t p) {
      return latencies[(latencies.size() * p + 99) / 100 - 1];
    };
    std::cout << "loopback_probes=" << submitted << " p95_us=" << percentile(95)
              << " p99_us=" << percentile(99) << '\n';
  }
};

void Produce(Runner& runner, unsigned seed, unsigned batch,
             Clock::time_point start, Clock::time_point end, bool soak) {
  std::mt19937 rng(seed);
  auto& ex = runner.ex;
  do {
    // Repeat a ten-minute cycle of low load, bursts, mixed work and recovery.
    auto phase = std::chrono::duration_cast<std::chrono::seconds>(
                     Clock::now() - start).count() % 600;
    bool idle = soak && (phase < 120 || phase >= 480);
    unsigned count = idle ? 1 : batch;
    // Only owner-thread callbacks write results, once per index.
    std::vector<unsigned char> done(count);
    unsigned remaining = count;
    std::promise<void> completed;
    auto ready = completed.get_future();
    auto finish = [&](unsigned id) {
      REQUIRE(Executor::Current() == &ex && done[id]++ == 0);
      ++runner.progress;
      if (--remaining == 0) completed.set_value();
    };
    for (unsigned i = 0; i < count; ++i) {
      unsigned choice = rng() % 16;
      if (soak && phase >= 120 && phase < 300) choice = 7 + choice;
      if (choice == 0) {
        ex.Invoke([&, i] { finish(i); });
      } else if (choice < 5) {
        ex.Post([&, i] { finish(i); });
      } else {
        ex.Spawn([&, i, choice]() -> Task<void> {
          auto value = co_await Chain(choice, i);
          REQUIRE(value == i + choice);
          if (choice == 5) co_await ex.Yield();
          if (choice == 6) co_await ex.WaitFor(TimeDelta::FromMilliseconds(1));
          finish(i);
        });
      }
    }
    REQUIRE(ready.wait_for(30s) == std::future_status::ready);
    ready.get();
    ex.Invoke([] {});  // All callbacks borrowing this batch have returned.
    for (auto v : done) REQUIRE(v == 1);
    if (idle) std::this_thread::sleep_for(5ms);
  } while (Clock::now() < end);
}

void Run(const Options& opt) {
  const bool mixed = opt.mode == "mixed";
  if (opt.scenario == "shutdown") {
    for (unsigned i = 0; i < opt.iterations; ++i) {
      Lifecycle(opt.Select(i), i);
      if (mixed) Lifecycle(opt.Select(i + 1), i);
    }
    return;
  }
  const unsigned order = opt.seed % 2;
  Runner first(opt.Select(order));
  std::unique_ptr<Runner> second;
  if (mixed) second = std::make_unique<Runner>(opt.Select(order + 1));
  auto start = Clock::now();
  auto end = start + std::chrono::seconds(opt.seconds);
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < opt.producers; ++i) {
    threads.emplace_back(Produce, std::ref(mixed && i % 2 ? *second : first),
                         opt.seed + i, opt.operations, start, end,
                         opt.scenario == "soak");
  }
  unsigned round = 0;
  do {
    if (opt.scenario != "queue") {
      first.Probe();
      if (second) second->Probe();
      Lifecycle(opt.Select(round), mixed ? round / 2 : round);
    }
    ++round;
    std::this_thread::sleep_until(std::min(end, Clock::now() + 1s));
  } while (Clock::now() < end);
  for (auto& t : threads) t.join();
  if (second && order) second->Stop();
  first.Stop();
  if (second && !order) second->Stop();
  REQUIRE(first.progress > 0);
  if (second && opt.producers > 1) REQUIRE(second->progress > 0);
  std::cout << "rounds=" << round << " completed=" << first.progress.load()
            << " second=" << (second ? second->progress.load() : 0) << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) opt.Parse(argv[i]);
  std::cout << "scenario=" << opt.scenario << " mode=" << opt.mode
            << " seed=" << opt.seed << " producers=" << opt.producers
            << " operations=" << opt.operations << std::endl;
  Run(opt);
}
