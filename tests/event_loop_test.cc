#include "base/tests/test_support.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "absl/time/clock.h"

namespace {
void ClockAndTimestamp() {
  using base::Timestamp;
  const auto t = Timestamp::FromMicroseconds(100);
  // Quantize once at the input boundary, not during every timestamp operation.
  for (int64_t ticks = -8001; ticks <= 8001; ticks += 13) {
    const auto duration = base::TimeDelta::FromNanoseconds(ticks);
    const int64_t ceiling = ticks <= 0 ? ticks / 1000 : (ticks + 999) / 1000;
    REQUIRE((t + duration).ToMicroseconds() == 100 + ceiling);
  }
  for (int64_t ticks : {-4001, -4000, -3999, -1, 0, 1, 3999, 4000, 4001}) {
    const auto duration = base::TimeDelta::FromNanoseconds(ticks);
    const int64_t ceiling = ticks <= 0 ? ticks / 1000 : (ticks + 999) / 1000;
    REQUIRE((t + duration).ToMicroseconds() == 100 + ceiling);
  }
  REQUIRE(t.SaturatingAdd(base::TimeDelta::MinusInfinite()) ==
          Timestamp::Zero());
  REQUIRE(t.SaturatingAdd(base::TimeDelta::Infinite()).IsInfinite());
  REQUIRE((Timestamp::FromMicroseconds(1) +
           base::TimeDelta::FromMicroseconds(INT64_MAX - 2))
              .ToMicroseconds() == INT64_MAX - 1);
  REQUIRE((t + base::TimeDelta::FromNanoseconds(1)).ToMicroseconds() == 101);
  REQUIRE((t + base::TimeDelta::FromMicroseconds(-100)) == Timestamp::Zero());
  REQUIRE(t.SaturatingAdd(base::TimeDelta::FromMicroseconds(-101)) ==
          Timestamp::Zero());
  REQUIRE((Timestamp::FromMicroseconds(INT64_MAX - 1)
               .SaturatingAdd(base::TimeDelta::FromMicroseconds(1)))
              .IsInfinite());
  REQUIRE(base::TimeDelta::FromMilliseconds(INT64_MAX).IsInfinite());
  REQUIRE(base::TimeDelta::FromSeconds(INT64_MIN).IsMinusInfinite());
  auto* clock = base::Clock::Get();
  const auto start = clock->Now();
  for (int i = 0; i < 10000; ++i) {
    REQUIRE(clock->Now() >= start);
  }
  const auto approximate = clock->ApproximateNow();
  REQUIRE(start <= approximate && approximate <= clock->Now());
}

void TaskLifecycle() {
  auto loop = NewLoop();
  int count = 0;
  REQUIRE(!loop->PostTask(nullptr).IsValid());
  {
    auto canceled = loop->PostTask([&] { ++count; });
  }
  auto replaced = loop->PostTask([&] { count += 100; });
  replaced = loop->PostTask([&] { ++count; });
  auto capture = std::make_unique<int>(7);
  auto moved =
      loop->PostTask([p = std::move(capture), &count] { count += *p; });
  REQUIRE(moved.IsPending());
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(count == 8);
  REQUIRE(!moved.IsPending() && moved.IsValid());
  replaced.Cancel();
  auto infinite =
      loop->PostDelayedTask([&] { ++count; }, base::TimeDelta::Infinite());
  REQUIRE(infinite.IsPending());
  infinite.Cancel();
  REQUIRE(!infinite.IsPending());
  std::weak_ptr<int> weak;
  {
    auto resource = std::make_shared<int>(1);
    weak = resource;
    auto task = loop->PostTask([resource] {});
    resource.reset();
    task.Cancel();
    REQUIRE(weak.expired());
  }
  auto survivor = loop->PostDelayedTask([] {}, base::TimeDelta::FromHours(1));
  loop.reset();
  REQUIRE(!survivor.IsPending());
  survivor.Cancel();
}

#if defined(__linux__)
void WaitDeadlineBoundaries() {
  auto loop = NewLoop();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  for (int64_t us : {1, 999, 1000, 1001}) {
    const auto earliest =
        loop->clock().Now() + base::TimeDelta::FromMicroseconds(us);
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMicroseconds(us)));
    REQUIRE(loop->clock().Now() >= earliest);
    // Polls after expiry must not prevent the next timed wait from blocking.
    for (int i = 0; i < 8; ++i) {
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
    }
  }
  std::atomic<bool> wake_sent{false};
  std::thread wake([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(2));
    wake_sent.store(true);
    loop->WakeUp();
  });
  // Exceeds a 32-bit timespec's seconds without wrapping into a zero timeout.
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromHours(3000000)));
  REQUIRE(wake_sent.load());
  wake.join();
}
#endif

void TaskOrderAndDelay() {
  auto loop = NewLoop();
  std::vector<int> order;
  for (int i = 0; i < 600; ++i) {
    loop->PostTask([&, i] { order.push_back(i); }).Detach();
  }
  RunUntil(*loop, [&] { return order.size() == 600; });
  for (int i = 0; i < 600; ++i) {
    REQUIRE(order[i] == i);
  }
  int nested = 0;
  loop->PostTask([&] {
        ++nested;
        REQUIRE(!loop->RunOnce(base::TimeDelta::Zero()).ok());
        loop->PostTask([&] { ++nested; }).Detach();
      })
      .Detach();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(nested == 1);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(nested == 2);
  REQUIRE(!loop->RunOnce(base::TimeDelta::FromMicroseconds(-1)).ok());
  const auto earliest =
      loop->clock().Now() + base::TimeDelta::FromMicroseconds(250);
  bool fired = false;
  auto delayed = loop->PostDelayedTask(
      [&] {
        REQUIRE(loop->clock().Now() >= earliest);
        fired = true;
      },
      base::TimeDelta::FromMicroseconds(250));
  RunUntil(*loop, [&] { return fired; });
}

void Timers() {
  auto loop = NewLoop();
  int fired = 0;
  auto result = loop->CreateTimer([&] { ++fired; });
  REQUIRE(result.ok());
  auto timer = std::move(*result);
  REQUIRE(!timer->IsSet());
  REQUIRE(!timer->SetDeadline(base::Timestamp::Zero()).ok());
  REQUIRE_OK(timer->SetDeadline(base::Timestamp::Infinite()));
  REQUIRE(timer->IsSet());
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(fired == 0);
  timer->Cancel();
  timer->Cancel();
  REQUIRE(timer->deadline() == base::Timestamp::Zero());
  const auto now = loop->clock().Now();
  REQUIRE_OK(timer->SetDeadline(now + base::TimeDelta::FromHours(1)));
  REQUIRE_OK(timer->SetDeadline(now));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(fired == 1 && !timer->IsSet());

  std::vector<int> order;
  std::vector<std::unique_ptr<base::Timer>> timers;
  for (int i = 0; i < 8; ++i) {
    auto item = loop->CreateTimer([&, i] { order.push_back(i); });
    REQUIRE(item.ok());
    timers.push_back(std::move(*item));
    REQUIRE_OK(timers.back()->SetDeadline(now));
  }
  REQUIRE_OK(timers[0]->SetDeadline(now));  // Same deadline preserves sequence.
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE((order == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));

  std::unique_ptr<base::Timer> self;
  int repeated = 0;
  auto repeat = loop->CreateTimer([&] {
    REQUIRE(!self->IsSet());
    if (++repeated == 3) {
      self.reset();
    } else {
      REQUIRE_OK(self->SetDeadline(loop->clock().Now()));
    }
  });
  self = std::move(*repeat);
  REQUIRE_OK(self->SetDeadline(now));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(repeated == 1);
  RunUntil(*loop, [&] { return repeated == 3; });
  REQUIRE(!self);

  // Cancel and rearm an entry already extracted into the same dispatch batch.
  bool second_fired = false;
  std::unique_ptr<base::Timer> second;
  auto first = loop->CreateTimer([&] {
    second->Cancel();
    REQUIRE_OK(second->SetDeadline(loop->clock().Now()));
  });
  auto second_result = loop->CreateTimer([&] { second_fired = true; });
  second = std::move(*second_result);
  REQUIRE_OK((*first)->SetDeadline(now));
  REQUIRE_OK(second->SetDeadline(now));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(!second_fired);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(second_fired);
  REQUIRE_OK(timer->SetDeadline(base::Timestamp::Infinite()));
  loop.reset();
  REQUIRE(!timer->IsSet());
  REQUIRE(!timer->SetDeadline(now).ok());
}

void TimerHeapModel() {
  auto loop = NewLoop();
  constexpr size_t count = 128;
  std::vector<std::unique_ptr<base::Timer>> timers;
  std::vector<std::pair<int64_t, uint64_t>> keys(count);
  std::vector<size_t> actual;
  for (size_t i = 0; i < count; ++i) {
    auto timer = loop->CreateTimer([&, i] { actual.push_back(i); });
    REQUIRE(timer.ok());
    timers.push_back(std::move(*timer));
  }
  uint32_t random = 42;
  uint64_t sequence = 0;
  for (int step = 0; step < 5000; ++step) {
    random = random * 1664525 + 1013904223;
    const size_t i = (random >> 16) % count;
    if (random % 5 == 0) {
      timers[i]->Cancel();
      keys[i] = {};
    } else {
      const int64_t deadline = 100 + random % 500;
      if (keys[i].first != deadline) {
        keys[i] = {deadline, ++sequence};
      }
      REQUIRE_OK(
          timers[i]->SetDeadline(base::Timestamp::FromMicroseconds(deadline)));
    }
  }
  std::vector<size_t> expected;
  for (size_t i = 0; i < count; ++i) {
    if (keys[i].first != 0) {
      expected.push_back(i);
    }
  }
  std::sort(expected.begin(), expected.end(),
            [&](size_t a, size_t b) { return keys[a] < keys[b]; });
  RunUntil(*loop, [&] { return actual.size() == expected.size(); });
  REQUIRE(actual == expected);
}

void StopDuringBatch() {
  auto loop = NewLoop();
  base::ScopedTask second;
  auto first = loop->PostTask([&] {
    loop->StopAcceptingTasks();
    REQUIRE(!second.IsPending());
  });
  second = loop->PostTask([] { REQUIRE(false); });
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(!first.IsPending());
}

void ExecutionAndStop() {
  auto loop = NewLoop();
  REQUIRE(!loop->RegisterExecution(nullptr).ok());
  uint64_t self = 0;
  int calls = 0;
  auto id = loop->RegisterExecution([&] {
    ++calls;
    REQUIRE(loop->UnregisterExecution(self));
    return base::TimeDelta::Zero();
  });
  REQUIRE(id.ok());
  self = *id;
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(calls == 1 && !loop->UnregisterExecution(self));
  auto persistent = loop->RegisterExecution([&] {
    ++calls;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(persistent.ok() && *persistent > self);
  bool timer_fired = false;
  auto timer = loop->CreateTimer([&] { timer_fired = true; });
  REQUIRE(timer.ok());
  auto task = loop->PostTask([] { REQUIRE(false); });
  loop->StopAcceptingTasks();
  REQUIRE(!task.IsPending());
  REQUIRE(!loop->PostTask([] {}).IsValid());
  REQUIRE(!loop->CreateTimer([] {}).ok());
  REQUIRE(
      !loop->RegisterExecution([] { return base::TimeDelta::Zero(); }).ok());
  REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now()));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(timer_fired && calls > 1);
  REQUIRE(loop->UnregisterExecution(*persistent));
}

void ExecutionBatches() {
  auto loop = NewLoop();
  int first_calls = 0, added_calls = 0, removed_calls = 0;
  uint64_t removed = 0;
  auto first = loop->RegisterExecution([&] {
    if (++first_calls == 1) {
      REQUIRE(loop->UnregisterExecution(removed));
      auto added = loop->RegisterExecution([&] {
        ++added_calls;
        return base::TimeDelta::Infinite();
      });
      REQUIRE(added.ok());
    }
    return base::TimeDelta::Zero();
  });
  REQUIRE(first.ok());
  auto to_remove = loop->RegisterExecution([&] {
    ++removed_calls;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(to_remove.ok());
  removed = *to_remove;
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(first_calls == 2 && added_calls == 1 && removed_calls == 0);

  auto resource = std::make_shared<int>(3);
  std::weak_ptr<int> weak = resource;
  uint64_t self = 0;
  auto id = loop->RegisterExecution([&, keep = resource] {
    REQUIRE(loop->UnregisterExecution(self));
    REQUIRE(!weak.expired() && *keep == 3);
    return base::TimeDelta::Infinite();
  });
  REQUIRE(id.ok());
  self = *id;
  resource.reset();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(weak.expired());
}

void RepeatedWakeHandoff(bool delayed) {
  auto loop = NewLoop();
  std::atomic<int> completed{0};
  constexpr int count = 500;
  std::thread producer([&] {
    for (int i = 1; i <= count; ++i) {
      if (i % 2 == 0) {
        SleepFor(base::TimeDelta::FromMicroseconds(100));
      }
      const auto due =
          delayed ? loop->clock().Now() + base::TimeDelta::FromMicroseconds(100)
                  : base::Timestamp::Zero();
      auto callback = [&, i, due] {
        if (delayed) {
          REQUIRE(loop->clock().Now() >= due);
        }
        completed.store(i);
      };
      if (delayed) {
        loop->PostDelayedTask(std::move(callback),
                              base::TimeDelta::FromMicroseconds(100))
            .Detach();
      } else {
        loop->PostTask(std::move(callback)).Detach();
      }
      while (completed.load() != i) {
        std::this_thread::yield();
      }
    }
  });
  // No caller timeout may mask a missed notification. Delayed submissions must
  // also interrupt the idle wait before their deadlines can enter the heap.
  // CTest bounds the process if either publication-to-wait race loses a wake.
  while (completed.load() != count) {
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Infinite()));
  }
  producer.join();
}

void TasksAfterIdleWait() {
  for (int iteration = 0; iteration < 20; ++iteration) {
    auto loop = NewLoop();
    int ordinary = 0, child = 0, fired = 0, cancelled = 0;
    auto timer = loop->CreateTimer([&] { ++fired; });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now() +
                                     base::TimeDelta::FromHours(1)));
    std::thread producer([&] {
      SleepFor(base::TimeDelta::FromMilliseconds(2));
      loop->PostTask([&] {
            ++ordinary;
            loop->PostTask([&] { ++child; }).Detach();
            (*timer)->Cancel();
            REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now()));
            auto task = loop->PostDelayedTask(
                [&] { ++cancelled; }, base::TimeDelta::FromMicroseconds(100));
            task.Cancel();
          })
          .Detach();
    });
    REQUIRE_OK(loop->RunOnce());
    producer.join();
    // An idle wake can deliver its producer snapshot before returning. Work
    // posted by that snapshot still belongs to the next turn, including a
    // reusable timer that is rearmed to an already due deadline.
    REQUIRE(ordinary == 1 && child == 0 && fired == 0 && cancelled == 0);
    RunUntil(*loop, [&] { return child == 1 && fired == 1; });
    REQUIRE(ordinary == 1 && cancelled == 0);
  }
}

void PostsWhileOwnerRuns() {
  auto loop = NewLoop();
  for (int i = 0; i < 100; ++i) {
    std::atomic<bool> publish{false};
    std::atomic<bool> published{false};
    int completed = 0;
    std::thread producer([&] {
      while (!publish.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      loop->PostTask([&] { ++completed; }).Detach();
      loop->PostDelayedTask([&] { ++completed; },
                            base::TimeDelta::FromMicroseconds(100))
          .Detach();
      published.store(true, std::memory_order_release);
    });
    loop->PostTask([&] {
          publish.store(true, std::memory_order_release);
          while (!published.load(std::memory_order_acquire)) {
            std::this_thread::yield();
          }
        })
        .Detach();
    REQUIRE_OK(loop->RunOnce());
    // Publication during a callback still belongs to a subsequent snapshot.
    REQUIRE(completed == 0);
    producer.join();
    // No finite timeout may conceal a missed task/deadline handoff.
    while (completed != 2) {
      REQUIRE_OK(loop->RunOnce());
    }
  }
}

void CrossThreadWake() {
  auto loop = NewLoop();
  constexpr int producers = 4;
  constexpr int per_producer = 2000;
  std::vector<int> next(producers, 0);
  int done = 0;
  std::vector<std::thread> threads;
  for (int p = 0; p < producers; ++p) {
    threads.emplace_back([&, p] {
      REQUIRE(!loop->IsOnLoopThread());
      for (int i = 0; i < per_producer; ++i) {
        auto task = loop->PostTask([&, p, i] {
          REQUIRE(next[p]++ == i);
          ++done;
        });
        REQUIRE(task.IsValid());
        task.Detach();
      }
    });
  }
  RunUntil(*loop, [&] { return done == producers * per_producer; });
  for (auto& thread : threads) {
    thread.join();
  }
  bool delayed_fired = false;
  std::thread delayed([&] {
    loop->PostDelayedTask([&] { delayed_fired = true; },
                          base::TimeDelta::FromMicroseconds(100))
        .Detach();
  });
  RunUntil(*loop, [&] { return delayed_fired; });
  delayed.join();
  // Wake an otherwise indefinitely sleeping consumer without a task.
  std::thread wake([&] {
    SleepFor(base::TimeDelta::FromMilliseconds(10));
    loop->WakeUp();
  });
  REQUIRE_OK(loop->RunOnce());
  wake.join();
}

void CancelledFirstProducerTask() {
  auto loop = NewLoop();
  for (int round = 0; round < 32; ++round) {
    base::ScopedTask first;
    int completed = 0;
    std::thread producer([&] {
      first = loop->PostDelayedTask([] { REQUIRE(false); },
                                    base::TimeDelta::FromHours(1));
      for (int i = 0; i < 64; ++i) {
        loop->PostDelayedTask([&] { ++completed; },
                              i % 2 ? base::TimeDelta::FromMicroseconds(100)
                                    : base::TimeDelta::Zero())
            .Detach();
      }
    });
    producer.join();
    first.Cancel();
    while (completed != 64) {
      REQUIRE_OK(loop->RunOnce());
    }
    REQUIRE(!first.IsPending());
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "sync") {
    base::SyncClock(123000000);
    REQUIRE(base::Clock::Get()->UsesSteadyClock());
    REQUIRE(base::Clock::Get()->Now().ToMicroseconds() >= 123000000);
    REQUIRE(base::Clock::Get()->Now().ToMicroseconds() < 124000000);
    auto loop = NewLoop();
    bool fired = false;
    loop->PostDelayedTask([&] { fired = true; },
                          base::TimeDelta::FromMicroseconds(200))
        .Detach();
    RunUntil(*loop, [&] { return fired; });
#if defined(__linux__)
    WaitDeadlineBoundaries();
#endif
    return 0;
  }
  ClockAndTimestamp();
#if defined(__linux__)
  WaitDeadlineBoundaries();
#endif
  TaskLifecycle();
  TaskOrderAndDelay();
  Timers();
  TimerHeapModel();
  StopDuringBatch();
  ExecutionAndStop();
  ExecutionBatches();
  TasksAfterIdleWait();
  PostsWhileOwnerRuns();
  CrossThreadWake();
  CancelledFirstProducerTask();
  RepeatedWakeHandoff(false);
  RepeatedWakeHandoff(true);
  std::cout << "base event loop tests passed\n";
}
