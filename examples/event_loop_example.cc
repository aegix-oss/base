#include <deque>
#include <functional>
#include <string>

#include "base/event_loop.h"
#include "base/examples/support.h"

namespace {
using base::examples::Check;
struct Message {
  uint64_t sequence;
  int64_t sent_us;
};

// Follows rquic/quiche/socket.cc: drain readable, keep ET writable interest,
// resume a blocked writer on writable, and only rearm readable for non-ET
// backends.
class Endpoint : public base::SocketEventListener {
 public:
  explicit Endpoint(base::EventLoop& loop) : loop_(loop) {
    Check(loop_.SupportsEdgeTriggered(),
          "example requires persistent writable interest");
    Check(loop_
              .RegisterSocket(
                  socket.fd,
                  base::kSocketEventReadable | base::kSocketEventWritable, this)
              .ok(),
          "RegisterSocket");
  }
  ~Endpoint() override {
    retry_.Cancel();
    Check(loop_.UnregisterSocket(socket.fd).ok(), "UnregisterSocket");
  }
  void Send(Message message) {
    pending_.push_back(message);
    if (!blocked_) {
      Flush();
    }
  }
  void OnSocketEvent(base::EventLoop* loop,
                     base::SocketFd fd,
                     base::SocketEventMask events) override {
    Check(loop == &loop_ && loop->IsOnLoopThread(), "callback owner");
    if (events & base::kSocketEventReadable) {
      for (;;) {
        Message message{};
        const auto size =
            recv(fd, reinterpret_cast<char*>(&message), sizeof(message), 0);
        if (size < 0) {
          Check(base::examples::WouldBlock(), "recv");
          break;
        }
        Check(size == sizeof(message), "packet size");
        on_message(message);
      }
      if (!loop_.SupportsEdgeTriggered()) {
        Check(loop_.RearmSocket(fd, base::kSocketEventReadable).ok(),
              "RearmSocket");
      }
    }
    if (events & base::kSocketEventWritable) {
      blocked_ = false;
      Flush();
    }
  }

  base::examples::UdpSocket socket;
  sockaddr_in peer{};
  std::function<void(Message)> on_message;

 private:
  void Flush() {
    while (!pending_.empty()) {
      const auto& message = pending_.front();
      const auto size = sendto(
          socket.fd, reinterpret_cast<const char*>(&message), sizeof(message),
          0, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
      if (size < 0) {
        blocked_ = true;
        if (base::examples::WouldBlock()) {
          return;
        }
#if defined(_WIN32)
        // Like the current rquic writer: ENOBUFS does not promise FD_WRITE.
        if (WSAGetLastError() == WSAENOBUFS) {
          if (!retry_.IsPending()) {
            retry_ = loop_.PostDelayedTask(
                [this] {
                  blocked_ = false;
                  Flush();
                },
                base::TimeDelta::FromMilliseconds(retry_ms_));
            retry_ms_ = std::min(32, retry_ms_ * 2);
          }
          return;
        }
#endif
        Check(false, "sendto");
      }
      Check(size == sizeof(message), "partial UDP send");
      pending_.pop_front();
      retry_ms_ = 1;
    }
  }
  base::EventLoop& loop_;
  std::deque<Message> pending_;
  bool blocked_ = false;
  int retry_ms_ = 1;
  base::ScopedDelayedTask retry_;
};
}  // namespace

int main(int argc, char** argv) {
  base::examples::InstallConsoleLogger();
  const int rounds = argc > 1 ? std::stoi(argv[1]) : 500;
  Check(rounds > 0, "positive rounds required");
  base::examples::Network network;
  auto created = base::CreateEventLoop();
  Check(created.ok(), "CreateEventLoop");
  auto loop = std::move(*created);
  Check(loop->Bind().ok(), "Bind");
  {
    Endpoint client(*loop), server(*loop);
    client.peer = server.socket.address;
    server.peer = client.socket.address;
    uint64_t received = 0, echoed = 0, immediate = 0, delayed = 0, ticks = 0;
    base::examples::Samples rtt, late;
    server.on_message = [&](Message message) {
      Check(message.sequence == echoed++, "server sequence/loss");
      server.Send(message);
    };
    client.on_message = [&](Message message) {
      Check(message.sequence == received++, "client sequence/loss");
      rtt.Add(loop->clock().Now().ToMicroseconds() - message.sent_us);
    };
    Check(base::IsFailedPrecondition(
              loop->RearmSocket(client.socket.fd, base::kSocketEventReadable)),
          "ET backend rejects rearm");
    auto timer = loop->CreateTimer([&] { ++ticks; });
    Check(timer.ok(), "CreateTimer");
    for (int round = 0; round < rounds; ++round) {
      const auto target = received + 16;
      for (uint64_t sequence = received; sequence < target; ++sequence) {
        loop->PostTask([&, sequence] {
              ++immediate;
              client.Send({sequence, loop->clock().Now().ToMicroseconds()});
            })
            .Detach();
      }
      const auto due =
          loop->clock().Now() + base::TimeDelta::FromMicroseconds(250);
      loop->PostDelayedTask(
              [&, due] {
                ++delayed;
                late.Add((loop->clock().Now() - due).ToMicroseconds());
              },
              base::TimeDelta::FromMicroseconds(250))
          .Detach();
      Check((*timer)->SetDeadline(due).ok(), "Timer set");
      // Exercise cancellation/rearm alongside live UDP, without executing
      // victims.
      auto victim =
          loop->PostDelayedTask([] { Check(false, "cancelled task"); },
                                base::TimeDelta::FromMicroseconds(100));
      victim.Cancel();
      (*timer)->Cancel();
      Check((*timer)->SetDeadline(due).ok(), "Timer rearm after cancel");
      const auto limit = loop->clock().Now() + base::TimeDelta::FromSeconds(5);
      while (received < target || delayed <= static_cast<uint64_t>(round) ||
             ticks <= static_cast<uint64_t>(round)) {
        Check(loop->clock().Now() < limit, "mixed workload timeout");
        Check(loop->RunOnce(base::TimeDelta::FromMilliseconds(10)).ok(),
              "RunOnce");
      }
    }
    Check(received == uint64_t{16} * rounds && immediate == received &&
              echoed == received && delayed == static_cast<uint64_t>(rounds) &&
              ticks == delayed,
          "final counters");
    (*timer)->Cancel();
    std::cout << "mixed_example,packets_echoed=" << received
              << ",ordinary=" << immediate << ",delayed=" << delayed
              << ",timer=" << ticks << ",cancelled=" << rounds;
    rtt.Print("rtt");
    late.Print("delayed_late");
    std::cout << '\n';
  }  // Destroy endpoints and timer on the owner before closing the loop.
  Check(loop->Close().ok(), "Close");
}
