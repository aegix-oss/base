// Saturated, batch-one UDP loopback measurement. This is a socket benchmark,
// not a QUIC connection or a mixed task/timer benchmark.
#include "base/network/udp_socket.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

#include "base/check.h"
#include "base/examples/console_logger.h"
#include "base/executor.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"

namespace coro = base::coro;
#endif

#if BASE_UDP_BENCH_QUICHE
#include "quiche/quic/core/quic_udp_socket.h"
#endif

namespace {
using Clock = std::chrono::steady_clock;
uint16_t benchmark_port = 0;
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

struct Measurement {
  explicit Measurement(size_t count, size_t size)
      : bytes(size), latencies(count) {
    for (size_t i = 0; i < size; ++i) {
      bytes[i] = std::byte(i % 251);
    }
  }

  void Start() {
    cpu = CpuSeconds();
    begin = Clock::now();
  }

  void Sent() {
    const uint64_t sequence = received;
    std::memcpy(bytes.data(), &sequence,
                std::min(bytes.size(), sizeof(sequence)));
    packet_begin = Clock::now();
  }

  void Received(base::ConstBuffer packet) {
    BASE_CHECK(packet.size() == bytes.size());
    BASE_CHECK(std::memcmp(packet.data(), bytes.data(), bytes.size()) == 0);
    latencies.at(received++) =
        std::chrono::duration<double, std::micro>(Clock::now() - packet_begin)
            .count();
  }

  void Finish() {
    seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    cpu = CpuSeconds() - cpu;
  }

  void Print(const std::string& mode) {
    std::sort(latencies.begin(), latencies.end());
    std::cout << "{\"mode\":\"" << mode << "\",\"packets\":" << received
              << ",\"payload\":" << bytes.size()
              << ",\"address_family\":4,\"window\":1,\"local_port\":"
              << local_port << ",\"cpu_affinity\":" << benchmark_cpu
              << ",\"receive_buffer\":" << capabilities.receive_buffer_size
              << ",\"send_buffer\":" << capabilities.send_buffer_size
              << ",\"wall_seconds\":" << seconds << ",\"cpu_seconds\":" << cpu
              << ",\"cpu_us_per_packet\":" << cpu * 1e6 / received
              << ",\"pps\":" << received / seconds
              << ",\"p99_us\":" << latencies[latencies.size() * 99 / 100]
              << "}\n";
  }

  std::vector<std::byte> bytes;
  std::vector<double> latencies;
  base::SocketCapabilities capabilities;
  base::Timestamp dispatch_time;
  Clock::time_point begin, packet_begin;
  double seconds = 0, cpu = 0;
  size_t received = 0;
  uint16_t local_port = 0;
};

std::unique_ptr<base::UdpSocket> Open(base::Executor& executor,
                                      Measurement& measurement) {
  auto socket = base::UdpSocket::Open(executor);
  BASE_CHECK(socket.ok());
  base::IpAddress host;
  BASE_CHECK(host.FromString("127.0.0.1"));
  BASE_CHECK((*socket)->Bind({host, benchmark_port}).ok());
  measurement.local_port = (*socket)->LocalAddress()->port();
  measurement.capabilities = (*socket)->capabilities();
  return std::move(*socket);
}

void Callback(Measurement& measurement) {
  base::Executor executor;
  std::unique_ptr<base::UdpSocket> socket;
  base::ConstBuffer payload(measurement.bytes);
  base::Datagram packet;
  bool sent = false, received = false;
  // Both events must retire before a new send: maximum one packet in flight.
  // The receive normally arrives after the native send completion; handle the
  // opposite ordering without introducing an extra per-packet task.
  std::function<void()> advance;
  auto send = [&] {
    sent = received = false;
    measurement.Sent();
    BASE_CHECK(socket
                   ->Send(packet,
                          [&](base::DatagramSendResult result) {
                            BASE_CHECK(result.status.ok());
                            sent = true;
                            advance();
                          })
                   .ok());
  };
  advance = [&] {
    if (!sent || !received) {
      return;
    }
    if (measurement.received != measurement.latencies.size()) {
      send();
      return;
    }
    measurement.Finish();
    BASE_CHECK(socket
                   ->WaitClosed([&](base::Status result) {
                     BASE_CHECK(result.ok());
                     socket.reset();
                     executor.Stop();
                   })
                   .ok());
    socket->Close();
  };
  executor.Post([&] {
    socket = Open(executor, measurement);
    packet = {{&payload, 1}, *socket->LocalAddress()};
    BASE_CHECK(socket
                   ->StartReceive(
                       [&](base::ReceiveBatch batch) {
                         BASE_CHECK(batch.size() == 1);
                         measurement.dispatch_time =
                             batch.packets()[0].info.dispatch_time;
                         measurement.Received(batch.packets()[0].payload);
                         received = true;
                         advance();
                       },
                       [](base::Status result) { BASE_CHECK(result.ok()); })
                   .ok());
    measurement.Start();
    send();
  });
  executor.Start(true);
}

#if BASE_ENABLE_COROUTINES
void Coroutine(Measurement& measurement) {
  base::Executor executor;
  executor.Spawn([&]() -> coro::Task<void> {
    auto socket = Open(executor, measurement);
    co_await coro::try_([&]() -> coro::Task<void> {
      base::ConstBuffer payload(measurement.bytes);
      base::Datagram packet{{&payload, 1}, *socket->LocalAddress()};
      measurement.Start();
      while (measurement.received != measurement.latencies.size()) {
        measurement.Sent();
        BASE_CHECK((co_await socket->async_send(packet)).status.ok());
        auto received = co_await socket->async_receive_batch();
        BASE_CHECK(received.ok() && received->size() == 1);
        measurement.dispatch_time = received->packets()[0].info.dispatch_time;
        measurement.Received(received->packets()[0].payload);
      }
      measurement.Finish();
    }).finally([&]() -> coro::Task<void> {
      BASE_CHECK((co_await socket->async_close()).ok());
    });
    executor.Stop();
  });
  executor.Start(true);
}
#endif

#if BASE_UDP_BENCH_QUICHE
void AlignQuicheOptions(base::SocketFd fd) {
  // QUICHE enables DF and (on POSIX) TOS ancillary data by default. Restore
  // the ordinary UDP defaults used by base, so the comparison measures equal
  // metadata/offload policies instead of these different setup choices.
  auto probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BASE_CHECK(probe != base::kInvalidSocketFd);
  auto copy_option = [&](int option) {
    int value = 0;
#ifdef _WIN32
    int size = sizeof(value);
    BASE_CHECK(getsockopt(probe, IPPROTO_IP, option,
                          reinterpret_cast<char*>(&value), &size) == 0);
    BASE_CHECK(setsockopt(fd, IPPROTO_IP, option,
                          reinterpret_cast<const char*>(&value), size) == 0);
#else
    socklen_t size = sizeof(value);
    BASE_CHECK(getsockopt(probe, IPPROTO_IP, option, &value, &size) == 0);
    BASE_CHECK(setsockopt(fd, IPPROTO_IP, option, &value, size) == 0);
#endif
  };
#if defined(_WIN32)
  copy_option(IP_DONTFRAGMENT);
#elif defined(IP_MTU_DISCOVER)
  copy_option(IP_MTU_DISCOVER);
#elif defined(IP_DONTFRAGMENT)
  copy_option(IP_DONTFRAGMENT);
#elif defined(IP_DONTFRAG)
  copy_option(IP_DONTFRAG);
#endif
#ifdef _WIN32
  closesocket(probe);
#else
  close(probe);
  const int disabled = 0;
  BASE_CHECK(
      setsockopt(fd, IPPROTO_IP, IP_RECVTOS, &disabled, sizeof(disabled)) == 0);
#endif
}

class QuicheSocket final : public base::SocketEventListener {
 public:
  QuicheSocket(base::Executor& executor, Measurement& measurement)
      : executor_(executor), loop_(executor.event_loop()), m_(measurement) {
    fd_ = api_.Create(AF_INET, 1024 * 1024, 1024 * 1024);
    BASE_CHECK(fd_ != quic::kQuicInvalidSocketFd);
    AlignQuicheOptions(fd_);
    quic::QuicIpAddress host;
    BASE_CHECK(host.FromString("127.0.0.1"));
    BASE_CHECK(api_.Bind(fd_, {host, benchmark_port}));
    quic::QuicSocketAddress local;
    BASE_CHECK(local.FromSocket(fd_) == 0);
    m_.local_port = local.port();
    destination_.SetPeerAddress(local);
    info_.Set(quic::QuicUdpPacketInfoBit::PEER_ADDRESS);
    info_.Set(quic::QuicUdpPacketInfoBit::V4_SELF_IP);
    result_.packet_buffer = {buffer_.data(), buffer_.size()};
    result_.control_buffer = {control_.data(), control_.size()};
    BASE_CHECK(loop_
                   .RegisterSocket(
                       fd_,
                       base::kSocketEventReadable | base::kSocketEventWritable,
                       this)
                   .ok());
#ifdef _WIN32
    int length = sizeof(int);
    getsockopt(fd_, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<char*>(&m_.capabilities.receive_buffer_size),
               &length);
    getsockopt(fd_, SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<char*>(&m_.capabilities.send_buffer_size),
               &length);
#else
    socklen_t length = sizeof(int);
    getsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &m_.capabilities.receive_buffer_size,
               &length);
    getsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &m_.capabilities.send_buffer_size,
               &length);
#endif
    m_.Start();
    Send();
  }

  ~QuicheSocket() { BASE_CHECK(fd_ == quic::kQuicInvalidSocketFd); }

  void OnSocketEvent(base::EventLoop*, base::SocketFd,
                     base::SocketEventMask events) override {
    if (blocked_ && (events & base::kSocketEventWritable)) {
      Send();
    }
    if (!(events & base::kSocketEventReadable)) {
      return;
    }
    result_.Reset(buffer_.size());
    result_.control_buffer.buffer_len = control_.size();
    api_.ReadPacket(fd_, info_, &result_);
    if (result_.ok) {
      m_.dispatch_time = loop_.clock().Now();
      BASE_CHECK(
          result_.packet_info.HasValue(quic::QuicUdpPacketInfoBit::V4_SELF_IP));
      m_.Received({reinterpret_cast<const std::byte*>(buffer_.data()),
                   result_.packet_buffer.buffer_len});
      if (m_.received == m_.latencies.size()) {
        m_.Finish();
        BASE_CHECK(loop_.UnregisterSocket(fd_).ok());
        api_.Destroy(fd_);
        fd_ = quic::kQuicInvalidSocketFd;
        executor_.Stop();
        return;
      }
      Send();
    }
    if (!loop_.SupportsEdgeTriggered()) {
      BASE_CHECK(loop_.RearmSocket(fd_, base::kSocketEventReadable).ok());
    }
  }

 private:
  void Send() {
    m_.Sent();
    auto result =
        api_.WritePacket(fd_, reinterpret_cast<const char*>(m_.bytes.data()),
                         m_.bytes.size(), destination_);
    blocked_ = result.status == quic::WRITE_STATUS_BLOCKED;
    BASE_CHECK(result.status == quic::WRITE_STATUS_OK || blocked_);
    if (blocked_ && !loop_.SupportsEdgeTriggered()) {
      BASE_CHECK(loop_.RearmSocket(fd_, base::kSocketEventWritable).ok());
    }
  }

  base::Executor& executor_;
  base::EventLoop& loop_;
  Measurement& m_;
  quic::QuicUdpSocketApi api_;
  quic::QuicUdpSocketFd fd_;
  quic::QuicUdpPacketInfo destination_;
  quic::QuicUdpPacketInfoBitMask info_;
  quic::QuicUdpSocketApi::ReadPacketResult result_;
  std::array<char, 65535> buffer_;
  alignas(std::max_align_t) std::array<char, 512> control_;
  bool blocked_ = false;
};

void Quiche(Measurement& measurement) {
  base::Executor executor;
  std::unique_ptr<QuicheSocket> socket;
  executor.Post(
      [&] { socket = std::make_unique<QuicheSocket>(executor, measurement); });
  executor.Start(true);
}
#endif

}  // namespace

int main(int argc, char** argv) {
#ifdef __linux__
  if (const char* requested = std::getenv("BASE_UDP_BENCH_CPU")) {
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
  const size_t count = argc > 2 ? std::stoull(argv[2]) : 100000;
  const size_t size = argc > 3 ? std::stoull(argv[3]) : 1200;
  // Keep the aligned benchmark's positional layout for the shared runner.
  BASE_CHECK(argc <= 4 || std::string(argv[4]) == "1");
  BASE_CHECK(argc <= 5 || std::string(argv[5]) == "4");
  const auto port = argc > 6 ? std::stoul(argv[6]) : 0;
  BASE_CHECK(port <= 65535);
  benchmark_port = static_cast<uint16_t>(port);
  BASE_CHECK(count > 0 && count <= 10000000 && size > 0 && size <= 60000);
  Measurement measurement(count, size);
  if (mode == "callback") {
    Callback(measurement);
  }
#if BASE_ENABLE_COROUTINES
  else if (mode == "coroutine") {
    Coroutine(measurement);
  }
#endif
#if BASE_UDP_BENCH_QUICHE
  else if (mode == "quiche") {
    Quiche(measurement);
  }
#endif
  else {
    return 2;
  }
  measurement.Print(mode);
}
