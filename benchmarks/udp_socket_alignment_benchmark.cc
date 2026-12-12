// Actual shim-csky/QUICHE Socket versus callback UDP; no QUIC protocol runs.
#include "base/check.h"
#include "base/examples/console_logger.h"
#include "base/executor.h"
#include "base/network/udp_socket.h"
#include "rquic/quiche/socket.h"
#if BASE_UDP_HAS_MSQUIC
#include "base/benchmarks/udp_msquic_adapter.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#ifdef __linux__
#include <sched.h>
#endif
#endif

namespace {
using Clock = std::chrono::steady_clock;
int benchmark_cpu = -1;
uint16_t benchmark_port = 0;

double CpuSeconds() {
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  BASE_CHECK(
      GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user));
  auto ticks = [](FILETIME t) {
    return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  };
  return double(ticks(kernel) + ticks(user)) / 1e7;
#else
  rusage usage{};
  BASE_CHECK(getrusage(RUSAGE_SELF, &usage) == 0);
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

// Keep the reference TOS/destination options. Restore ordinary UDP DF policy
// to match base before timing, without modifying the reference receive path.
void AlignFragmentation(base::SocketFd fd) {
  auto probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BASE_CHECK(probe != base::kInvalidSocketFd);
  int value = 0;
#ifdef _WIN32
  constexpr int option = IP_DONTFRAGMENT;
  int length = sizeof(value);
#elif defined(IP_MTU_DISCOVER)
  constexpr int option = IP_MTU_DISCOVER;
  socklen_t length = sizeof(value);
#else
  constexpr int option = IP_DONTFRAG;
  socklen_t length = sizeof(value);
#endif
  BASE_CHECK(getsockopt(probe, IPPROTO_IP, option,
                        reinterpret_cast<char*>(&value), &length) == 0);
  BASE_CHECK(setsockopt(fd, IPPROTO_IP, option,
                        reinterpret_cast<const char*>(&value), length) == 0);
#ifdef _WIN32
  closesocket(probe);
#else
  close(probe);
#endif
}

#ifndef _WIN32
void AlignV6(base::SocketFd fd) {
  const int buffer_size = 1024 * 1024;
  BASE_CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size,
                        sizeof(buffer_size)) == 0);
  BASE_CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size,
                        sizeof(buffer_size)) == 0);
  const int enabled = 1;
  BASE_CHECK(setsockopt(fd, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &enabled,
                        sizeof(enabled)) == 0);
#if defined(__linux__)
  const int df = IP_PMTUDISC_WANT;
  BASE_CHECK(setsockopt(fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &df, sizeof(df)) ==
             0);
#ifdef IPV6_FLOWINFO
  const int disabled = 0;
  BASE_CHECK(setsockopt(fd, IPPROTO_IPV6, IPV6_FLOWINFO, &disabled,
                        sizeof(disabled)) == 0);
#endif
#elif defined(IPV6_DONTFRAG)
  const int df = 0;
  BASE_CHECK(setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &df, sizeof(df)) == 0);
#endif
}
#endif

// Expose the handle only to align/read socket options outside the timed region.
class ReferenceSocket final : public rquic::Socket {
 public:
  using quic::QuicDefaultPacketWriter::fd;
  using rquic::Socket::Socket;
};

class Workload : public rquic::Socket::Visitor {
 public:
  Workload(base::Executor& executor, std::string mode, size_t count,
           size_t size, size_t window, bool ipv6)
      : executor_(executor),
        mode_(std::move(mode)),
        count_(count),
        size_(size),
        window_(window),
        ipv6_(ipv6),
        payloads_(window, std::vector<std::byte>(size)),
        buffers_(window),
        packets_(window),
        received_(window),
        starts_(window),
        latencies_(count) {
    for (auto& payload : payloads_) {
      for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = std::byte(i % 251);
    }
  }

  void Start() {
    base::IpAddress host;
    BASE_CHECK(host.FromString(ipv6_ ? "::1" : "127.0.0.1"));
    if (mode_ == "rquic" || mode_ == "rquic-batch") {
      reference_ = std::make_unique<ReferenceSocket>(&executor_.event_loop());
      quic::QuicIpAddress ip;
      BASE_CHECK(ip.FromString(ipv6_ ? "::1" : "127.0.0.1"));
      BASE_CHECK(
          reference_
              ->BindLocalAddress({ip, benchmark_port}, 1024 * 1024, 1024 * 1024)
              .ok());
      reference_->set_visitor(this);
      destination_ = reference_->LocalAddress();
      if (!ipv6_) AlignFragmentation(reference_->fd());
#ifndef _WIN32
      if (ipv6_) AlignV6(reference_->fd());
#endif
#if defined(__linux__) && !defined(__ANDROID__)
      native_batch_ = true;
      if (mode_ == "rquic-batch") BASE_CHECK(reference_->EnableSendmmsgBatch());
#endif
#ifdef _WIN32
      int length = sizeof(int);
#else
      socklen_t length = sizeof(int);
#endif
      BASE_CHECK(getsockopt(reference_->fd(), SOL_SOCKET, SO_RCVBUF,
                            reinterpret_cast<char*>(&receive_buffer_),
                            &length) == 0);
      BASE_CHECK(getsockopt(reference_->fd(), SOL_SOCKET, SO_SNDBUF,
                            reinterpret_cast<char*>(&send_buffer_),
                            &length) == 0);
    }
#if BASE_UDP_HAS_MSQUIC
    else if (mode_ == "msquic" || mode_ == "msquic-batch") {
      BASE_CHECK(ipv6_);
      msquic_ = std::make_unique<UdpMsQuicAdapter>(
          executor_.event_loop(),
          [this](base::ConstBuffer packet) { Receive(packet); },
          [this] { Advance(); }, benchmark_port);
      AlignV6(msquic_->fd());
      local_ = msquic_->LocalAddress();
      socklen_t length = sizeof(int);
      BASE_CHECK(getsockopt(msquic_->fd(), SOL_SOCKET, SO_RCVBUF,
                            &receive_buffer_, &length) == 0);
      BASE_CHECK(getsockopt(msquic_->fd(), SOL_SOCKET, SO_SNDBUF, &send_buffer_,
                            &length) == 0);
#ifdef __linux__
      native_batch_ = true;
#endif
    }
#endif
    else {
      base::SocketOptions options;
      options.address_family = ipv6_ ? AF_INET6 : AF_INET;
      options.ipv6_only = false;
      // The reference Socket registers readiness even on the Windows IOCP loop.
      options.native_completion = base::SocketFeature::kDisabled;
      options.max_receive_packet_size = quic::kMaxIncomingPacketSize;
      options.receive_batch_size = mode_ == "base-recvmsg" ? 1 : 16;
#ifndef _WIN32
      options.receive_tos = base::SocketFeature::kRequired;
      if (ipv6_) options.receive_hop_limit = base::SocketFeature::kRequired;
#endif
      auto opened = base::UdpSocket::Open(executor_, options);
      BASE_CHECK(opened.ok());
      socket_ = std::move(*opened);
      BASE_CHECK(socket_->Bind({host, benchmark_port}).ok());
      // Match the reference's DF policy; public base uses ordinary UDP policy.
      // IPv6 loopback traffic does not fragment at the measured 1200 bytes.
      local_ = *socket_->LocalAddress();
      const auto caps = socket_->capabilities();
      receive_buffer_ = caps.receive_buffer_size;
      send_buffer_ = caps.send_buffer_size;
      native_batch_ = caps.native_batch_receive;
      const auto subscribed = socket_->StartReceive(
          [this](base::ReceiveBatch batch) {
            for (const auto& packet : batch.packets()) {
              BASE_CHECK(!packet.payload_truncated &&
                         !packet.control_truncated);
              BASE_CHECK(packet.info.local_address == local_);
#ifndef _WIN32
              BASE_CHECK(packet.info.tos == 0);
#endif
              Receive(packet.payload);
            }
            Advance();
          },
          [](base::Status result) { BASE_CHECK(result.ok()); });
      BASE_CHECK(subscribed.ok());
    }
    local_port_ = reference_ ? destination_.port() : local_.port();
    cpu_start_ = CpuSeconds();
    begin_ = Clock::now();
    Issue();
  }

  void ProcessPacket(const quic::QuicSocketAddress& self,
                     const quic::QuicSocketAddress&,
                     const quic::QuicReceivedPacket& packet) override {
    BASE_CHECK(self == destination_);
#ifndef _WIN32
    BASE_CHECK(packet.tos() == 0);
#endif
    Receive(
        {reinterpret_cast<const std::byte*>(packet.data()), packet.length()});
    Advance();
  }

  void OnWriteBlocked() override {}

  void OnWritable() override { IssuePending(); }

  void OnUnrecoverableError(rquic::Error error) override {
    BASE_CHECK(error.ok());
  }

  void Print() {
    BASE_CHECK(done_ && completed_ == count_);
    std::sort(latencies_.begin(), latencies_.end());
    std::cout << "{\"mode\":\"" << mode_ << "\",\"packets\":" << count_
              << ",\"address_family\":" << (ipv6_ ? 6 : 4)
              << ",\"cpu_affinity\":" << benchmark_cpu
              << ",\"payload\":" << size_ << ",\"window\":" << window_
              << ",\"receive_packet_limit\":" << quic::kMaxIncomingPacketSize
              << ",\"native_batch_receive\":"
              << (native_batch_ ? "true" : "false")
              << ",\"local_port\":" << local_port_
              << ",\"queued_send_fallbacks\":" << queued_fallbacks_
              << ",\"receive_buffer\":" << receive_buffer_
              << ",\"send_buffer\":" << send_buffer_
              << ",\"cpu_seconds\":" << cpu_ << ",\"wall_seconds\":" << wall_
              << ",\"cpu_us_per_packet\":" << cpu_ * 1e6 / count_
              << ",\"pps\":" << count_ / wall_
              << ",\"p99_us\":" << latencies_[count_ * 99 / 100] << "}\n";
  }

 private:
  void Issue() {
    round_count_ = std::min(window_, count_ - completed_);
    sent_ = read_ = issued_ = 0;
    std::fill(received_.begin(), received_.end(), false);
    for (size_t i = 0; i < round_count_; ++i) {
      const uint64_t sequence = completed_ + i;
      std::memcpy(payloads_[i].data(), &sequence, sizeof(sequence));
      buffers_[i] = payloads_[i];
    }
    if (mode_ == "base-batch") {
      for (size_t i = 0; i < round_count_; ++i) {
        packets_[i] = {{&buffers_[i], 1}, local_};
#ifndef _WIN32
        packets_[i].source_address = local_.host();
        packets_[i].tos = 0;
#endif
      }
      std::fill(starts_.begin(), starts_.begin() + round_count_, Clock::now());
      issued_ = round_count_;
      BASE_CHECK(socket_
                     ->SendBatch({packets_.data(), round_count_},
                                 [this](base::SendBatchResult result) {
                                   BASE_CHECK(result.status.ok() &&
                                              result.packets.size() ==
                                                  round_count_);
                                   for (const auto& packet : result.packets)
                                     BASE_CHECK(packet.status.ok() &&
                                                packet.bytes == size_);
                                   sent_ = round_count_;
                                   Advance();
                                 })
                     .ok());
      return;
    }
#if BASE_UDP_HAS_MSQUIC
    if (msquic_) {
      std::fill(starts_.begin(), starts_.begin() + round_count_, Clock::now());
      if (mode_ == "msquic-batch") {
        msquic_->Send({buffers_.data(), round_count_});
      } else {
        for (size_t i = 0; i < round_count_; ++i)
          msquic_->Send({&buffers_[i], 1});
      }
      issued_ = sent_ = round_count_;
      return;
    }
#endif
    IssuePending();
  }

  void IssuePending() {
    while (issued_ < round_count_) {
      auto& bytes = payloads_[issued_];
      starts_[issued_] = Clock::now();
      if (reference_) {
        auto result = reference_->WritePacket(
            reinterpret_cast<const char*>(bytes.data()), bytes.size(),
            destination_.host(), destination_, nullptr, {});
        if (quic::IsWriteBlockedStatus(result.status)) return;
        BASE_CHECK(result.status == quic::WRITE_STATUS_OK);
        ++sent_;
      } else {
        base::ConstBuffer buffer(bytes);
        base::Datagram packet{{&buffer, 1}, local_};
#ifndef _WIN32
        packet.source_address = local_.host();
        packet.tos = 0;
#endif
        if (mode_ != "base-async") {
          const auto result = socket_->Send(packet);
          if (result.status.ok()) {
            BASE_CHECK(result.bytes == size_);
            ++sent_;
            ++issued_;
            continue;
          }
          BASE_CHECK(base::IsUnavailable(result.status) ||
                     base::IsResourceExhausted(result.status));
          ++queued_fallbacks_;
        }
        BASE_CHECK(socket_
                       ->Send(packet,
                              [this](base::DatagramSendResult result) {
                                BASE_CHECK(result.status.ok() &&
                                           result.bytes == size_);
                                ++sent_;
                                Advance();
                              })
                       .ok());
      }
      ++issued_;
    }
    if (mode_ == "rquic-batch")
      BASE_CHECK(reference_->Flush().status == quic::WRITE_STATUS_OK);
  }

  void Receive(base::ConstBuffer packet) {
    BASE_CHECK(packet.size() == size_);
    uint64_t sequence;
    std::memcpy(&sequence, packet.data(), sizeof(sequence));
    BASE_CHECK(sequence >= completed_ && sequence < completed_ + round_count_);
    const size_t index = static_cast<size_t>(sequence - completed_);
    BASE_CHECK(!received_[index]);
    BASE_CHECK(std::memcmp(packet.data(), payloads_[index].data(), size_) == 0);
    received_[index] = true;
    ++read_;
    latencies_[sequence] =
        std::chrono::duration<double, std::micro>(Clock::now() - starts_[index])
            .count();
  }

  void Advance() {
    if (sent_ != round_count_ || read_ != round_count_) return;
    completed_ += round_count_;
    if (completed_ != count_) {
      Issue();
      return;
    }
    wall_ = std::chrono::duration<double>(Clock::now() - begin_).count();
    cpu_ = CpuSeconds() - cpu_start_;
    done_ = true;
    if (reference_
#if BASE_UDP_HAS_MSQUIC
        || msquic_
#endif
    ) {
      auto task = executor_.event_loop().PostTask([this] {
        reference_.reset();
#if BASE_UDP_HAS_MSQUIC
        msquic_.reset();
#endif
        executor_.Stop();
      });
      BASE_CHECK(task.IsValid());
      task.Detach();
    } else {
      BASE_CHECK(socket_
                     ->WaitClosed([this](base::Status result) {
                       BASE_CHECK(result.ok());
                       socket_.reset();
                       executor_.Stop();
                     })
                     .ok());
      socket_->Close();
    }
  }

  base::Executor& executor_;
  std::string mode_;
  size_t count_, size_, window_, completed_ = 0, round_count_ = 0;
  size_t issued_ = 0, sent_ = 0, read_ = 0;
  size_t queued_fallbacks_ = 0;
  bool ipv6_;
  std::vector<std::vector<std::byte>> payloads_;
  std::vector<base::ConstBuffer> buffers_;
  std::vector<base::Datagram> packets_;
  std::vector<bool> received_;
  std::vector<Clock::time_point> starts_;
  std::vector<double> latencies_;
  std::unique_ptr<base::UdpSocket> socket_;
  std::unique_ptr<ReferenceSocket> reference_;
#if BASE_UDP_HAS_MSQUIC
  std::unique_ptr<UdpMsQuicAdapter> msquic_;
#endif
  base::SocketAddress local_;
  quic::QuicSocketAddress destination_;
  int receive_buffer_ = 0, send_buffer_ = 0;
  uint16_t local_port_ = 0;
  bool native_batch_ = false, done_ = false;
  Clock::time_point begin_;
  double cpu_start_ = 0, cpu_ = 0, wall_ = 0;
};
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
  const std::string mode = argc > 1 ? argv[1] : "base";
  const size_t count = argc > 2 ? std::stoull(argv[2]) : 100000;
  const size_t size = argc > 3 ? std::stoull(argv[3]) : 1200;
  const size_t window = argc > 4 ? std::stoull(argv[4]) : 16;
  const bool ipv6 = argc > 5 && std::string(argv[5]) == "6";
  const auto port = argc > 6 ? std::stoul(argv[6]) : 0;
  BASE_CHECK(port <= 65535);
  benchmark_port = static_cast<uint16_t>(port);
  const bool valid_mode = mode == "base" || mode == "base-async" ||
                          mode == "base-recvmsg" || mode == "base-batch" ||
                          mode == "rquic" || mode == "rquic-batch"
#if BASE_UDP_HAS_MSQUIC
                          || mode == "msquic" || mode == "msquic-batch"
#endif
      ;
  BASE_CHECK(valid_mode);
  BASE_CHECK(count > 0 && count <= 10000000 && size >= 8 &&
             size <= quic::kMaxIncomingPacketSize);
  BASE_CHECK(window > 0 && window <= 64);
  base::Executor executor;
  Workload workload(executor, mode, count, size, window, ipv6);
  executor.Post([&] { workload.Start(); });
  executor.Start(true);
  workload.Print();
}
