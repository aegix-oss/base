#include <algorithm>
#include <array>
#include <thread>
#include <vector>

#include "base/tests/test_support.h"

namespace {
void SnapshotBoundaries() {
  auto loop = NewLoop();
  constexpr int count = 4096;
  int ordinary = 0, nested = 0, producer = 0, execution = 0;
  bool delayed = false, timer_fired = false;
  auto timer = loop->CreateTimer([&] {
    REQUIRE(ordinary == count && nested == 0 && producer == 0);
    timer_fired = true;
  });
  REQUIRE(timer.ok());
  REQUIRE_OK((*timer)->SetDeadline(loop->clock().Now()));
  auto id = loop->RegisterExecution([&] {
    REQUIRE(ordinary == count);
    ++execution;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(id.ok());
  for (int i = 0; i < count; ++i) {
    loop->PostTask([&, i] {
          REQUIRE(ordinary++ == i);
          loop->PostTask([&] { ++nested; }).Detach();
          if (i == 0) {
            std::thread thread([&] {
              loop->PostTask([&] { ++producer; }).Detach();
              loop->PostDelayedTask([&] { delayed = true; },
                                    base::TimeDelta::FromMicroseconds(1))
                  .Detach();
            });
            thread.join();
          }
        })
        .Detach();
  }
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(ordinary == count && nested == 0 && producer == 0 && !delayed);
  REQUIRE(timer_fired && execution == 2);
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(nested == count && producer == 1);
  RunUntil(*loop, [&] { return delayed; });
  REQUIRE(loop->UnregisterExecution(*id));

  // Stop in the first callback cancels both snapshots and new pending work.
  auto stop_loop = NewLoop();
  std::vector<base::ScopedTask> tasks;
  base::ScopedDelayedTask delayed_task;
  auto first = stop_loop->PostTask([&] {
    auto pending = stop_loop->PostTask([] { REQUIRE(false); });
    stop_loop->StopAcceptingTasks();
    REQUIRE(!pending.IsPending());
    for (auto& task : tasks) {
      REQUIRE(!task.IsPending());
    }
    REQUIRE(!delayed_task.IsPending());
  });
  for (int i = 0; i < count; ++i) {
    tasks.push_back(stop_loop->PostTask([] { REQUIRE(false); }));
  }
  std::thread thread([&] {
    tasks.push_back(stop_loop->PostTask([] { REQUIRE(false); }));
    delayed_task = stop_loop->PostDelayedTask(
        [] { REQUIRE(false); }, base::TimeDelta::FromMicroseconds(1));
  });
  thread.join();
  REQUIRE_OK(stop_loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(!first.IsPending());
}

void TimersDueDuringTaskBatch() {
  auto loop = NewLoop();
  int timers = 0, delayed = 0, rearmed = 0, executions = 0;
  auto timer = loop->CreateTimer([&] { ++timers; });
  auto cancelled = loop->CreateTimer([] { REQUIRE(false); });
  auto rescheduled = loop->CreateTimer([&] { ++rearmed; });
  REQUIRE(timer.ok() && cancelled.ok() && rescheduled.ok());
  const auto due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(10);
  REQUIRE_OK((*timer)->SetDeadline(due));
  REQUIRE_OK((*cancelled)->SetDeadline(due));
  REQUIRE_OK((*rescheduled)->SetDeadline(due));
  auto task = loop->PostDelayedTask([&] { ++delayed; },
                                    base::TimeDelta::FromMilliseconds(10));
  const auto finish_batch =
      loop->clock().Now() + base::TimeDelta::FromMilliseconds(20);
  loop->PostTask([&] {
        // Sleep rather than spin. Make both pre-existing deadlines due during
        // this batch, while cancelling/rearming their peers in the same turn.
        while (loop->clock().Now() < finish_batch) {
          SleepFor(finish_batch - loop->clock().Now());
        }
        (*cancelled)->Cancel();
        REQUIRE_OK((*rescheduled)->SetDeadline(loop->clock().Now()));
      })
      .Detach();
  auto id = loop->RegisterExecution([&] {
    // Execution runs before the native wait as well as after it. The first
    // invocation proves that old deadlines did not slip behind I/O dispatch.
    REQUIRE(timers == 1 && delayed == 1);
    REQUIRE(rearmed == 0);
    ++executions;
    return base::TimeDelta::Infinite();
  });
  REQUIRE(id.ok());
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(executions == 2 && !task.IsPending());
  REQUIRE(loop->UnregisterExecution(*id));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(timers == 1 && delayed == 1 && rearmed == 1);
}

void StopAfterProgress() {
  auto loop = NewLoop();
  int calls = 0;
  for (int i = 0; i < 128; ++i) {
    loop->PostTask([&, i] {
          REQUIRE(i == calls++);
          if (i == 31) {
            loop->StopAcceptingTasks();
          }
        })
        .Detach();
  }
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(calls == 32);
}

void FullyDueSnapshot() {
  TestTaskProcessor processor(*base::Clock::Get());
  std::vector<std::shared_ptr<base::ScheduledTask>> tasks;
  std::vector<base::ReadyScheduledTask> ready;
  std::vector<int> actual, expected;
  const auto due = base::Clock::Get()->Now() + base::TimeDelta::FromSeconds(10);
  const auto later = due + base::TimeDelta::FromSeconds(1);
  for (int i = 0; i < 600; ++i) {
    auto callback = [&, i] {
      actual.push_back(i);
      if (i == 0) {
        processor.Cancel(*tasks[3]);
        processor.SetDeadline(tasks[6], later);
      }
    };
    auto task =
        i % 2 ? processor.MakeTimer(callback)
              : processor.PostDelayedTask(callback, base::TimeDelta::FromSeconds(1));
    processor.SetDeadline(task, due + base::TimeDelta::FromMicroseconds(i % 3));
    tasks.push_back(std::move(task));
  }
  const auto cutoff = processor.BeginTurn();
  auto next = processor.PostDelayedTask([&] { actual.push_back(600); },
                                  base::TimeDelta::FromSeconds(1));
  processor.SetDeadline(next, due - base::TimeDelta::FromMicroseconds(1));
  processor.TakeReady(due + base::TimeDelta::FromMicroseconds(2), cutoff,
                      ready);
  processor.RunReady(ready);
  for (int group = 0; group < 3; ++group) {
    for (int i = group; i < 600; i += 3) {
      if (i != 3 && i != 6) {
        expected.push_back(i);
      }
    }
  }
  REQUIRE(actual == expected);
  const auto next_cutoff = processor.BeginTurn();
  processor.TakeReady(due + base::TimeDelta::FromMicroseconds(2), next_cutoff,
                      ready);
  processor.RunReady(ready);
  expected.push_back(600);
  REQUIRE(actual == expected);
  processor.TakeReady(later, next_cutoff, ready);
  processor.RunReady(ready);
  expected.push_back(6);
  REQUIRE(actual == expected);

  auto infinite = processor.MakeTimer([] { REQUIRE(false); });
  processor.SetDeadline(infinite, base::Timestamp::Infinite());
  processor.TakeReady(base::Timestamp::Infinite(), processor.sequence(), ready);
  REQUIRE(ready.empty() && infinite->pending.load());
  processor.Cancel(*infinite);
}

void OwnerAndProducerOrdering() {
  TestTaskProcessor processor(*base::Clock::Get());
  std::vector<int> actual, expected;
  std::vector<std::shared_ptr<base::ScheduledTask>> tasks;
  std::vector<base::ScopedTask> immediate;
  std::vector<base::ReadyScheduledTask> ready;
  const auto deadline =
      base::Clock::Get()->Now() + base::TimeDelta::FromSeconds(10);
  // Alternate completed producer and owner posts before taking one snapshot.
  for (bool delayed : {false, true}) {
    actual.clear();
    expected.clear();
    tasks.clear();
    immediate.clear();
    const auto post_batch = [&](int batch) {
      for (int i = batch * 100; i < (batch + 1) * 100; ++i) {
        if (delayed) {
          tasks.push_back(processor.PostDelayedTask(
              [&, i] { actual.push_back(i); }, base::TimeDelta::FromSeconds(10)));
        } else {
          immediate.push_back(processor.PostTask([&, i] { actual.push_back(i); }));
        }
        if (i % 7 != 0) {
          expected.push_back(i);
        }
      }
    };
    for (int batch = 0; batch < 6; ++batch) {
      if (batch % 2 == 0) {
        post_batch(batch);
      } else {
        std::thread producer([&] { post_batch(batch); });
        producer.join();
      }
    }
    processor.BeginTurn();
    if (delayed) {
      for (auto& task : tasks) {
        processor.SetDeadline(task, deadline);
      }
    }
    for (size_t i = 0; i < 600; i += 7) {
      if (delayed) processor.Cancel(*tasks[i]);
      else immediate[i].Cancel();
    }
    const auto cutoff = processor.sequence();
    if (delayed) {
      auto next_turn = processor.PostDelayedTask(
          [&] { actual.push_back(600); }, base::TimeDelta::FromSeconds(10));
      processor.SetDeadline(next_turn, deadline);
    } else {
      processor.PostTask([&] { actual.push_back(600); }).Detach();
    }
    processor.RunTasks();
    processor.TakeReady(deadline, cutoff, ready);
    processor.RunReady(ready);
    REQUIRE(actual == expected);
    processor.TakeReady(deadline, cutoff, ready);
    REQUIRE(ready.empty());
    const auto next_cutoff = processor.BeginTurn();
    processor.RunTasks();
    processor.TakeReady(deadline, next_cutoff, ready);
    processor.RunReady(ready);
    expected.push_back(600);
    REQUIRE(actual == expected);
  }

  // Stop must cancel undrained submissions from both paths and release
  // captures.
  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> weak = resource;
  auto owner = processor.PostTask([resource] { REQUIRE(false); });
  std::thread producer([&] {
    processor.PostTask([resource] { REQUIRE(false); }).Detach();
  });
  producer.join();
  resource.reset();
  processor.Stop();
  REQUIRE(!owner.IsPending() && weak.expired());
  REQUIRE(!processor.PostTask([] {}));
}

void SubmissionDeadlineHandoff() {
  TestTaskProcessor processor(*base::Clock::Get());
  std::vector<base::ReadyScheduledTask> ready;
  int ordinary = 0, delayed = 0;
  for (int iteration = 0; iteration < 64; ++iteration) {
    REQUIRE(processor.NextDeadline().IsInfinite());
    std::shared_ptr<base::ScheduledTask> first, later;
    std::thread producer([&] {
      processor.PostTask([&] { ++ordinary; }).Detach();
      first = processor.PostDelayedTask([&] { ++delayed; },
                                  base::TimeDelta::FromHours(1));
    });
    producer.join();
    // Future producer deadlines also need an immediate handoff to the heap.
    REQUIRE(processor.NextDeadline() == base::Timestamp::Zero());
    const auto cutoff = processor.BeginTurn();
    REQUIRE(processor.NextDeadline() == first->deadline);

    std::thread next_producer([&] {
      processor.PostTask([&] { ++ordinary; }).Detach();
      later = processor.PostDelayedTask([&] { REQUIRE(false); },
                                  base::TimeDelta::FromHours(2));
    });
    next_producer.join();
    // A second publication must stay visible after consuming the first batch.
    processor.RunTasks();
    processor.TakeReady(first->deadline, cutoff, ready);
    processor.RunReady(ready);
    REQUIRE(ordinary == iteration * 2 + 1 && delayed == iteration + 1);
    REQUIRE(processor.NextDeadline() == base::Timestamp::Zero());
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(ordinary == iteration * 2 + 2);
    REQUIRE(processor.NextDeadline() == later->deadline);
    processor.Cancel(*later);
    REQUIRE(processor.NextDeadline().IsInfinite());
  }
  std::thread producer([&] {
    processor.PostTask([] { REQUIRE(false); }).Detach();
    processor.PostDelayedTask([] { REQUIRE(false); }, base::TimeDelta::FromHours(1));
  });
  producer.join();
  processor.Stop();
  REQUIRE(processor.NextDeadline().IsInfinite());
}

void ConcurrentSubmissionOrderWithTimer() {
  TestTaskProcessor processor(*base::Clock::Get());
  constexpr int per_source = 10000;
  constexpr int total = 3 * per_source;
  std::vector<base::ScopedTask> tasks(total);
  std::vector<int> executed;
  executed.reserve(total);
  auto timer = processor.MakeTimer([] { REQUIRE(false); });
  processor.SetDeadline(
      timer, base::Clock::Get()->Now() + base::TimeDelta::FromHours(1));
  std::array<std::thread, 2> producers;
  for (int source = 0; source < 2; ++source) {
    producers[source] = std::thread([&, source] {
      for (int i = 0; i < per_source; ++i) {
        const int id = source * per_source + i;
        tasks[id] = processor.PostTask([&, id] { executed.push_back(id); });
      }
    });
  }
  int owner_posts = 0;
  while (executed.size() < total) {
    if (owner_posts < per_source) {
      const int id = 2 * per_source + owner_posts++;
      tasks[id] = processor.PostTask([&, id] { executed.push_back(id); });
    }
    processor.BeginTurn();
    if (!processor.RunTasks()) {
      std::this_thread::yield();
    }
  }
  for (auto& producer : producers) {
    producer.join();
  }
  // Read returned handles only after joining: a callback may execute before
  // its producer has returned from Post and stored that handle in this table.
  // The persistent timer exercises ingress checks with a nonempty owner heap.
  std::array<int, 3> next{};
  for (int id : executed) {
    const int source = id / per_source;
    REQUIRE(id % per_source == next[source]++);
    REQUIRE(tasks[id] && !tasks[id].IsPending());
  }
  REQUIRE(next == (std::array<int, 3>{per_source, per_source, per_source}));
  REQUIRE(timer->pending.load());
  processor.Cancel(*timer);
  REQUIRE(processor.NextDeadline().IsInfinite());
}

void EqualDeadlines() {
  TestTaskProcessor processor(*base::Clock::Get());
  std::vector<int> actual, expected;
  std::vector<std::shared_ptr<base::ScheduledTask>> tasks;
  const auto deadline =
      base::Clock::Get()->Now() + base::TimeDelta::FromSeconds(10);
  // Normalize through SetDeadline after publication, updating heap positions
  // and real scheduling IDs without sleeping or changing production Clock.
  for (int i = 0; i < 600; ++i) {
    std::shared_ptr<base::ScheduledTask> task;
    if (i % 2 == 0) {
      // Keep the initial deadline distinct: an unchanged SetDeadline preserves
      // its old sequence, unlike the rescheduling order exercised here.
      task = processor.PostDelayedTask([&, i] { actual.push_back(i); },
                                 base::TimeDelta::FromHours(1));
    } else {
      task = processor.MakeTimer([&, i] { actual.push_back(i); });
      processor.SetDeadline(task,
                            deadline + base::TimeDelta::FromMicroseconds(1));
    }
    tasks.push_back(std::move(task));
    if (i % 7 != 0) {
      expected.push_back(i);
    }
  }
  processor.BeginTurn();
  processor.RunTasks();
  for (auto& task : tasks) {
    REQUIRE(task->deadline != deadline);
    processor.SetDeadline(task, deadline);
  }
  for (size_t i = 0; i < tasks.size(); i += 7) {
    processor.Cancel(*tasks[i]);
    processor.Cancel(*tasks[i]);
  }
  std::vector<base::ReadyScheduledTask> ready;
  processor.TakeReady(deadline - base::TimeDelta::FromMicroseconds(1),
                      processor.sequence(), ready);
  REQUIRE(ready.empty());
  while (actual.size() < expected.size()) {
    processor.TakeReady(deadline, processor.sequence(), ready);
    REQUIRE(!ready.empty());
    processor.RunReady(ready);
  }
  REQUIRE(actual == expected);

  // Setting an unchanged deadline is a no-op; cancel/rearm gets a new place.
  actual.clear();
  auto first = processor.MakeTimer([&] { actual.push_back(1); });
  auto second = processor.MakeTimer([&] { actual.push_back(2); });
  processor.SetDeadline(first, deadline);
  processor.SetDeadline(second, deadline);
  processor.SetDeadline(first, deadline);
  processor.TakeReady(deadline, processor.sequence(), ready);
  processor.RunReady(ready);
  REQUIRE(actual == std::vector<int>({1, 2}));
  actual.clear();
  processor.SetDeadline(first, deadline);
  processor.SetDeadline(second, deadline);
  processor.Cancel(*first);
  processor.SetDeadline(first, deadline);
  processor.TakeReady(deadline, processor.sequence(), ready);
  processor.RunReady(ready);
  REQUIRE(actual == std::vector<int>({2, 1}));

  // Cancellation after extraction must suppress both kinds in the ready batch.
  actual.clear();
  auto victim = processor.PostDelayedTask([&] { actual.push_back(3); },
                                    base::TimeDelta::FromSeconds(10));
  processor.SetDeadline(victim, deadline);
  processor.SetDeadline(first, deadline);
  processor.TakeReady(deadline, processor.sequence(), ready);
  processor.Cancel(*victim);
  processor.Cancel(*first);
  processor.RunReady(ready);
  REQUIRE(actual.empty());
}

void CancellationStress() {
  auto loop = NewLoop();
  constexpr int count = 2000;
  std::array<int, count> task_calls{}, timer_calls{};
  std::vector<base::ScopedDelayedTask> tasks;
  std::vector<std::unique_ptr<base::Timer>> timers;
  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> weak = resource;
  auto released =
      loop->PostDelayedTask([resource] {}, base::TimeDelta::FromHours(1));
  resource.reset();
  released.Cancel();
  REQUIRE(weak.expired());
  auto timer_resource = std::make_shared<int>(7);
  std::weak_ptr<int> timer_weak = timer_resource;
  auto owned_timer = loop->CreateTimer([timer_resource] {});
  REQUIRE(owned_timer.ok());
  timer_resource.reset();
  REQUIRE_OK(
      (*owned_timer)
          ->SetDeadline(loop->clock().Now() + base::TimeDelta::FromHours(1)));
  (*owned_timer)->Cancel();
  REQUIRE(!timer_weak.expired());  // Reusable Timer retains its callback.
  owned_timer->reset();
  REQUIRE(timer_weak.expired());
  const auto due = loop->clock().Now() + base::TimeDelta::FromMilliseconds(20);
  for (int i = 0; i < count; ++i) {
    tasks.push_back(loop->PostDelayedTask(
        [&, i] { ++task_calls[i]; }, base::TimeDelta::FromMilliseconds(2)));
    auto timer = loop->CreateTimer([&, i] { ++timer_calls[i]; });
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(due));
    timers.push_back(std::move(*timer));
    if (i % 2 == 0) {
      tasks.back().Cancel();
      tasks.back().Cancel();
      timers.back()->Cancel();
      timers.back()->Cancel();
    }
    if (i % 4 == 0) {
      REQUIRE_OK(timers.back()->SetDeadline(due));
    }
    auto discarded = loop->PostDelayedTask(
        [] { REQUIRE(false); }, base::TimeDelta::FromMicroseconds(1));
    auto discarded_timer = loop->CreateTimer([] { REQUIRE(false); });
    REQUIRE(discarded_timer.ok());
    REQUIRE_OK((*discarded_timer)->SetDeadline(due));
  }
  int completed = 0;
  auto sentinel = loop->PostDelayedTask([&] { completed = 1; },
                                        base::TimeDelta::FromMilliseconds(30));
  RunUntil(*loop, [&] {
    return completed && task_calls.back() == 1 && timer_calls.back() == 1;
  });
  for (int i = 0; i < count; ++i) {
    REQUIRE(task_calls[i] == (i % 2 != 0));
    REQUIRE(timer_calls[i] == (i % 2 != 0 || i % 4 == 0));
    tasks[i].Cancel();
    timers[i]->Cancel();
  }
  // An earlier callback cancels an already-ready delayed task and Timer.
  auto cancel_loop = NewLoop();
  base::ScopedDelayedTask victim;
  auto victim_timer = cancel_loop->CreateTimer([] { REQUIRE(false); });
  REQUIRE(victim_timer.ok());
  cancel_loop
      ->PostTask([&] {
        victim.Cancel();
        (*victim_timer)->Cancel();
      })
      .Detach();
  victim = cancel_loop->PostDelayedTask([] { REQUIRE(false); },
                                        base::TimeDelta::FromMicroseconds(1));
  REQUIRE_OK((*victim_timer)->SetDeadline(cancel_loop->clock().Now()));
  REQUIRE_OK(cancel_loop->RunOnce(base::TimeDelta::FromMilliseconds(1)));
  REQUIRE(!victim.IsPending() && !(*victim_timer)->IsSet());
}

void TaskExecutionAccuracy() {
  auto loop = NewLoop();
  constexpr int producers = 5;  // Owner plus four concurrent producers.
  constexpr int per_producer = 4000;
  constexpr int count = producers * per_producer;
  std::vector<int> ordinary_calls(count), delayed_calls(count);
  std::array<int, producers> next_ordinary{};
  int ordinary_done = 0, delayed_done = 0;
  const auto post = [&](int producer) {
    for (int i = 0; i < per_producer; ++i) {
      const int id = producer * per_producer + i;
      auto ordinary = loop->PostTask([&, producer, i, id] {
        REQUIRE(loop->IsOnLoopThread());
        REQUIRE(ordinary_calls[id]++ == 0);
        REQUIRE(next_ordinary[producer]++ == i);
        ++ordinary_done;
      });
      REQUIRE(ordinary.IsValid());
      ordinary.Detach();
      const int delays[] = {100, 1000, 5000};
      const auto delay = base::TimeDelta::FromMicroseconds(delays[i % 3]);
      // Public PostDelayedTask samples its own clock after this lower bound.
      // Exact internal-deadline ordering is checked separately by
      // EqualDeadlines.
      const auto earliest = loop->clock().Now() + delay;
      auto delayed = loop->PostDelayedTask(
          [&, id, earliest] {
            REQUIRE(loop->IsOnLoopThread());
            REQUIRE(loop->clock().Now() >= earliest);
            REQUIRE(delayed_calls[id]++ == 0);
            ++delayed_done;
          },
          delay);
      REQUIRE(delayed.IsValid());
      delayed.Detach();
    }
  };
  post(0);
  std::vector<std::thread> threads;
  for (int producer = 1; producer < producers; ++producer) {
    threads.emplace_back([&, producer] { post(producer); });
  }
  RunUntil(*loop,
           [&] { return ordinary_done == count && delayed_done == count; });
  for (auto& thread : threads) {
    thread.join();
  }
  // Drain another finite wait to expose a mistakenly retained pending callback.
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::FromMilliseconds(10)));
  REQUIRE(ordinary_done == count && delayed_done == count);
  for (int id = 0; id < count; ++id) {
    REQUIRE(ordinary_calls[id] == 1 && delayed_calls[id] == 1);
  }
  std::cout << "accuracy,clock_mode=steady,ordinary=" << ordinary_done
            << ",delayed=" << delayed_done
            << ",missing=0,duplicate=0,early=0,wrong_thread=0,ordinary_order_"
               "errors=0\n";
}

void TimingSamples() {
  auto loop = NewLoop();
  for (int delay_us : {100, 1000, 5000}) {
    for (bool use_timer : {false, true}) {
      std::vector<int64_t> late;
      base::Timestamp due;
      auto callback = [&] {
        const auto now = loop->clock().Now();
        REQUIRE(now >= due);
        late.push_back((now - due).ToMicroseconds());
      };
      auto timer = loop->CreateTimer(callback);
      REQUIRE(timer.ok());
      for (int i = 0; i < 200; ++i) {
        due = loop->clock().Now() + base::TimeDelta::FromMicroseconds(delay_us);
        base::ScopedDelayedTask task;
        if (use_timer) {
          REQUIRE_OK((*timer)->SetDeadline(due));
        } else {
          task = loop->PostDelayedTask(
              callback, base::TimeDelta::FromMicroseconds(delay_us));
        }
        RunUntil(*loop,
                 [&] { return late.size() == static_cast<size_t>(i + 1); });
      }
      std::sort(late.begin(), late.end());
      std::cout << "kind=" << (use_timer ? "timer" : "delayed")
                << ",delay_us=" << delay_us << ",samples=" << late.size()
                << ",late_p50_us=" << late[100] << ",late_p99_us=" << late[198]
                << ",late_max_us=" << late.back() << '\n';
    }
  }
}
}  // namespace

void NonpositiveDelayNormalization() {
  TestTaskProcessor processor(*base::Clock::Get());
  std::vector<base::ReadyScheduledTask> ready;
  int calls = 0;
  for (bool producer : {false, true}) {
    for (auto requested : {base::TimeDelta::Zero(),
                           base::TimeDelta::FromMicroseconds(-1),
                           base::TimeDelta::MinusInfinite(),
                           base::TimeDelta::FromMicroseconds(1)}) {
      const auto effective = requested <= base::TimeDelta::Zero()
          ? base::TimeDelta::FromMicroseconds(500) : requested;
      const auto earliest = base::Clock::Get()->Now() + effective;
      std::shared_ptr<base::ScheduledTask> task;
      const auto post = [&] {
        task = processor.PostDelayedTask([&] { ++calls; }, requested);
      };
      if (producer) std::thread(post).join(); else post();
      REQUIRE(task->deadline >= earliest);
      REQUIRE(task->deadline <= base::Clock::Get()->Now() + effective);
      const auto cutoff = processor.BeginTurn();
      REQUIRE(processor.HasTimers() && !processor.RunTasks());
      processor.TakeReady(task->deadline - base::TimeDelta::FromMicroseconds(1),
                          cutoff, ready);
      REQUIRE(ready.empty());
      processor.TakeReady(task->deadline, cutoff, ready);
      REQUIRE(ready.size() == 1);
      processor.RunReady(ready);
      REQUIRE(!task->pending.load() && !processor.HasTimers());
    }
  }
  REQUIRE(calls == 8);
}

int main() {
  NonpositiveDelayNormalization();
  SnapshotBoundaries();
  TimersDueDuringTaskBatch();
  StopAfterProgress();
  FullyDueSnapshot();
  OwnerAndProducerOrdering();
  SubmissionDeadlineHandoff();
  ConcurrentSubmissionOrderWithTimer();
  EqualDeadlines();
  CancellationStress();
  TaskExecutionAccuracy();
  TimingSamples();
  std::cout << "task stability, deadline ordering and cancellation passed\n";
}
