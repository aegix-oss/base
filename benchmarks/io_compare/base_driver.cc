#include "common.h"

#include "base/executor.h"
#include "base/network/tcp_socket.h"
#include "base/network/udp_socket.h"
#include "base_options.h"
#include "workload.h"

namespace {
using namespace io_compare;

void Check(const base::Status& status) {
  if (!status.ok()) {
    throw std::runtime_error(status.ToString());
  }
}

class BaseAdapter {
 public:
  template <class T>
  using Task = base::coro::Task<T>;
  static constexpr bool kDelayedPost = true;

  static const char* Name() { return "base"; }

  static int Version() { return 0; }

  explicit BaseAdapter(base::CoroutineResumeMode mode) : executor_("", mode) {
    // These fixed toolchains implement both clocks using the same monotonic
    // epoch. Validate that assumption before measuring; SyncClock is not used
    // by this benchmark. Do not charge two extra clock reads per Base timer.
    const auto before = std::chrono::duration_cast<std::chrono::microseconds>(
                            Clock::now().time_since_epoch())
                            .count();
    const auto now = base::Clock::Get()->Now();
    const auto after = std::chrono::duration_cast<std::chrono::microseconds>(
                           Clock::now().time_since_epoch())
                           .count();
    Require(now >= base::Timestamp::FromMicroseconds(before) &&
                now <= base::Timestamp::FromMicroseconds(after),
            "benchmark clocks must use the same monotonic epoch");
  }

  template <class F>
  void Post(F&& callback) {
    executor_.Post(std::forward<F>(callback));
  }

  template <class F>
  void Spawn(F&& callback) {
    executor_.Spawn(std::forward<F>(callback));
  }

  template <class F>
  void Run(F&& callback) {
    executor_.Run(std::forward<F>(callback));
  }

  template <class F>
  void RunCoroutine(F&& factory) {
    executor_.Run(std::forward<F>(factory));
  }

  void StartWorker() {
    executor_.Start();
    executor_.Invoke([] { PinThread(1); });
  }

  void Stop() { executor_.Stop(); }

  void Join() { executor_.Join(); }

  auto Yield() { return executor_.Yield(); }

  template <class F>
  void Delay(int ms, F&& callback) {
    delay_ = executor_.event_loop().PostDelayedTask(
        std::forward<F>(callback), base::TimeDelta::FromMilliseconds(ms));
    Require(delay_.IsValid(), "delayed task rejected");
  }

  auto AsyncDelay(int ms) {
    return executor_.WaitFor(base::TimeDelta::FromMilliseconds(ms));
  }

  base::Timestamp Deadline(Time when) {
    return base::Timestamp::FromMicroseconds(
        std::chrono::duration_cast<std::chrono::microseconds>(
            when.time_since_epoch())
            .count());
  }

  template <class F>
  void WaitUntil(Time when, F&& callback) {
    if (!timer_) {
      auto created =
          executor_.event_loop().CreateTimer(std::forward<F>(callback));
      Check(created.status());
      timer_ = std::move(*created);
    }
    Check(timer_->SetDeadline(Deadline(when)));
  }

  auto AsyncTimer(Time when) {
    if (!timer_) {
      auto created = executor_.event_loop().CreateTimer();
      Check(created.status());
      timer_ = std::move(*created);
    }
    Check(timer_->SetDeadline(Deadline(when)));
    return timer_->async_wait();
  }

  template <class F>
  Task<void> WithCleanup(F factory) {
    co_await base::coro::try_(std::move(factory))
        .finally([this]() -> Task<void> {
          if (udp_) {
            Check(co_await udp_->async_close());
            udp_.reset();
          }
          if (tcp_) {
            Check(co_await tcp_->async_close());
            tcp_.reset();
          }
          if (listener_) {
            Check(co_await listener_->async_close());
            listener_.reset();
          }
        });
  }

  template <bool Udp, class F>
  void StartNetwork(bool sender, const Options& network, F callback) {
    Open<Udp>(sender, network);
    if constexpr (Udp) {
      callback();
    } else if (sender) {
      Check(tcp_->Connect(destination_, [callback](base::Status result) {
        Check(result);
        callback();
      }));
    } else {
      Check(listener_->Accept(
          [this, callback](base::TcpSocket::AcceptResult result) {
            Check(result.status());
            tcp_ = std::move(*result);
            callback();
          }));
    }
  }

  template <bool Udp>
  Task<void> OpenNetwork(bool sender, const Options& network) {
    Open<Udp>(sender, network);
    if constexpr (!Udp) {
      if (sender) {
        Check(co_await tcp_->async_connect(destination_));
      } else {
        auto accepted = co_await listener_->async_accept();
        Check(accepted.status());
        tcp_ = std::move(*accepted);
      }
    }
    co_return;
  }

  template <bool Udp, class F>
  void Send(const std::byte* bytes, size_t size, F callback) {
    auto completion = [callback](base::SocketTransferResult result) {
      Check(result.status);
      callback(result.bytes);
    };
    if constexpr (Udp) {
      base::ConstBuffer view(bytes, size);
      Check(udp_->Send({{&view, 1}, destination_}, std::move(completion)));
    } else {
      Check(tcp_->Send({bytes, size}, std::move(completion)));
    }
  }

  template <bool Udp>
  auto AsyncSend(const std::byte* bytes, size_t size) {
    if constexpr (Udp) {
      send_view_ = {bytes, size};
      send_packet_.buffers = {&send_view_, 1};
      send_packet_.peer = destination_;
      return udp_->async_send(send_packet_);
    } else {
      return tcp_->async_send({bytes, size});
    }
  }

  static size_t Sent(const base::SocketTransferResult& result) {
    Check(result.status);
    return result.bytes;
  }

  template <bool Udp, class F>
  void Receive(F callback) {
    if constexpr (Udp) {
      Check(udp_->StartReceive(
          [callback](base::ReceiveBatch batch) {
            for (const auto& packet : batch.packets()) {
              Require(!packet.payload_truncated, "truncated UDP data");
              if (!callback(packet.payload.data(), packet.payload.size())) {
                break;
              }
            }
          },
          [](base::Status error) { Check(error); }));
    } else {
      Check(tcp_->StartReceive(
          [callback](base::ConstBuffer bytes) {
            callback(bytes.data(), bytes.size());
          },
          [](base::Status error) { Check(error); }));
    }
  }

  template <bool Udp>
  auto AsyncReceive() {
    if constexpr (Udp) {
      return udp_->async_receive_batch();
    } else {
      return tcp_->async_receive();
    }
  }

  template <bool Udp, class Result, class F>
  static void Received(const Result& result, F callback) {
    Check(result.status());
    if constexpr (Udp) {
      for (const auto& packet : result->packets()) {
        Require(!packet.payload_truncated, "truncated UDP data");
        callback(packet.payload.data(), packet.payload.size());
      }
    } else {
      callback(result->data(), result->size());
    }
  }

  void Finish() {
    closing_ = bool(udp_) + bool(tcp_) + bool(listener_);
    CloseOne(udp_);
    CloseOne(tcp_);
    CloseOne(listener_);
  }

 private:
  template <bool Udp>
  void Open(bool sender, const Options& network) {
    const base::IpAddress local(network.local);
    destination_ = base::SocketAddress(base::IpAddress(network.remote), network.port);
    base::SocketOptions options;
    options.receive_destination = base::SocketFeature::kDisabled;
    if constexpr (Udp) {
      if (network.udp_batch) {
        options.max_receive_packet_size = 1472;
        options.receive_batch_size = network.udp_batch;
      }
      auto opened = base::UdpSocket::Open(executor_, options);
      Check(opened.status());
      udp_ = std::move(*opened);
      if (network.udp_batch) {
        Require(udp_->capabilities().native_batch_receive == (network.udp_batch > 1),
                "requested UDP receive mode unavailable");
        std::cerr << "UDP_BATCH " << network.udp_batch << " max_packet=1472\n";
      }
      Check(udp_->Bind(base::SocketAddress(local, sender ? 41301 : 41302)));
      if (!sender) {
        std::cout << "LISTEN " << udp_->LocalAddress()->port() << std::endl;
      }
    } else {
      auto opened = base::TcpSocket::Open(executor_, options);
      Check(opened.status());
      if (sender) {
        tcp_ = std::move(*opened);
        Check(tcp_->Bind(base::SocketAddress(local, 0)));
      } else {
        listener_ = std::move(*opened);
        Check(listener_->Bind(base::SocketAddress(local, 0)));
        Check(listener_->Listen());
        std::cout << "LISTEN " << listener_->LocalAddress()->port()
                  << std::endl;
      }
    }
  }

  template <class Socket>
  void CloseOne(std::unique_ptr<Socket>& socket) {
    if (!socket) {
      return;
    }
    auto* owner = &socket;
    Check(socket->WaitClosed([this, owner](base::Status status) {
      Check(status);
      owner->reset();
      if (--closing_ == 0) {
        Stop();
      }
    }));
    socket->Close();
  }

  base::Executor executor_;
  std::unique_ptr<base::Timer> timer_;
  base::ScopedDelayedTask delay_;
  std::unique_ptr<base::UdpSocket> udp_;
  std::unique_ptr<base::TcpSocket> tcp_, listener_;
  base::SocketAddress destination_;
  base::ConstBuffer send_view_;
  base::Datagram send_packet_;
  int closing_ = 0;
};
}  // namespace

int main(int argc, char** argv) {
  try {
    io_compare::RunBaseBenchmark<io_compare::Workload<BaseAdapter>>(argc, argv);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
