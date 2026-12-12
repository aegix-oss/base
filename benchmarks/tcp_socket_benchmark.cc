// Equal-work, single-connection TCP loopback transfer. Both modes send one
// block to completion, then receive that block (possibly through several
// reads).
#include "base/network/tcp_socket.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

#include "base/examples/console_logger.h"
#include "base/executor.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"

namespace coro = base::coro;
#endif

namespace {
using Clock = std::chrono::steady_clock;
int benchmark_cpu = -1;

double CpuSeconds() {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  BASE_CHECK(
      GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user));
  auto ticks = [](FILETIME value) {
    return (uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
  };
  return double(ticks(kernel) + ticks(user)) / 10000000.0;
#else
  rusage usage{};
  BASE_CHECK(getrusage(RUSAGE_SELF, &usage) == 0);
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000000.0;
#endif
}

struct Transfer {
  base::Executor executor;
  std::unique_ptr<base::TcpSocket> listener, sender, receiver;
  std::vector<std::byte> payload;
  const size_t blocks;
  size_t round = 0, offset = 0, closed = 0;
  double cpu = 0, seconds = 0;
  Clock::time_point begin;
  std::function<void()> phase_finished;
  static constexpr size_t kWarmup = 128;

  Transfer(size_t count, size_t size)
      : payload(size, std::byte{42}), blocks(count) {}

  std::unique_ptr<base::TcpSocket> Open() {
    auto result = base::TcpSocket::Open(executor);
    BASE_CHECK(result.ok());
    return std::move(*result);
  }

  void Prepare() {
    listener = Open();
    sender = Open();
    base::IpAddress host;
    BASE_CHECK(host.FromString("127.0.0.1"));
    BASE_CHECK(listener->Bind({host, 0}).ok());
    BASE_CHECK(listener->Listen().ok());
  }

  void BeginBlock() {
    offset = 0;
    if (round == kWarmup) {
      cpu = CpuSeconds();
      begin = Clock::now();
    }
  }

  void Received(base::ConstBuffer bytes) {
    BASE_CHECK(!bytes.empty() && bytes.size() <= payload.size() - offset);
    BASE_CHECK(
        !std::memcmp(bytes.data(), payload.data() + offset, bytes.size()));
    offset += bytes.size();
  }

  bool FinishedBlock() {
    if (++round != blocks + kWarmup) return false;
    seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    cpu = CpuSeconds() - cpu;
    return true;
  }

  void SendBlock() {
    BeginBlock();
    BASE_CHECK(sender
                   ->Send(payload,
                          [this](base::SocketTransferResult result) {
                            BASE_CHECK(result.status.ok() &&
                                       result.bytes == payload.size());
                            ReceiveBlock();
                          })
                   .ok());
  }

  void ReceiveBlock() {
    BASE_CHECK(receiver
                   ->Receive([this](base::TcpSocket::ReceiveResult result) {
                     BASE_CHECK(result.ok());
                     Received(*result);
                     if (offset != payload.size())
                       ReceiveBlock();
                     else if (!FinishedBlock())
                       SendBlock();
                     else if (phase_finished)
                       phase_finished();
                     else
                       Close();
                   })
                   .ok());
  }

  void Close() {
    for (auto* socket : {listener.get(), sender.get(), receiver.get()}) {
      BASE_CHECK(socket
                     ->WaitClosed([this](base::Status result) {
                       BASE_CHECK(result.ok());
                       if (++closed == 3) executor.Stop();
                     })
                     .ok());
      socket->Close();
    }
  }

  void Callback() {
    size_t connected = 0;
    executor.Post([&] {
      Prepare();
      BASE_CHECK(listener
                     ->Accept([&](base::TcpSocket::AcceptResult result) {
                       BASE_CHECK(result.ok());
                       receiver = std::move(*result);
                       if (++connected == 2) SendBlock();
                     })
                     .ok());
      BASE_CHECK(sender
                     ->Connect(*listener->LocalAddress(),
                               [&](base::Status result) {
                                 BASE_CHECK(result.ok());
                                 if (++connected == 2) SendBlock();
                               })
                     .ok());
    });
    executor.Start(true);
  }

#if BASE_ENABLE_COROUTINES
  void Coroutine(size_t paired_rounds = 0) {
    executor.Spawn([&]() -> coro::Task<void> {
      Prepare();
      co_await coro::try_([&]() -> coro::Task<void> {
        co_await coro::allOf(
            [&]() -> coro::Task<void> {
              BASE_CHECK(
                  (co_await sender->async_connect(*listener->LocalAddress()))
                      .ok());
            },
            [&]() -> coro::Task<void> {
              auto accepted = co_await listener->async_accept();
              BASE_CHECK(accepted.ok());
              receiver = std::move(*accepted);
            });
        // Reuse the exact connection/flow when pairing APIs. On Linux, random
        // ports can otherwise steer receive processing to different RPS CPUs.
        for (size_t phase = 0; phase < (paired_rounds ? 2 * paired_rounds : 1);
             ++phase) {
          round = 0;
          const bool callback =
              paired_rounds && ((phase % 2) == ((phase / 2) % 2));
          if (callback) {
            coro::Event finished;
            phase_finished = [&] { finished.trigger(); };
            SendBlock();
            co_await finished;
            // Retire the callback before its captured Event leaves scope.
            co_await executor.Yield();
            phase_finished = {};
          } else {
            do {
              BeginBlock();
              auto sent = co_await sender->async_send(payload);
              BASE_CHECK(sent.status.ok() && sent.bytes == payload.size());
              do {
                auto received = co_await receiver->async_receive();
                BASE_CHECK(received.ok());
                Received(*received);
              } while (offset != payload.size());
            } while (!FinishedBlock());
          }
          if (paired_rounds)
            Print(callback ? "callback" : "coroutine",
                  static_cast<int>(phase / 2));
        }
      }).finally([&]() -> coro::Task<void> {
        if (receiver) BASE_CHECK((co_await receiver->async_close()).ok());
        BASE_CHECK((co_await sender->async_close()).ok());
        BASE_CHECK((co_await listener->async_close()).ok());
      });
      executor.Stop();
    });
    executor.Start(true);
  }
#endif

  void Print(const std::string& mode, int paired_round = -1) const {
    const double mib = double(blocks) * payload.size() / (1024 * 1024);
    std::cout << "{\"mode\":\"" << mode << "\",\"blocks\":" << blocks
              << ",\"block_bytes\":" << payload.size()
              << ",\"cpu_affinity\":" << benchmark_cpu
              << ",\"wall_seconds\":" << seconds << ",\"cpu_seconds\":" << cpu
              << ",\"cpu_us_per_mib\":" << cpu * 1e6 / mib
              << ",\"mib_per_second\":" << mib / seconds
              << ",\"paired\":" << (paired_round >= 0 ? "true" : "false")
              << ",\"round\":" << paired_round << "}\n";
  }
};

}  // namespace

int main(int argc, char** argv) {
#ifdef __linux__
  if (const char* requested = std::getenv("BASE_TCP_BENCH_CPU")) {
    benchmark_cpu = std::stoi(requested);
    BASE_CHECK(benchmark_cpu >= 0 && benchmark_cpu < CPU_SETSIZE);
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(benchmark_cpu, &cpus);
    BASE_CHECK(sched_setaffinity(0, sizeof(cpus), &cpus) == 0);
  }
#endif
  base::examples::InstallConsoleLogger();
  const std::string mode = argc > 1 ? argv[1] : "callback";
  const size_t blocks = argc > 2 ? std::stoull(argv[2]) : 100000;
  const size_t bytes = argc > 3 ? std::stoull(argv[3]) : 16384;
  if (!blocks || blocks > 100000000 || !bytes || bytes > 65535) return 2;
  Transfer transfer(blocks, bytes);
  if (mode == "callback") transfer.Callback();
#if BASE_ENABLE_COROUTINES
  else if (mode == "coroutine")
    transfer.Coroutine();
  else if (mode == "paired") {
    const size_t rounds = argc > 4 ? std::stoull(argv[4]) : 8;
    if (!rounds || rounds > 100) return 2;
    transfer.Coroutine(rounds);
    return 0;
  }
#endif
  else
    return 2;
  transfer.Print(mode);
}
