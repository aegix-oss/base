#include "base/examples/support.h"
#include "base/tests/test_support.h"

#include <algorithm>
#include <array>
#include <thread>

namespace {
using base::kSocketEventReadable;
using base::examples::UdpSocket;

void WaitAndWake() {
  auto loop = NewLoop();
  REQUIRE(loop->native_handle() == nullptr);
  for (int i = 0; i < 16; ++i) {
    const auto start = loop->clock().Now();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMicroseconds(100)));
    REQUIRE(loop->clock().Now() - start >=
            base::TimeDelta::FromMicroseconds(100));
  }
  int fired = 0;
  auto timer = loop->CreateTimer([&] { ++fired; });
  REQUIRE(timer.ok());
  (*timer)->SetDeadline(loop->clock().Now() +
                        base::TimeDelta::FromMilliseconds(20));
  bool posted = false;
  std::thread producer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    loop->PostTask([&] {
          posted = true;
          (*timer)->SetDeadline(loop->clock().Now() +
                                base::TimeDelta::FromMicroseconds(200));
        })
        .Detach();
  });
  RunUntil(*loop, [&] { return fired == 1 && posted; });
  producer.join();
  (*timer)->SetDeadline(loop->clock().Now() +
                        base::TimeDelta::FromMicroseconds(100));
  (*timer)->Cancel();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(2)));
  REQUIRE(fired == 1);
  // Infinite waiting must be interruptible without relying on an old arm.
  std::thread wake([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    loop->WakeUp();
  });
  REQUIRE_OK(loop->RunOnce());
  wake.join();
}

void PollConsumesWake() {
  auto loop = NewLoop();
  for (int i = 0; i < 20; ++i) {
    loop->WakeUp();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    // A wake observed by an ordinary poll must not force the next otherwise
    // idle finite wait to return immediately on the same control signal.
    const auto start = loop->clock().Now();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMicroseconds(200)));
    REQUIRE(loop->clock().Now() >=
            start + base::TimeDelta::FromMicroseconds(200));
  }
}

void TimerAcrossPolls() {
  auto loop = NewLoop();
  int fired = 0;
  base::Timestamp due;
  auto timer = loop->CreateTimer([&] {
    REQUIRE(loop->clock().Now() >= due);
    ++fired;
  });
  REQUIRE(timer.ok());
  for (int i = 0; i < 20; ++i) {
    due = loop->clock().Now() + base::TimeDelta::FromHours(1);
    REQUIRE_OK((*timer)->SetDeadline(due));
    // Interrupt the native wait, leaving a future arm across ordinary polls.
    loop->WakeUp();
    REQUIRE_OK(loop->RunOnce());
    for (int j = 0; j < 3; ++j) {
      loop->PostTask([] {}).Detach();
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    }
    const int before = fired;
    due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(200);
    REQUIRE_OK((*timer)->SetDeadline(due));
    RunUntil(*loop, [&] { return fired == before + 1; });

    due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(100);
    REQUIRE_OK((*timer)->SetDeadline(due));
    loop->WakeUp();
    REQUIRE_OK(loop->RunOnce());
    loop->PostTask([&] { (*timer)->Cancel(); }).Detach();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    const int after_cancel = fired;
    // A stale native notification may remain, but cannot fire a cancelled
    // callback or prevent the next finite deadline from waking the loop.
    Sleep(2);
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    bool done = false;
    loop->PostDelayedTask([&] { done = true; },
                          base::TimeDelta::FromMicroseconds(200))
        .Detach();
    RunUntil(*loop, [&] { return done; });
    REQUIRE(fired == after_cancel);
  }
}

struct HotSocket : base::SocketEventListener {
  UdpSocket socket;
  int received = 0;
  void Send() {
    const char byte = 'x';
    REQUIRE(sendto(socket.fd, &byte, 1, 0,
                   reinterpret_cast<const sockaddr*>(&socket.address),
                   sizeof(socket.address)) == 1);
  }
  void OnSocketEvent(base::EventLoop*,
                     base::SocketFd fd,
                     base::SocketEventMask events) override {
    REQUIRE(events & kSocketEventReadable);
    char byte;
    REQUIRE(recv(fd, &byte, 1, 0) == 1 && byte == 'x');
    ++received;
    // Deliberately restore readiness to exercise fairness among hot sockets.
    Send();
  }
};

void CapacityAndFairness() {
  std::array<HotSocket, base::WfmoEventLoop::kMaxSockets> sockets;
  HotSocket extra;
  auto loop = NewLoop();
  for (auto& entry : sockets) {
    REQUIRE_OK(
        loop->RegisterSocket(entry.socket.fd, kSocketEventReadable, &entry));
    entry.Send();
  }
  const auto full =
      loop->RegisterSocket(extra.socket.fd, kSocketEventReadable, &extra);
  REQUIRE(absl::IsResourceExhausted(full));
  // Every iteration starts with a control signal. Socket priority and
  // round-robin ordering must still service all 62 peers, while the common
  // scheduler keeps tasks/timers progressing under continuous readiness.
  int tasks = 0;
  int timers = 0;
  auto timer = loop->CreateTimer([&] { ++timers; });
  REQUIRE(timer.ok());
  for (int i = 0; i < 256; ++i) {
    loop->PostTask([&] { ++tasks; }).Detach();
    REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now()));
    loop->WakeUp();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(10)));
  }
  REQUIRE(tasks == 256 && timers == 256);
  REQUIRE(std::all_of(sockets.begin(), sockets.end(),
                      [](const auto& entry) { return entry.received >= 3; }));
  REQUIRE_OK(loop->UnregisterSocket(sockets[0].socket.fd));
  REQUIRE_OK(
      loop->RegisterSocket(extra.socket.fd, kSocketEventReadable, &extra));
  extra.Send();
  RunUntil(*loop, [&] { return extra.received != 0; });
  const int removed_count = sockets[0].received;
  for (int i = 0; i < 64; ++i) {
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
  REQUIRE(sockets[0].received == removed_count);
}

void HandleLifetime() {
  {
    auto warm = NewLoop();
  }
  DWORD before = 0, after = 0;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &before));
  for (int i = 0; i < 100; ++i) {
    HotSocket socket;
    auto loop = NewLoop();
    REQUIRE_OK(
        loop->RegisterSocket(socket.socket.fd, kSocketEventReadable, &socket));
    socket.Send();
    loop->PostDelayedTask([] {}, base::TimeDelta::FromMicroseconds(100))
        .Detach();
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMicroseconds(200)));
    // Leave both a watch and possibly signaled timer for destructor cleanup.
  }
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &after));
  REQUIRE(after <= before + 2);
}
}  // namespace

int main() {
  base::examples::Network network;
  REQUIRE(!base::CreateEventLoop(static_cast<base::EventLoopType>(99)).ok());
  WaitAndWake();
  PollConsumesWake();
  TimerAcrossPolls();
  CapacityAndFairness();
  HandleLifetime();
}
