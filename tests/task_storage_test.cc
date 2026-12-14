#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/task.h"
#include "base/task_processor.h"
#include "base/tests/test_support.h"

namespace {
static_assert(
    std::is_same_v<decltype(std::declval<base::EventLoop&>().PostTask([] {})),
                   base::ScopedTask>);
static_assert(std::is_same_v<
              decltype(std::declval<base::EventLoop&>()
                           .PostDelayedTask([] {}, base::TimeDelta::Zero())),
              base::ScopedDelayedTask>);
struct Counts {
  int copies = 0, moves = 0, calls = 0, live = 0;
};
struct alignas(64) CountedCallback {
  explicit CountedCallback(Counts& c) : counts(&c) { ++counts->live; }
  CountedCallback(const CountedCallback& other) : counts(other.counts) {
    ++counts->copies;
    ++counts->live;
  }
  CountedCallback(CountedCallback&& other) noexcept : counts(other.counts) {
    ++counts->moves;
    ++counts->live;
  }
  ~CountedCallback() { --counts->live; }
  base::TimeDelta operator()() & { return Run(); }
  base::TimeDelta operator()() && { return Run(); }
  base::TimeDelta Run() {
    REQUIRE(reinterpret_cast<uintptr_t>(this) % 64 == 0);
    ++counts->calls;
    return base::TimeDelta::Infinite();
  }
  Counts* counts;
  std::array<char, 256> payload{};
};

void DirectCallbackStorage() {
  auto loop = NewLoop();
  Counts task, delayed, timer, execution, copied;
  auto immediate = loop->PostTask(CountedCallback(task));
  auto later = loop->PostDelayedTask(CountedCallback(delayed),
                                     base::TimeDelta::FromMicroseconds(1));
  auto timer_result = loop->CreateTimer(CountedCallback(timer));
  auto registration = loop->RegisterExecution(CountedCallback(execution));
  REQUIRE(timer_result.ok() && registration.ok());
  for (auto* c : {&task, &delayed, &timer, &execution}) {
    REQUIRE(c->copies == 0 && c->moves == 1 && c->live == 1);
  }
  CountedCallback lvalue(copied);
  auto copy = loop->PostTask(lvalue);
  REQUIRE(copied.copies == 1 && copied.moves == 0);
  auto owned_timer = std::move(*timer_result);
  for (int i = 0; i < 3; ++i) {
    REQUIRE_OK(owned_timer->SetDeadline(loop->clock().Now()));
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
  RunUntil(*loop, [&] { return delayed.calls == 1; });
  REQUIRE(task.calls == 1 && task.live == 0 && delayed.live == 0);
  REQUIRE(timer.calls == 3 && timer.live == 1 && timer.moves == 1);
  REQUIRE(execution.calls >= 3 && execution.moves == 1);
  owned_timer.reset();
  REQUIRE(loop->UnregisterExecution(*registration));
  REQUIRE(timer.live == 0 && execution.live == 0);
  REQUIRE(copied.calls == 1 && copied.live == 1);
  loop->StopAcceptingTasks();
  Counts rejected;
  REQUIRE(!loop->CreateTimer(CountedCallback(rejected)).ok());
  REQUIRE(!loop->RegisterExecution(CountedCallback(rejected)).ok());
  REQUIRE(!loop->PostTask(CountedCallback(rejected)).IsValid());
  REQUIRE(rejected.live == 0 && rejected.copies == 0 && rejected.moves == 3);
}
struct alignas(64) LargeCallback {
  LargeCallback(std::shared_ptr<int> resource, int* calls)
      : resource(std::move(resource)), calls(calls) {}
  LargeCallback(LargeCallback&&) = default;
  LargeCallback(const LargeCallback&) = delete;
  void operator()() && {
    REQUIRE(reinterpret_cast<uintptr_t>(this) % alignof(LargeCallback) == 0);
    REQUIRE(*resource == 42 && *unique == 7 && payload.back() == 0);
    ++*calls;
  }
  std::shared_ptr<int> resource;
  std::unique_ptr<int> unique = std::make_unique<int>(7);
  int* calls;
  std::array<char, 512> payload{};
};

void CallbackForms() {
  auto loop = NewLoop();
  std::function<void()> empty_function;
  void (*empty_pointer)() = nullptr;
  REQUIRE(!loop->PostTask(empty_function).IsValid());
  REQUIRE(!loop->PostTask(empty_pointer).IsValid());
  REQUIRE(!loop->PostDelayedTask(empty_function,
                                 base::TimeDelta::FromMicroseconds(1))
               .IsValid());
  int calls = 0;
  auto callback = [&] { ++calls; };
  loop->PostTask(callback).Detach();
  loop->PostTask(std::ref(callback)).Detach();
  loop->PostTask([&] { return ++calls; }).Detach();
  std::function<void()> function = callback;
  loop->PostTask(function).Detach();
  auto moved = callback;
  loop->PostTask(std::move(moved)).Detach();
  loop->PostTask([owned = std::make_unique<int>(1), &calls]() mutable {
        calls += *owned;
        owned.reset();
      })
      .Detach();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(calls == 6);
}

void CaptureLifetime() {
  auto loop = NewLoop();
  int calls = 0;
  const auto check = [&](auto post) {
    for (bool cancel : {false, true}) {
      auto resource = std::make_shared<int>(42);
      std::weak_ptr<int> weak = resource;
      auto task = post(LargeCallback(resource, &calls));
      resource.reset();
      REQUIRE(!weak.expired());
      if (cancel) {
        task.Cancel();
        REQUIRE(weak.expired() && !task.IsPending());
      } else {
        RunUntil(*loop, [&] { return !task.IsPending(); });
        REQUIRE(weak.expired());
      }
      REQUIRE(task.IsValid());
    }
  };
  check([&](auto callback) { return loop->PostTask(std::move(callback)); });
  check([&](auto callback) {
    return loop->PostDelayedTask(std::move(callback),
                                 base::TimeDelta::FromMicroseconds(1));
  });
  REQUIRE(calls == 2);

  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> weak = resource;
  base::ScopedTask self;
  self = loop->PostTask([resource, &self, &weak] {
    self.Cancel();
    REQUIRE(!weak.expired());
  });
  resource.reset();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(weak.expired());

  resource = std::make_shared<int>(42);
  weak = resource;
  auto survivor = loop->PostDelayedTask(LargeCallback(resource, &calls),
                                        base::TimeDelta::FromHours(1));
  resource.reset();
  loop.reset();
  REQUIRE(weak.expired() && !survivor.IsPending());
  std::thread destroy(
      [task = std::move(survivor)]() mutable { task.Cancel(); });
  destroy.join();

  // Cancel can release the object that owns the very handle being cancelled.
  auto cancel_loop = NewLoop();
  struct Owner {
    base::ScopedDelayedTask task;
  };
  for (bool assign : {false, true}) {
    auto owner = std::make_shared<Owner>();
    std::weak_ptr<Owner> owner_weak = owner;
    owner->task =
        cancel_loop->PostDelayedTask([owner] {}, base::TimeDelta::FromHours(1));
    auto* raw_owner = owner.get();
    owner.reset();
    if (assign) {
      raw_owner->task = {};
    } else {
      raw_owner->task.Cancel();
    }
    REQUIRE(owner_weak.expired());
  }
}

void ProducerLifetime() {
  auto loop = NewLoop();
  constexpr int count = 4000;
  int calls = 0;
  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> weak = resource;
  std::atomic<bool> posted{false};
  std::thread producer([&, resource] {
    for (int i = 0; i < count; ++i) {
      auto task = loop->PostTask(LargeCallback(resource, &calls));
      task.Detach();
    }
    posted.store(true);
  });
  resource.reset();
  RunUntil(*loop, [&] { return calls == count && posted.load(); });
  producer.join();
  REQUIRE(weak.expired());
  loop->StopAcceptingTasks();
  REQUIRE(!loop->PostTask([keep = std::make_unique<int>(1)] {}).IsValid());
  resource = std::make_shared<int>(42);
  weak = resource;
  LargeCallback rejected(resource, &calls);
  resource.reset();
  REQUIRE(!loop->PostTask(std::move(rejected)).IsValid());
  REQUIRE(weak.expired() && !rejected.unique);
}

void ImmediateHandleLifetime() {
  auto loop = NewLoop();
  int calls = 0;
  base::ScopedTask old;
  std::thread producer([&] {
    old = loop->PostTask([&] {
      REQUIRE(!old.IsPending());
      ++calls;
    });
    REQUIRE(old.IsValid() && old.IsPending());
  });
  producer.join();
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  std::thread observer([&] { REQUIRE(old.IsValid() && !old.IsPending()); });
  observer.join();

  // Cycle both producer snapshots so the first task's slot is reused. Its
  // shared query state must not make the old handle observe or cancel new work.
  for (int turn = 0; turn != 4; ++turn) {
    base::ScopedTask next;
    std::thread submit([&] {
      next = loop->PostTask([&] { ++calls; });
      REQUIRE(next.IsPending() && !old.IsPending());
    });
    submit.join();
    if (turn == 1) {
      old.Cancel();
    }
    REQUIRE(old.IsValid() && next.IsPending());
    REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  }
  REQUIRE(calls == 5);

  // Clearing a pending callback may destroy the object owning its handle.
  struct Owner {
    base::ScopedTask task;
  };
  for (bool assign : {false, true}) {
    auto owner = std::make_shared<Owner>();
    std::weak_ptr<Owner> weak = owner;
    owner->task = loop->PostTask([owner] { REQUIRE(false); });
    auto* raw = owner.get();
    owner.reset();
    if (assign) {
      raw->task = {};
    } else {
      raw->task.Cancel();
    }
    REQUIRE(weak.expired());
  }

  auto survivor = loop->PostTask([] { REQUIRE(false); });
  loop.reset();
  std::thread cleanup([task = std::move(survivor)]() mutable {
    REQUIRE(task.IsValid() && !task.IsPending());
    task.Cancel();
    task.Detach();
    REQUIRE(!task.IsValid());
  });
  cleanup.join();

  // Cancel destroys an inline capture in a pending queue. A reentrant Stop
  // must retain that slot until the active capture destructor has returned.
  struct StopOnDestroy {
    base::EventLoop* loop;
    bool* destroyed;
    int value = 42;
    StopOnDestroy(base::EventLoop& l, bool& d) : loop(&l), destroyed(&d) {}
    StopOnDestroy(StopOnDestroy&& other) noexcept
        : loop(std::exchange(other.loop, nullptr)),
          destroyed(other.destroyed),
          value(other.value) {}
    ~StopOnDestroy() {
      if (loop) {
        loop->StopAcceptingTasks();
        REQUIRE(value == 42);
        *destroyed = true;
      }
    }
    void operator()() && { REQUIRE(false); }
  };
  auto stop_loop = NewLoop();
  bool destroyed = false;
  auto cancelled = stop_loop->PostTask(StopOnDestroy(*stop_loop, destroyed));
  cancelled.Cancel();
  REQUIRE(destroyed && cancelled.IsValid() && !cancelled.IsPending());
}

void DelayedAllocationLifetime() {
  struct alignas(64) AlignedCallback {
    int* calls;
    int expected;
    std::array<int, 8> payload;
    void operator()() && {
      REQUIRE(reinterpret_cast<uintptr_t>(this) % 64 == 0);
      for (int value : payload) {
        REQUIRE(value == expected);
      }
      ++*calls;
    }
  };
  auto loop = NewLoop();
  int calls = 0;
  constexpr int count = 2048;
  for (int pass = 0; pass < 3; ++pass) {
    for (int i = 0; i < count; ++i) {
      AlignedCallback callback{&calls, pass * count + i, {}};
      callback.payload.fill(callback.expected);
      loop->PostDelayedTask(std::move(callback),
                            base::TimeDelta::FromMicroseconds(1))
          .Detach();
    }
    RunUntil(*loop, [&] { return calls == (pass + 1) * count; });
  }

  // A weak control block can outlive both its task and the processor. Returning
  // its allocation on a different thread must not use a destroyed cache.
  auto processor = std::make_unique<TestTaskProcessor>(*base::Clock::Get());
  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> capture = resource;
  auto task = processor->PostDelayedTask([resource] { REQUIRE(false); },
                                         base::TimeDelta::FromHours(1));
  std::weak_ptr<base::ScheduledTask> weak = task;
  resource.reset();
  processor.reset();
  REQUIRE(capture.expired() && !task->pending.load());
  task.reset();
  REQUIRE(weak.expired());
  std::thread release([weak = std::move(weak)]() mutable { weak.reset(); });
  release.join();
}

void ConcurrentAllocationReturns() {
  auto* cache = new base::TaskAllocationCache;
  const auto churn = [cache](unsigned char tag) {
    for (int i = 0; i < 2000; ++i) {
      auto* data = static_cast<unsigned char*>(cache->Allocate(640, 64));
      REQUIRE(reinterpret_cast<uintptr_t>(data) % 64 == 0);
      std::fill(data, data + 640, tag);
      if (i % 64 == 0) {
        std::this_thread::yield();
      }
      REQUIRE(std::all_of(data, data + 640,
                          [tag](unsigned char value) { return value == tag; }));
      cache->Deallocate(data, 640, 64);
    }
  };
  std::thread first([&] { churn(1); });
  std::thread second([&] { churn(2); });
  churn(3);
  first.join();
  second.join();
  std::vector<void*> retained;
  for (int i = 0; i < 128; ++i) {
    retained.push_back(cache->Allocate(640, 64));
  }
  auto* last = retained.back();
  retained.pop_back();
  auto* owner_last = retained.back();
  retained.pop_back();
  while (retained.size() > 64) {
    cache->Deallocate(retained.back(), 640, 64);
    retained.pop_back();
  }
  std::atomic<bool> release_started{false};
  std::thread concurrent_return(
      [cache, blocks = std::move(retained), &release_started] {
        release_started.store(true, std::memory_order_release);
        for (auto* block : blocks) {
          cache->Deallocate(block, 640, 64);
          std::this_thread::yield();
        }
      });
  while (!release_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  cache->StopCaching();
  cache->Release();
  // Both owner and foreign returns must free after shutdown, even when the
  // processor's reference has already gone away.
  cache->Deallocate(owner_last, 640, 64);
  std::thread final_return([cache, last] { cache->Deallocate(last, 640, 64); });
  concurrent_return.join();
  final_return.join();
}

void AllocationSizeBoundaries() {
  auto* cache = new base::TaskAllocationCache;
  constexpr size_t alignment = alignof(std::max_align_t);
  constexpr std::array<size_t, 7> sizes{1, 65, 129, 257, 513, 1025, 2048};
  std::array<void*, sizes.size()> blocks{};
  // Producer allocations can be returned on the owner. Later owner requests
  // must still receive their full requested extent, including at size edges.
  std::thread allocate([&] {
    for (size_t i = 0; i < sizes.size(); ++i) {
      blocks[i] = cache->Allocate(sizes[i], alignment);
    }
  });
  allocate.join();
  for (size_t i = 0; i < sizes.size(); ++i) {
    cache->Deallocate(blocks[i], sizes[i], alignment);
  }
  constexpr std::array<size_t, 7> larger{64, 128, 256, 512, 1024, 2049, 4096};
  for (size_t i = 0; i < larger.size(); ++i) {
    auto* block =
        static_cast<unsigned char*>(cache->Allocate(larger[i], alignment));
    REQUIRE(reinterpret_cast<uintptr_t>(block) % alignment == 0);
    std::fill(block, block + larger[i], static_cast<unsigned char>(i));
    blocks[i] = block;
  }
  for (size_t i = 0; i < larger.size(); ++i) {
    auto* block = static_cast<unsigned char*>(blocks[i]);
    REQUIRE(std::all_of(block, block + larger[i],
                        [i](unsigned char value) { return value == i; }));
  }
  cache->StopCaching();
  cache->Release();
  std::thread release([&] {
    for (size_t i = 0; i < larger.size(); ++i) {
      cache->Deallocate(blocks[i], larger[i], alignment);
    }
  });
  release.join();
}

}  // namespace

void MixedOwnershipOrder() {
  auto loop = NewLoop();
  std::vector<int> actual;
  std::vector<int> expected;
  std::vector<base::ScopedDelayedTask> handles;
  for (int i = 0; i < 128; ++i) {
    auto callback = [&, i] { actual.push_back(i); };
    switch (i % 4) {
      case 0:
        handles.push_back(
            loop->PostDelayedTask(callback, base::TimeDelta::Zero()));
        break;
      case 1:
        loop->PostTask(callback).Detach();
        break;
      case 2:
        std::thread([&] {
          handles.push_back(loop->PostDelayedTask(
              callback, base::TimeDelta::FromMicroseconds(-1)));
        }).join();
        break;
      case 3:
        std::thread([&] { loop->PostTask(callback).Detach(); }).join();
        break;
    }
    if (i % 2 != 0) {
      expected.push_back(i);
    }
  }
  for (int i = 0; i < 128; i += 2) {
    if (i != 10) {
      expected.push_back(i);
    }
  }
  handles[5].Cancel();
  loop->PostDelayedTask(
          [&] {
            loop->PostDelayedTask([&] { actual.push_back(128); },
                                  base::TimeDelta::Zero())
                .Detach();
          },
          base::TimeDelta::Zero())
      .Detach();
  expected.push_back(128);
  RunUntil(*loop, [&] { return actual.size() == expected.size(); });
  REQUIRE(actual == expected);
  bool destroyed = false;
  auto capture = std::shared_ptr<int>(new int, [&](int* p) {
    destroyed = true;
    delete p;
  });
  loop->PostTask([&, capture = std::move(capture)] {
        loop->StopAcceptingTasks();
        REQUIRE(!destroyed);
      })
      .Detach();
  loop->PostTask([] { REQUIRE(false); }).Detach();
  auto cancelled =
      loop->PostDelayedTask([] { REQUIRE(false); }, base::TimeDelta::Zero());
  REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  REQUIRE(destroyed && !cancelled.IsPending());
}

void ImmediateSlotLifetime() {
  base::Clock clock;
  base::ScopedTask survivor;
  base::ScopedTask after_close;
  int calls = 0;
  {
    base::TaskProcessor processor(clock);
    processor.Bind();
    auto old = processor.PostTask([&] { ++calls; });
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(calls == 1);
    auto cancelled = processor.PostTask([] { REQUIRE(false); });
    auto moved = std::move(cancelled);
    processor.BeginTurn();
    moved.Cancel();
    processor.RunTasks();
    // Both snapshots have now cycled; the first slot may be reused.
    survivor = processor.PostTask([&] { ++calls; });
    old.Cancel();
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(calls == 2);
    survivor = processor.PostTask([] { REQUIRE(false); });
    after_close = processor.PostTask([] { REQUIRE(false); });
    processor.Stop();
    survivor.Cancel();
    processor.Close();
  }
  // The deque and processor no longer exist. Handle destruction is still inert.
  after_close.Cancel();
}

void ImmediateQueueGrowthAndCapture() {
  base::Clock clock;
  base::TaskProcessor processor(clock);
  processor.Bind();
  size_t calls = 0;
  for (int turn = 0; turn != 4; ++turn) {
    auto first = processor.PostTask([] { REQUIRE(false); });
    for (size_t i = 0; i != 8192; ++i) {
      processor.PostTask([&] { ++calls; }).Detach();
    }
    first.Cancel();  // The first deque slot survives map/block growth.
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(calls == size_t(turn + 1) * 8192);
  }
  int large_calls = 0;
  auto resource = std::make_shared<int>(42);
  processor.PostTask(LargeCallback(resource, &large_calls)).Detach();
  REQUIRE(resource.use_count() == 2);
  processor.BeginTurn();
  processor.RunTasks();
  REQUIRE(large_calls == 1 && resource.use_count() == 1);
  auto cancelled =
      processor.PostTask(LargeCallback(resource, &large_calls));
  cancelled.Cancel();
  REQUIRE(resource.use_count() == 1);
  processor.BeginTurn();
  processor.RunTasks();
  REQUIRE(large_calls == 1);
  processor.Close();
}

void CloseReentrantStop() {
  base::Clock clock;
  base::TaskProcessor processor(clock);
  processor.Bind();
  int destroyed = 0;
  for (int i = 0; i != 32; ++i) {
    auto capture = std::shared_ptr<int>(new int, [&](int* p) {
      delete p;
      ++destroyed;
      processor.Stop();
    });
    processor
        .PostTask([capture = std::move(capture)] { REQUIRE(false); })
        .Detach();
  }
  processor.Close();
  REQUIRE(destroyed == 32);
}

void DetachedSubmissionKeepsScopedQueriesCorrect() {
  base::Clock clock;
  base::TaskProcessor processor(clock);
  processor.Bind();
  int calls = 0;
  base::ScopedTask old;
  for (int turn = 0; turn != 2; ++turn) {
    old = processor.PostTask([] {});
    REQUIRE(old.IsPending());
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(!old.IsPending());
  }
  for (bool producer : {false, true}) {
    auto resource = std::make_shared<int>(1);
    std::weak_ptr<int> weak = resource;
    auto post = [&] {
      bool wake = false;
      REQUIRE(processor.PostTask<false>(
          [resource, &calls] { ++calls; }, nullptr, &wake));
      REQUIRE(wake == producer);
    };
    if (producer) {
      std::thread(post).join();
    } else {
      post();
    }
    resource.reset();
    REQUIRE(!weak.expired());
    old.Cancel();
    processor.BeginTurn();
    processor.RunTasks();
    REQUIRE(weak.expired());
  }
  REQUIRE(calls == 2);
  auto scoped = processor.PostTask([&] { ++calls; });
  REQUIRE(scoped.IsPending());
  scoped.Cancel();
  REQUIRE(!scoped.IsPending());
  processor.BeginTurn();
  processor.RunTasks();
  REQUIRE(calls == 2);
  processor.Stop();
  REQUIRE(!processor.PostTask<false>([] { REQUIRE(false); }));
  processor.Close();
}

// A trivial capture can still define a user placement allocator that throws
// or reenters. Construct it before publication through the generic path;
// failure must propagate and leave reusable queue slots intact.
struct TrivialAllocatedCallback {
  static inline bool fail_allocation = false;
  int* calls;
  explicit TrivialAllocatedCallback(int* value) : calls(value) {}
  TrivialAllocatedCallback(const TrivialAllocatedCallback&) = default;
  TrivialAllocatedCallback(TrivialAllocatedCallback&&) = default;
  void operator()() { ++*calls; }
  static void* operator new(size_t bytes) {
    if (fail_allocation) {
      throw std::bad_alloc();
    }
    return ::operator new(bytes);
  }
  static void* operator new(size_t, void* storage) {
    if (fail_allocation) {
      throw std::bad_alloc();
    }
    return storage;
  }
  static void operator delete(void* value) noexcept {
    ::operator delete(value);
  }
  static void operator delete(void*, void*) noexcept {}
};
static_assert(std::is_trivially_copy_constructible_v<TrivialAllocatedCallback>);
static_assert(std::is_trivially_copyable_v<TrivialAllocatedCallback>);
static_assert(std::is_nothrow_move_constructible_v<TrivialAllocatedCallback>);
void TrivialCopyAllocationFailure() {
  base::Clock clock;
  base::TaskProcessor processor(clock);
  processor.Bind();
  int calls = 0;
  TrivialAllocatedCallback callback(&calls);
  for (bool owner : {true, false}) {
    auto submit = [&](auto&& function) {
      if (owner) {
        function();
      } else {
        std::thread(std::forward<decltype(function)>(function)).join();
      }
    };
    for (int turn = 0; turn != 2; ++turn) {
      submit([&] { (void)processor.PostTask<false>([] {}); });
      processor.BeginTurn();
      processor.RunTasks();
    }
    bool failed = false;
    TrivialAllocatedCallback::fail_allocation = true;
    submit([&] {
      try {
        (void)processor.PostTask<false>(callback);
      } catch (const std::bad_alloc&) {
        failed = true;
      }
    });
    TrivialAllocatedCallback::fail_allocation = false;
    REQUIRE(failed);
    submit([&] { (void)processor.PostTask<false>(callback); });
    processor.BeginTurn();
    processor.RunTasks();
  }
  REQUIRE(calls == 2);
  processor.Close();
}

void ConcreteHandleMoves() {
  auto loop = NewLoop();
  auto check = [&](auto post, bool delayed) {
      int calls = 0;
      auto first = post([&] { REQUIRE(false); });
      using Handle = decltype(first);
      auto replacement = post([&] { ++calls; });
      first = std::move(replacement);
      REQUIRE(!replacement.IsValid() && first.IsPending());
      first = std::move(first);
      REQUIRE(first.IsPending());
      if (delayed) {
        first.Cancel();
      }
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
      REQUIRE(calls == (delayed ? 0 : 1));
      REQUIRE(first.IsValid() && !first.IsPending());
      first.Detach();
      REQUIRE(!first.IsValid());

      // Displacing either representation can destroy the owner containing the
      // handle. The replacement must already be installed and get cancelled.
      struct Owner {
        Handle task;
      };
      auto* owner = new Owner;
      bool destroyed = false;
      auto capture = std::shared_ptr<int>(new int, [&](int* p) {
        destroyed = true;
        delete p;
        delete owner;
      });
      owner->task = post([capture] { REQUIRE(false); });
      capture.reset();
      auto next = post([] { REQUIRE(false); });
      owner->task = std::move(next);
      REQUIRE(destroyed && !next.IsValid());
      REQUIRE_OK(loop->RunOnce(base::TimeDelta::Zero()));
  };
  check([&](auto callback) { return loop->PostTask(std::move(callback)); }, false);
  check([&](auto callback) {
    return loop->PostDelayedTask(std::move(callback), base::TimeDelta::FromHours(1));
  }, true);
}

int main() {
  ConcreteHandleMoves();
  TrivialCopyAllocationFailure();
  DetachedSubmissionKeepsScopedQueriesCorrect();
  ImmediateHandleLifetime();
  CloseReentrantStop();
  ImmediateQueueGrowthAndCapture();
  ImmediateSlotLifetime();
  MixedOwnershipOrder();
  DirectCallbackStorage();
  CallbackForms();
  CaptureLifetime();
  ProducerLifetime();
  DelayedAllocationLifetime();
  ConcurrentAllocationReturns();
  AllocationSizeBoundaries();
  std::cout << "callback storage and lifetime passed\n";
}
