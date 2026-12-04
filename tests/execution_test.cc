#include "base/tests/test_support.h"

#include <thread>
#include <vector>

#include "absl/time/clock.h"

namespace {
// Record the logical wait deadline without relying on OS scheduling precision.
class RecordingLoop : public base::EventLoop {
 public:
  RecordingLoop() : EventLoop(*base::Clock::Get()) {}
  ~RecordingLoop() override { CloseSockets(); }
  bool SupportsEdgeTriggered() const override { return true; }
  void WakeUp() override {}
  base::NativeHandle native_handle() const override { return {}; }
  const char* wait_mechanism() const override { return "recording"; }
  base::Timestamp waited, entered;
  int waits = 0;

 private:
  absl::Status Wait(base::Timestamp deadline) override {
    waited = deadline;
    entered = clock().Now();
    ++waits;
    return absl::OkStatus();
  }
  absl::Status AddSocketWatch(base::SocketFd,
                              uint64_t,
                              base::SocketEventMask) override {
    return absl::UnimplementedError("test has no sockets");
  }
  absl::Status RemoveSocketWatch(base::SocketFd, uint64_t) override {
    return absl::OkStatus();
  }
};

void WaitHints() {
  RecordingLoop loop;
  REQUIRE(!loop.RegisterExecution(nullptr).ok());
  REQUIRE(!loop.UnregisterExecution(123456));
  int calls = 0;
  auto id = loop.RegisterExecution([&] {
    REQUIRE(loop.IsOnLoopThread());
    ++calls;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(id.ok() && *id != 0);
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(calls == 2 && loop.waits == 1 && loop.waited.IsInfinite());
  REQUIRE(loop.UnregisterExecution(*id));
  REQUIRE(!loop.UnregisterExecution(*id));
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(calls == 2);

  for (auto hint :
       {base::TimeDelta::Zero(), base::TimeDelta::FromMicroseconds(-1)}) {
    auto zero = loop.RegisterExecution([&] {
      ++calls;
      return hint;
    });
    REQUIRE(zero.ok());
    const int before = calls;
    REQUIRE_OK(loop.RunOnce());
    REQUIRE(calls == before + 2 && loop.waited <= loop.entered);
    REQUIRE(loop.UnregisterExecution(*zero));
  }
  // Callback runtime is part of its hint budget, even if it uses up all of it.
  auto finite = loop.RegisterExecution([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(4));
    return base::TimeDelta::FromMilliseconds(1);
  });
  REQUIRE(finite.ok());
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(loop.waited < loop.entered);
  REQUIRE(loop.UnregisterExecution(*finite));

  auto long_hint =
      loop.RegisterExecution([] { return base::TimeDelta::FromSeconds(30); });
  auto short_hint =
      loop.RegisterExecution([] { return base::TimeDelta::FromSeconds(10); });
  REQUIRE(long_hint.ok() && short_hint.ok());
  auto timer = loop.CreateTimer([] { REQUIRE(false); });
  REQUIRE(timer.ok());
  const auto due = loop.clock().Now() + base::TimeDelta::FromSeconds(5);
  REQUIRE_OK((*timer)->SetDeadline(due));
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(loop.waited == due);
  (*timer)->Cancel();
  const auto before_hints = loop.clock().Now();
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(loop.waited >= before_hints + base::TimeDelta::FromSeconds(10));
  REQUIRE(loop.waited <= loop.entered + base::TimeDelta::FromSeconds(10));
  const auto before = loop.clock().Now();
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::FromSeconds(2)));
  REQUIRE(loop.waited >= before + base::TimeDelta::FromSeconds(2));
  REQUIRE(loop.waited <= loop.entered + base::TimeDelta::FromSeconds(2));
  bool ran = false;
  loop.PostTask([&] { ran = true; }).Detach();
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(ran && loop.waited == base::Timestamp::Zero());
}

void SnapshotAndLifetime() {
  RecordingLoop loop;
  std::vector<int> order;
  uint64_t later = 0, self = 0;
  auto resource = std::make_shared<int>(17);
  std::weak_ptr<int> weak = resource;
  auto first = loop.RegisterExecution([&, resource] {
    order.push_back(1);
    REQUIRE(loop.UnregisterExecution(self));
    REQUIRE(loop.UnregisterExecution(later));
    REQUIRE(!weak.expired() && *resource == 17);
    auto added = loop.RegisterExecution([&] {
      order.push_back(3);
      return base::TimeDelta::Infinite();
    });
    REQUIRE(added.ok());
    return base::TimeDelta::Infinite();
  });
  REQUIRE(first.ok());
  self = *first;
  auto second = loop.RegisterExecution([&] {
    order.push_back(2);
    return base::TimeDelta::Infinite();
  });
  REQUIRE(second.ok());
  later = *second;
  resource.reset();
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(order == std::vector<int>({1, 3}) && weak.expired());
  loop.StopAcceptingTasks();
  REQUIRE(!loop.RegisterExecution([] { return base::TimeDelta::Zero(); }).ok());
  REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
  REQUIRE(order == std::vector<int>({1, 3, 3, 3}));
}

void RealWakeAndProgress() {
  auto loop = NewLoop();
  bool posted = false;
  int calls = 0;
  uint64_t id = 0;
  auto execution = loop->RegisterExecution([&] {
    REQUIRE(loop->IsOnLoopThread());
    ++calls;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(execution.ok());
  id = *execution;
  // Infinite hints must permit blocking, while a producer can interrupt it.
  std::thread producer([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(10));
    loop->PostTask([&] {
          posted = true;
          REQUIRE(loop->UnregisterExecution(id));
        })
        .Detach();
  });
  RunUntil(*loop, [&] { return posted; });
  producer.join();
  REQUIRE(calls >= 2);
  const int after_unregister = calls;
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(calls == after_unregister);

  bool awakened = false;
  auto finite = loop->RegisterExecution([&] {
    awakened = true;
    return base::TimeDelta::FromMilliseconds(5);
  });
  REQUIRE(finite.ok());
  const auto start = loop->clock().Now();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(50)));
  std::cout << "execution finite hint=5000us actual_run_us="
            << (loop->clock().Now() - start).ToMicroseconds() << '\n';
  REQUIRE(awakened);
  REQUIRE(loop->UnregisterExecution(*finite));

  auto keep =
      loop->RegisterExecution([] { return base::TimeDelta::Infinite(); });
  REQUIRE(keep.ok());
  std::thread wake([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(10));
    loop->WakeUp();
  });
  REQUIRE_OK(loop->RunOnce());
  wake.join();
  loop->StopAcceptingTasks();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(loop->UnregisterExecution(*keep));
}
void AdditionalWaitHints() {
  RecordingLoop loop;
  std::vector<base::Timestamp> entered, returned;
  auto first =
      loop.RegisterExecution([] { return base::TimeDelta::FromSeconds(20); });
  auto second = loop.RegisterExecution([&] {
    REQUIRE(loop.IsOnLoopThread());
    entered.push_back(loop.clock().Now());
    SleepFor(base::TimeDelta::FromMilliseconds(2));
    returned.push_back(loop.clock().Now());
    return base::TimeDelta::FromSeconds(1);
  });
  REQUIRE(first.ok() && second.ok());
  const auto before = loop.clock().Now();
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(entered.size() == 2);
  REQUIRE(loop.waited >= before + base::TimeDelta::FromSeconds(1));
  REQUIRE(loop.waited <= entered[0] + base::TimeDelta::FromSeconds(1));
  REQUIRE(loop.waited < returned[0] + base::TimeDelta::FromSeconds(1));
  REQUIRE(loop.UnregisterExecution(*first));
  REQUIRE(loop.UnregisterExecution(*second));
  auto finite =
      loop.RegisterExecution([] { return base::TimeDelta::FromSeconds(20); });
  REQUIRE(finite.ok());
  auto timer = loop.CreateTimer([] {});
  REQUIRE(timer.ok());
  const auto due = loop.clock().Now() + base::TimeDelta::FromSeconds(10);
  REQUIRE_OK((*timer)->SetDeadline(due));
  REQUIRE_OK(loop.RunOnce());
  REQUIRE(loop.waited == due);
  (*timer)->Cancel();
  REQUIRE(loop.UnregisterExecution(*finite));
  for (const auto hint :
       {base::TimeDelta::Zero(), -base::TimeDelta::FromMilliseconds(1),
        base::TimeDelta::Infinite()}) {
    int calls = 0;
    auto id = loop.RegisterExecution([&] {
      ++calls;
      return hint;
    });
    REQUIRE(id.ok());
    REQUIRE_OK(loop.RunOnce());
    REQUIRE(calls == 2);
    if (hint == base::TimeDelta::Infinite()) {
      REQUIRE(loop.waited.IsInfinite());
    } else {
      REQUIRE(loop.waited <= loop.clock().Now());
    }
    REQUIRE(loop.UnregisterExecution(*id));
    REQUIRE_OK(loop.RunOnce(base::TimeDelta::Zero()));
    REQUIRE(calls == 2);
  }
}

void RealWaitAndWake() {
  auto loop = NewLoop();
  int progress = 0, calls = 0;
  auto next = loop->clock().Now() + base::TimeDelta::FromMilliseconds(2);
  auto id = loop->RegisterExecution([&] {
    REQUIRE(loop->IsOnLoopThread());
    ++calls;
    const auto now = loop->clock().Now();
    if (now >= next && progress < 3) {
      ++progress;
      next = next + base::TimeDelta::FromMilliseconds(2);
    }
    return progress == 3 ? base::TimeDelta::Infinite()
                         : std::max(base::TimeDelta::Zero(), next - now);
  });
  REQUIRE(id.ok());
  RunUntil(*loop, [&] { return progress == 3; });
  REQUIRE(calls >= 3);
  bool task = false;
  std::thread producer([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(10));
    loop->PostTask([&] {
          REQUIRE(loop->IsOnLoopThread());
          task = true;
        })
        .Detach();
  });
  REQUIRE_OK(loop->RunOnce());
  producer.join();
  RunUntil(*loop, [&] { return task; });
  REQUIRE(loop->UnregisterExecution(*id));
  const int before = calls;
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(1)));
  REQUIRE(calls == before);
}
}  // namespace

int main() {
  WaitHints();
  AdditionalWaitHints();
  RealWaitAndWake();
  SnapshotAndLifetime();
  RealWakeAndProgress();
  std::cout
      << "execution contracts passed (negative-hint log is intentional)\n";
}
