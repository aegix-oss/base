#include <array>
#include "base/check.h"
#include "base/coroutine/this_coro.h"
#include "base/executor.h"

#include "base/coroutine/coroutine.h"

namespace coro = base::coro;

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "base/tests/executor_test_support.h"
#include "base/tests/test_support.h"

using namespace std::chrono_literals;
using base::TimeDelta;

template <class T>
T Await(std::future<T>& future) {
  REQUIRE(future.wait_for(5s) == std::future_status::ready);
  return future.get();
}
template <class F>
void LogicError(F&& f) {
  try {
    f();
    REQUIRE(false);
  } catch (const std::logic_error&) {
  }
}

struct OnExit {
  base::Executor& executor;
  bool& destroyed;
  ~OnExit() {
    REQUIRE(executor.IsCurrent());
    REQUIRE(base::Executor::Current() == &executor);
    destroyed = true;
  }
};

coro::Task<std::unique_ptr<int>> Child(base::Executor& executor) {
  co_await executor.Yield();
  co_return std::make_unique<int>(42);
}

coro::Task<int> CheckOperandTask(base::Executor& executor) {
  co_await executor.Yield();
  co_return 42;
}

coro::Task<int> ImmediateChild(int& progress) {
  REQUIRE(progress == 256);
  co_return 42;
}

coro::Task<void> CheckReadyQueue() {
  auto* runner = co_await corral::getExecutor();
  int progress = 0;
  // Exercise growth as well as the common non-full queue. None of these
  // callbacks may reenter us, and the child must start behind all of them.
  for (int i = 0; i < 256; ++i) {
    runner->runSoon([&progress]() noexcept { ++progress; });
  }
  REQUIRE(progress == 0);
  const auto result = co_await ImmediateChild(progress);
  REQUIRE(result == 42);
}

void Basics(base::CoroutineResumeMode mode, bool current_thread) {
  base::Executor executor("", mode);
  std::vector<int> order;
  bool done = false;
  const auto caller = std::this_thread::get_id();
  auto entry = [&] {
    executor.Spawn(
        [&, owned = std::make_unique<int>(7)](
            std::unique_ptr<int> argument) -> coro::Task<void> {
          REQUIRE(executor.IsCurrent());
          REQUIRE((std::this_thread::get_id() == caller) == current_thread);
          REQUIRE(*owned == 7 && *argument == 8);
          order.push_back(1);
          executor.event_loop().PostTask([&] { order.push_back(2); }).Detach();
          co_await executor.Yield();
          order.push_back(3);
          REQUIRE(*owned ==
                  7);  // Coroutine-lambda captures stay alive across awaits.
          auto value = co_await Child(executor);
          REQUIRE(*value == 42);
          co_await CheckReadyQueue();
          BASE_CHECK_EQ(co_await CheckOperandTask(executor), 42);
          auto& loop = executor.event_loop();
          auto deadline = loop.clock().Now() + TimeDelta::FromMilliseconds(2);
          co_await executor.WaitUntil(deadline);
          REQUIRE(loop.clock().Now() >= deadline);
          auto wait = executor.WaitFor(TimeDelta::FromMilliseconds(2));
          co_await executor.WaitFor(TimeDelta::FromMilliseconds(2));
          const auto started = loop.clock().Now();
          co_await std::move(wait);
          REQUIRE(loop.clock().Now() - started >=
                  TimeDelta::FromMilliseconds(2));
          co_await executor.WaitFor(TimeDelta::Zero());
          co_await executor.WaitFor(TimeDelta::FromMilliseconds(-1));
          co_await executor.WaitUntil(loop.clock().Now());
          bool bad_deadline = false;
          try {
            co_await executor.WaitUntil(base::Timestamp::Zero());
          } catch (const std::runtime_error&) {
            bad_deadline = true;
          }
          REQUIRE(bad_deadline);
          bad_deadline = false;
          try {
            co_await executor.WaitUntil(base::Timestamp::FromMicroseconds(-1));
          } catch (const std::runtime_error&) {
            bad_deadline = true;
          }
          REQUIRE(bad_deadline);
          done = true;
        },
        std::make_unique<int>(8));
    // Stop must drain roots accepted by a running Executor.
    executor.Stop();
  };
  if (current_thread) {
    executor.Run(entry);
  } else {
    RunOnWorker(executor, entry);
  }
  executor.Join();
  REQUIRE(done);
  REQUIRE((order == std::vector<int>{1, 2, 3}));
  DebugSubmissionRejected(
      [&] { executor.Spawn([]() -> coro::Task<void> { co_return; }); });
}

coro::Task<void> LongWait(base::Executor& executor,
                          bool& destroyed,
                          bool& continued) {
  OnExit guard{executor, destroyed};
  co_await executor.WaitUntil(base::Timestamp::Infinite());
  continued = true;
}

void Combiners(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool destroyed = false, continued = false, done = false;
  int children = 0;
  executor.Run([&]() -> coro::Task<void> {
    auto result =
        co_await coro::anyOf(LongWait(executor, destroyed, continued),
                             executor.WaitFor(TimeDelta::FromMilliseconds(1)));
    REQUIRE(!std::get<0>(result) && std::get<1>(result));
    REQUIRE(destroyed && !continued);
    // Past deadlines enter the same ordinary-task snapshot.
    const auto same_deadline = executor.event_loop().clock().Now();
    auto simultaneous = co_await coro::anyOf(executor.WaitUntil(same_deadline),
                                             executor.WaitUntil(same_deadline));
    REQUIRE(bool(std::get<0>(simultaneous)) != bool(std::get<1>(simultaneous)));
    // Delay the next turn so both positive-delay tasks are extracted into the
    // same timer-ready batch; cancelling the loser must invalidate its entry.
    executor.event_loop()
        .PostTask([] { std::this_thread::sleep_for(5ms); })
        .Detach();
    auto timers =
        co_await coro::anyOf(executor.WaitFor(TimeDelta::FromMilliseconds(1)),
                             executor.WaitFor(TimeDelta::FromMilliseconds(1)));
    REQUIRE(bool(std::get<0>(timers)) != bool(std::get<1>(timers)));
    auto [a, b] = co_await coro::allOf(Child(executor), Child(executor));
    REQUIRE(*a == 42 && *b == 42);
    CORRAL_WITH_NURSERY(nursery) {
      auto ready = co_await nursery.start(
          [&](coro::TaskStarted<int> started) -> coro::Task<void> {
            started(17);
            co_await executor.Yield();
            ++children;
          });
      REQUIRE(ready == 17);
      nursery.start([&]() -> coro::Task<void> {
        co_await executor.WaitFor(TimeDelta::FromMilliseconds(1));
        ++children;
      });
      co_return coro::join;
    };
    done = true;
    executor.Stop();
  });
  REQUIRE(done && children == 2);
}

void TaskGroups(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    int result = 0;
    co_await coro::RunTaskGroup(
        [&, value = std::make_unique<int>(42)](coro::TaskGroup& group)
            -> coro::Task<void> {
          group.Spawn([&]() -> coro::Task<void> {
            co_await executor.Yield();
            group.Spawn([&]() -> coro::Task<void> {
              result = *value;
              co_return;
            });
          });
          co_return;
        });
    REQUIRE(result == 42);

    // Finishing the last probe must not bypass the confirmation wait.
    coro::Event confirmed;
    bool probe_done = false, received = false;
    co_await coro::RunTaskGroup([&](auto& group) -> coro::Task<void> {
      group.Spawn([&]() -> coro::Task<void> {
        probe_done = true;
        executor.Post([&] {
          REQUIRE(probe_done && !received);
          confirmed.trigger();
        });
        co_return;
      });
      co_await confirmed;
      received = true;
      group.Cancel();
    });
    REQUIRE(received);

    bool destroyed = false, continued = false;
    co_await coro::RunTaskGroup([&](auto& group) -> coro::Task<void> {
      group.Spawn(LongWait, std::ref(executor), std::ref(destroyed),
                  std::ref(continued));
      co_await executor.Yield();
      group.Cancel();
    });
    REQUIRE(destroyed && !continued);

    destroyed = false;
    struct ChildError {};
    try {
      co_await coro::RunTaskGroup([&](auto& group) -> coro::Task<void> {
        group.Spawn(LongWait, std::ref(executor), std::ref(destroyed),
                    std::ref(continued));
        group.Spawn([&]() -> coro::Task<void> {
          co_await executor.Yield();
          throw ChildError{};
        });
        co_return;
      });
      REQUIRE(false);
    } catch (const ChildError&) {
      REQUIRE(destroyed && !continued);
    }

    destroyed = false;
    coro::Event ready;
    auto race = co_await coro::anyOf(
        coro::RunTaskGroup([&](auto& group) -> coro::Task<void> {
          group.Spawn([&]() -> coro::Task<void> {
            OnExit guard{executor, destroyed};
            ready.trigger();
            co_await executor.WaitUntil(base::Timestamp::Infinite());
            continued = true;
          });
          co_return;
        }),
        ready);
    REQUIRE(!std::get<0>(race) && std::get<1>(race));
    REQUIRE(destroyed && !continued);
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void Cancellation(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  executor.Start();
  bool destroyed = false, continued = false;
  std::promise<void> entered;
  auto ready = entered.get_future();
  executor.Spawn([&]() -> coro::Task<void> {
    OnExit guard{executor, destroyed};
    entered.set_value();
    co_await executor.WaitFor(TimeDelta::Infinite());
    continued = true;
  });
  Await(ready);
  executor.Shutdown();
  executor.Join();
  REQUIRE(destroyed && !continued);

  base::Executor yielding("", mode);
  destroyed = false;
  yielding.Run([&]() -> coro::Task<void> {
    OnExit guard{yielding, destroyed};
    yielding.Shutdown();
    co_await yielding.Yield();
    continued = true;
  });
  REQUIRE(destroyed && !continued);
}

// Emulate an I/O cancellation that needs a later completion notification.
// It uses EventLoop directly, as an external corral awaiter would.
struct AsyncCancel {
  base::EventLoop& loop;
  base::ScopedDelayedTask task;
  bool await_ready() const noexcept { return false; }
  void await_suspend(coro::Handle handle) {
    task = loop.PostDelayedTask([handle] { handle.resume(); },
                                TimeDelta::FromSeconds(60));
  }
  bool await_cancel(coro::Handle handle) noexcept {
    task.Cancel();
    task = loop.PostDelayedTask([handle] { handle.resume(); },
                                TimeDelta::FromMilliseconds(1));
    return false;
  }
  std::false_type await_must_resume() const noexcept { return {}; }
  void await_resume() const noexcept {}
};

void AsyncShutdown(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  executor.Start();
  std::promise<void> entered, blocked, release;
  auto ready = entered.get_future();
  auto blocking = blocked.get_future();
  auto gate = release.get_future();
  bool destroyed = false, continued = false, victim = false;
  executor.Spawn([&]() -> coro::Task<void> {
    OnExit guard{executor, destroyed};
    entered.set_value();
    co_await AsyncCancel{executor.event_loop(), {}};
    continued = true;
  });
  Await(ready);
  executor.Post([&] {
    blocked.set_value();
    gate.wait();
  });
  Await(blocking);
  // Definitely belongs to a later EventLoop turn than the blocked callback.
  executor.Post([&] { victim = true; });
  executor.Spawn([&]() -> coro::Task<void> {
    victim = true;
    co_return;
  });
  executor.Shutdown();
  release.set_value();
  executor.Join();
  REQUIRE(destroyed && !continued && !victim);
}

void Exceptions(base::CoroutineResumeMode mode, bool current_thread) {
  base::Executor executor("", mode);
  bool destroyed = false, continued = false;
  auto entry = [&] {
    executor.Spawn(LongWait, std::ref(executor), std::ref(destroyed),
                   std::ref(continued));
    executor.Spawn([&]() -> coro::Task<void> {
      co_await executor.Yield();
      throw std::runtime_error("root failure");
    });
  };
  try {
    if (current_thread) {
      executor.Run(entry);
    } else {
      RunOnWorker(executor, entry);
    }
    executor.Join();
    REQUIRE(false);
  } catch (const std::runtime_error& error) {
    REQUIRE(std::string_view(error.what()) == "root failure");
  }
  REQUIRE(destroyed && !continued);
}

void Boundaries(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  LogicError([&] { (void)executor.Yield(); });
  LogicError([&] { (void)executor.WaitFor(TimeDelta::Zero()); });
  LogicError([&] { (void)executor.WaitUntil(base::Timestamp::Infinite()); });
  executor.Start();
  LogicError([&] { (void)executor.Yield(); });
  LogicError([&] { (void)executor.WaitFor(TimeDelta::Zero()); });
  executor.Stop();
  executor.Join();

  base::Executor cancelled("", mode);
  auto value = std::make_shared<int>(1);
  std::weak_ptr<int> weak = value;
  DebugSubmissionRejected(
      [&] { cancelled.Spawn([value]() -> coro::Task<void> { co_return; }); });
  value.reset();
  cancelled.Shutdown();
  REQUIRE(weak.expired());
}

void ConcurrentSpawnThenStop(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  executor.Start();
  std::atomic<int> accepted{0};
  int completed = 0;
  std::vector<std::thread> producers;
  for (int thread = 0; thread < 4; ++thread) {
    producers.emplace_back([&] {
      for (int i = 0; i < 300; ++i) {
        executor.Spawn([&]() -> coro::Task<void> {
          co_await executor.Yield();
          ++completed;
        });
        ++accepted;
      }
    });
  }
  for (auto& producer : producers) {
    producer.join();
  }
  REQUIRE(accepted == 1200);
  executor.Stop();
  executor.Join();
  REQUIRE(completed == accepted.load());
}

coro::Task<base::Executor*> CurrentChild() {
  auto& executor = co_await base::this_coro::executor;
  REQUIRE(executor.IsCurrent());
  REQUIRE(base::Executor::Current() == &executor);
  co_await executor.Yield();
  co_await executor.WaitFor(TimeDelta::FromMilliseconds(1));
  auto& resumed = co_await base::this_coro::executor;
  REQUIRE(&resumed == &executor);
  co_return &executor;
}

coro::Task<void> CurrentWork() {
  auto& executor = co_await base::this_coro::executor;
  REQUIRE(executor.IsCurrent());
  REQUIRE(co_await CurrentChild() == &executor);
  CORRAL_WITH_NURSERY(nursery) {
    nursery.start([]() -> coro::Task<void> {
      auto* expected = base::Executor::Current();
      REQUIRE(co_await CurrentChild() == expected);
    });
    co_return coro::join;
  };
  REQUIRE(base::Executor::Current() == &executor);
}

void CurrentWithoutArguments(base::CoroutineResumeMode mode) {
  REQUIRE(base::Executor::Current() == nullptr);
  LogicError([] { base::this_coro::executor.await_resume(); });
  for (bool current_thread : {true, false}) {
    base::Executor executor("", mode);
    if (current_thread) {
      executor.Run([&]() -> coro::Task<void> {
        co_await CurrentWork();
        executor.Stop();
      });
    } else {
      executor.Start();
      executor.Spawn(CurrentWork);
      executor.Stop();
    }
    executor.Join();
    REQUIRE(base::Executor::Current() == nullptr);
  }

  base::Executor first("", mode), second;
  first.Start();
  second.Start();
  for (auto* expected : {&first, &second}) {
    expected->Spawn([expected]() -> coro::Task<void> {
      auto& executor = co_await base::this_coro::executor;
      REQUIRE(&executor == expected);
      REQUIRE(co_await CurrentChild() == expected);
    });
  }
  first.Stop();
  second.Stop();
  first.Join();
  second.Join();
  LogicError([] { base::this_coro::executor.await_resume(); });
}

coro::Task<void> QueuedYield(base::Executor& executor,
                             bool& destroyed,
                             bool& continued) {
  OnExit guard{executor, destroyed};
  co_await executor.Yield();
  continued = true;
}

void CancelQueuedYield(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  executor.Run([&]() -> coro::Task<void> {
    for (int i = 0; i != 64; ++i) {
      bool destroyed = false, continued = false;
      coro::Event interrupt;
      executor.event_loop().PostTask([&] { interrupt.trigger(); }).Detach();
      auto result = co_await coro::anyOf(
          QueuedYield(executor, destroyed, continued), interrupt.get());
      REQUIRE(!std::get<0>(result) && std::get<1>(result));
      REQUIRE(destroyed && !continued);
      // The cancelled callback is still in the frozen batch after its coroutine
      // frame has been destroyed. Drain it and reuse queue slots repeatedly.
      co_await executor.Yield();
      REQUIRE(!continued);
    }
    executor.Stop();
  });
}

corral::Task<void> FrameOwnedCapture(std::shared_ptr<int> capture) {
  REQUIRE(*capture == 7);
  co_return;
}
corral::Task<void> LargeOwnedFrame(std::array<char, 8192> payload,
                                   std::shared_ptr<int> capture) {
  REQUIRE(payload.front() == 1 && payload.back() == 2 && *capture == 7);
  co_return;
}
void FrameAllocationLifetime() {
  int destroyed = 0;
  auto make_capture = [&] {
    return std::shared_ptr<int>(new int(7), [&](int* p) {
      ++destroyed;
      delete p;
    });
  };
  corral::Task<void> survivor;
  std::thread([&] { survivor = FrameOwnedCapture(make_capture()); }).join();
  REQUIRE(destroyed == 0);
  survivor = {};
  REQUIRE(destroyed == 1);
  // Construct this TLS holder before the frame cache; its destructor must
  // still safely release a frame after the thread's cache has been destroyed.
  std::thread([&] {
    thread_local corral::Task<void> late;
    late = FrameOwnedCapture(make_capture());
  }).join();
  REQUIRE(destroyed == 2);
  {
    std::array<char, 8192> payload{};
    payload.front() = 1;
    payload.back() = 2;
    auto large = LargeOwnedFrame(payload, make_capture());
  }
  REQUIRE(destroyed == 3);
}

int main() {
  FrameAllocationLifetime();
  for (auto mode : {base::CoroutineResumeMode::kCorralFifo,
                    base::CoroutineResumeMode::kBaseChained}) {
    CancelQueuedYield(mode);
    CurrentWithoutArguments(mode);
    Basics(mode, true);
    Basics(mode, false);
    Combiners(mode);
    TaskGroups(mode);
    Cancellation(mode);
    AsyncShutdown(mode);
    Exceptions(mode, true);
    Exceptions(mode, false);
    Boundaries(mode);
    ConcurrentSpawnThenStop(mode);
  }
}
