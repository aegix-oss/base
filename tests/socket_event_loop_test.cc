#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "base/tests/test_support.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
constexpr auto kRead = base::kSocketEventReadable;
constexpr auto kWrite = base::kSocketEventWritable;

bool WouldBlock() {
#if defined(_WIN32)
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

class Socket {
 public:
  explicit Socket(int type = SOCK_DGRAM) : fd(socket(AF_INET, type, 0)) {
    REQUIRE(fd != base::kInvalidSocketFd);
  }
  ~Socket() {
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
  }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  void Nonblocking() {
#if defined(_WIN32)
    u_long value = 1;
    REQUIRE(ioctlsocket(fd, FIONBIO, &value) == 0);
#else
    REQUIRE(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
#endif
  }
  sockaddr_in Bind() {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
            0);
#if defined(_WIN32)
    int size = sizeof(address);
#else
    socklen_t size = sizeof(address);
#endif
    REQUIRE(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    return address;
  }
  base::SocketFd fd;
};

class Listener : public base::SocketEventListener {
 public:
  void OnSocketEvent(base::EventLoop* loop, base::SocketFd fd,
                     base::SocketEventMask events) override {
    REQUIRE(loop->IsOnLoopThread());
    ++calls;
    if (events & kWrite) {
      ++writes;
    }
    if (callback) {
      callback(loop, fd, events);
    }
  }
  int calls = 0;
  int writes = 0;
  std::function<void(base::EventLoop*, base::SocketFd, base::SocketEventMask)>
      callback;
};

void SendDatagram(Socket& sender, const sockaddr_in& address) {
  const char payload[] = "read by listener";
  REQUIRE(sendto(sender.fd, payload, sizeof(payload), 0,
                 reinterpret_cast<const sockaddr*>(&address),
                 sizeof(address)) == sizeof(payload));
}

void DrainDatagrams(base::SocketFd fd, int& received) {
  char buffer[128];
  for (;;) {
    const auto size = recv(fd, buffer, sizeof(buffer), 0);
    if (size < 0) {
      REQUIRE(WouldBlock());
      return;
    }
    REQUIRE(size == sizeof("read by listener"));
    REQUIRE(std::memcmp(buffer, "read by listener", size) == 0);
    ++received;
  }
}

void TestDatagramsAndLifetime() {
  Socket receiver, sender;
  const auto address = receiver.Bind();
  receiver.Nonblocking();
  Listener listener;
  int received = 0;
  listener.callback = [&](auto*, auto fd, auto events) {
    if (events & kRead) {
      DrainDatagrams(fd, received);
    }
  };
  auto loop = NewLoop();
  REQUIRE(loop->SupportsEdgeTriggered());
  REQUIRE(!loop->RegisterSocket(base::kInvalidSocketFd, kRead, &listener).ok());
  REQUIRE(!loop->RegisterSocket(receiver.fd, 0, &listener).ok());
  REQUIRE(!loop->RegisterSocket(receiver.fd, kRead, nullptr).ok());
  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead | kWrite, &listener));
  REQUIRE(base::IsAlreadyExists(
      loop->RegisterSocket(receiver.fd, kRead, &listener)));
  REQUIRE(base::IsFailedPrecondition(loop->RearmSocket(receiver.fd, kRead)));
  RunUntil(*loop, [&] { return listener.writes > 0; });
  // Check idle edge-triggered behavior before generating any I/O. Incoming UDP
  // data may queue another native notification containing writable readiness,
  // even if the listener drained the data in the preceding callback.
  const int writes = listener.writes;
  for (int i = 0; i < 4; ++i) {
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(2)));
  }
  REQUIRE(listener.writes == writes);
  for (int burst = 1; burst <= 2; ++burst) {
    SendDatagram(sender, address);
    SendDatagram(sender, address);
    RunUntil(*loop, [&] { return received == burst * 2; });
  }
  REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
  REQUIRE(base::IsNotFound(loop->UnregisterSocket(receiver.fd)));

  // Old queued notifications must not reach the replacement on the same fd.
  Listener replacement;
  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead, &listener));
  REQUIRE_OK(loop->ArtificiallyNotifyEvent(receiver.fd, kWrite));
  const int old_calls = listener.calls;
  REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead, &replacement));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.calls == old_calls && replacement.calls == 0);
  replacement.callback = [&](auto* owner, auto fd, auto) {
    if (replacement.calls == 1) {
      REQUIRE_OK(owner->ArtificiallyNotifyEvent(fd, kWrite));
    } else {
      REQUIRE_OK(owner->UnregisterSocket(fd));
    }
  };
  REQUIRE_OK(loop->ArtificiallyNotifyEvent(receiver.fd, kWrite));
  REQUIRE(replacement.calls == 0);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(replacement.calls == 1);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(replacement.calls == 2);

  // Destruction from inside a callback is legal after unregistering.
  auto self = std::make_unique<Listener>();
  self->callback = [&](auto* owner, auto fd, auto) {
    REQUIRE_OK(owner->UnregisterSocket(fd));
    self.reset();
  };
  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead, self.get()));
  REQUIRE_OK(loop->ArtificiallyNotifyEvent(receiver.fd, kRead));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(!self);

  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead, &listener));
  loop->StopAcceptingTasks();
  REQUIRE(!loop->RegisterSocket(sender.fd, kRead, &listener).ok());
  REQUIRE_OK(loop->ArtificiallyNotifyEvent(receiver.fd, kWrite));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.calls == old_calls + 1);
  // Loop destruction detaches remaining watches before the sockets close.
}

void TestExpiredWaitAfterReadiness() {
  Socket receiver, sender;
  const auto address = receiver.Bind();
  receiver.Nonblocking();
  auto loop = NewLoop();
  Listener listener;
  int received = 0;
  listener.callback = [&](auto*, auto fd, auto events) {
    if (events & kRead) {
      const int before = received;
      DrainDatagrams(fd, received);
      if (received != before && received % 2 == 0) {
        // Let the preceding finite native wait expire inside a socket callback.
        // Its queued notification must not fire the replacement logical timer.
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
    }
  };
  REQUIRE_OK(loop->RegisterSocket(receiver.fd, kRead, &listener));
  for (int iteration = 0; iteration < 10; ++iteration) {
    for (int packet = 0; packet < 2; ++packet) {
      const int expected = received + 1;
      SendDatagram(sender, address);
      RunUntil(*loop, [&] { return received == expected; });
    }
    auto due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    int fired = 0;
    auto timer = loop->CreateTimer([&] {
      REQUIRE(loop->clock().Now() >= due);
      ++fired;
    });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(due));
    int ordinary = 0, delayed = 0;
    std::thread producer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      loop->PostTask([&] {
            ++ordinary;
            (*timer)->Cancel();
            due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(2);
            REQUIRE_OK((*timer)->SetDeadline(due));
            const auto delayed_due =
                loop->clock().Now() + base::TimeDelta::FromMicroseconds(100);
            loop->PostDelayedTask(
                    [&, delayed_due] {
                      REQUIRE(loop->clock().Now() >= delayed_due);
                      ++delayed;
                    },
                    base::TimeDelta::FromMicroseconds(100))
                .Detach();
          })
          .Detach();
    });
    RunUntil(*loop,
             [&] { return ordinary == 1 && delayed == 1 && fired == 1; });
    producer.join();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    REQUIRE(ordinary == 1 && delayed == 1 && fired == 1);
  }
  REQUIRE_OK(loop->UnregisterSocket(receiver.fd));
}

void TestManySockets() {
  Socket sender;
  std::vector<std::unique_ptr<Socket>> sockets;
#if defined(BASE_TEST_WFMO)
  std::array<Listener, base::WfmoEventLoop::kMaxSockets> listeners;
#else
  std::array<Listener, 96> listeners;
#endif
  int received = 0;
  auto loop = NewLoop();
  bool timer_fired = false;
  auto timer = loop->PostDelayedTask([&] { timer_fired = true; },
                                     base::TimeDelta::FromMicroseconds(500));
  int executions = 0;
  auto execution = loop->RegisterExecution([&] {
    ++executions;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(execution.ok());
  for (auto& listener : listeners) {
    auto socket = std::make_unique<Socket>();
    const auto address = socket->Bind();
    socket->Nonblocking();
    listener.callback = [&](auto*, auto fd, auto events) {
      if (events & kRead) {
        DrainDatagrams(fd, received);
      }
    };
    REQUIRE_OK(loop->RegisterSocket(socket->fd, kRead, &listener));
    SendDatagram(sender, address);
    sockets.push_back(std::move(socket));
  }
  int ordinary = 0, next_turn = 0;
  for (int i = 0; i < 4096; ++i) {
    loop->PostTask([&] {
          ++ordinary;
          loop->PostTask([&] { ++next_turn; }).Detach();
        })
        .Detach();
  }
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(ordinary == 4096 && next_turn == 0 && executions > 0);
  RunUntil(*loop, [&] {
    return received == listeners.size() && timer_fired && next_turn == 4096;
  });
  REQUIRE(executions > 0);
  REQUIRE(loop->UnregisterExecution(*execution));
  for (const auto& socket : sockets) {
    REQUIRE_OK(loop->UnregisterSocket(socket->fd));
  }
  // Exercise removal while native/helper notifications may still be in flight.
  for (int i = 0; i < 64; ++i) {
    REQUIRE_OK(loop->RegisterSocket(sockets[0]->fd, kWrite, &listeners[0]));
    REQUIRE_OK(loop->UnregisterSocket(sockets[0]->fd));
  }
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
}

// TCP supplies reproducible send backpressure; QUICHE's production path is UDP.
void TestWritableReenable() {
  Socket server(SOCK_STREAM), client(SOCK_STREAM), peer(SOCK_STREAM);
  const auto address = server.Bind();
  REQUIRE(listen(server.fd, 1) == 0);
  REQUIRE(connect(client.fd, reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) == 0);
#if defined(_WIN32)
  closesocket(peer.fd);
#else
  close(peer.fd);
#endif
  peer.fd = accept(server.fd, nullptr, nullptr);
  REQUIRE(peer.fd != base::kInvalidSocketFd);
  client.Nonblocking();
  peer.Nonblocking();
  const int size = 4096;
  REQUIRE(setsockopt(client.fd, SOL_SOCKET, SO_SNDBUF,
                     reinterpret_cast<const char*>(&size), sizeof(size)) == 0);
  Listener listener;
  auto loop = NewLoop();
  REQUIRE_OK(loop->RegisterSocket(client.fd, kWrite, &listener));
  RunUntil(*loop, [&] { return listener.writes != 0; });
  char buffer[65536]{};
  for (int round = 0; round < 2; ++round) {
    size_t sent = 0;
    for (;;) {
      const auto count = send(client.fd, buffer, sizeof(buffer), 0);
      if (count < 0) {
        REQUIRE(WouldBlock());
        break;
      }
      REQUIRE(count > 0);
      sent += count;
      REQUIRE(sent < 64 * 1024 * 1024);
    }
    REQUIRE(sent > 0);
    const int writes = listener.writes;
    size_t drained = 0;
    int ordinary = 0, delayed = 0, timer_fired = 0;
    loop->PostTask([&] { ++ordinary; }).Detach();
    auto delayed_task = loop->PostDelayedTask(
        [&] { ++delayed; }, base::TimeDelta::FromMicroseconds(100));
    auto timer = loop->CreateTimer([&] { ++timer_fired; });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now() +
                                     base::TimeDelta::FromMicroseconds(250)));
    auto cancelled = loop->PostDelayedTask(
        [] { REQUIRE(false); }, base::TimeDelta::FromMicroseconds(100));
    cancelled.Cancel();
    RunUntil(*loop, [&] {
      for (;;) {
        const auto count = recv(peer.fd, buffer, sizeof(buffer), 0);
        if (count < 0) {
          REQUIRE(WouldBlock());
          break;
        }
        REQUIRE(count > 0);
        drained += count;
      }
      return drained == sent && listener.writes > writes && ordinary == 1 &&
             delayed == 1 && timer_fired == 1;
    });
  }
  REQUIRE_OK(loop->UnregisterSocket(client.fd));
}

// Exercise the shared per-event one-shot contract without inventing a fourth
// production backend. All three current OS backends use persistent interests.
class LevelLoop : public base::EventLoop {
 public:
  LevelLoop() : EventLoop(*base::Clock::Get()) { REQUIRE_OK(Bind()); }

  ~LevelLoop() override { REQUIRE_OK(Close()); }
  bool SupportsEdgeTriggered() const override { return false; }
  void WakeUp() override { ++wakes; }
  base::NativeHandle native_handle() const override { return {}; }
  const char* wait_mechanism() const override { return "test"; }
  void Emit(base::SocketEventMask events) { NotifySocketEvent(1, id_, events); }
  base::SocketEventMask armed = 0;
  int wakes = 0;

 private:
  base::Status Wait(base::Timestamp) override { return base::OkStatus(); }
  base::Status AddSocketWatch(base::SocketFd, uint64_t id,
                              base::SocketEventMask events) override {
    id_ = id;
    armed = events;
    return base::OkStatus();
  }
  base::Status UpdateSocketWatch(base::SocketFd, uint64_t id,
                                 base::SocketEventMask events) override {
    REQUIRE(id == id_);
    armed = events;
    return base::OkStatus();
  }
  base::Status RemoveSocketWatch(base::SocketFd, uint64_t id) override {
    REQUIRE(id == id_);
    armed = 0;
    return base::OkStatus();
  }
  uint64_t id_ = 0;
};

void TestPerEventRearm() {
  Listener listener;
  LevelLoop loop;
  REQUIRE_OK(loop.RegisterSocket(1, kRead | kWrite, &listener));
  loop.Emit(kRead);
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.calls == 1 && loop.armed == kWrite);
  loop.Emit(kRead);
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.calls == 1);
  REQUIRE_OK(loop.RearmSocket(1, kRead));
  REQUIRE(loop.armed == (kRead | kWrite));
  listener.callback = [&](auto* owner, auto fd, auto) {
    REQUIRE_OK(owner->RearmSocket(fd, kRead));
  };
  loop.Emit(kRead);
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.calls == 2 && loop.armed == (kRead | kWrite));
  loop.Emit(kWrite);
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(listener.writes == 1 && loop.armed == kRead);
  int tasks = 0;
  loop.PostTask([&] { ++tasks; }).Detach();
  REQUIRE_OK(loop.ArtificiallyNotifyEvent(1, kRead));
  REQUIRE(loop.wakes == 0);
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(tasks == 1 && listener.calls == 4);
}
}  // namespace

int main() {
#if defined(_WIN32)
  WSADATA data;
  REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
  TestDatagramsAndLifetime();
  TestExpiredWaitAfterReadiness();
  TestManySockets();
  TestWritableReenable();
  TestPerEventRearm();
#if defined(_WIN32)
  WSACleanup();
#endif
  std::cout << "socket readiness and lifetime passed\n";
}
