#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include "base/tests/test_support.h"

namespace {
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
  for (bool delayed : {false, true}) {
    for (bool cancel : {false, true}) {
      auto resource = std::make_shared<int>(42);
      std::weak_ptr<int> weak = resource;
      auto task =
          loop->PostDelayedTask(LargeCallback(resource, &calls),
                                delayed ? base::TimeDelta::FromMicroseconds(1)
                                        : base::TimeDelta::Zero());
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
  }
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
    base::ScopedTask task;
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

  // A weak control block can outlive both its task and the scheduler. Returning
  // its allocation on a different thread must not use a destroyed cache.
  auto scheduler =
      std::make_unique<TestTaskScheduler>(*base::Clock::Get());
  auto resource = std::make_shared<int>(42);
  std::weak_ptr<int> capture = resource;
  auto task = scheduler->Post([resource] { REQUIRE(false); },
                              base::TimeDelta::FromHours(1));
  std::weak_ptr<base::internal::ScheduledTask> weak = task;
  resource.reset();
  scheduler.reset();
  REQUIRE(capture.expired() && !task->pending.load());
  task.reset();
  REQUIRE(weak.expired());
  std::thread release([weak = std::move(weak)]() mutable { weak.reset(); });
  release.join();
}

void ConcurrentAllocationReturns() {
  auto* cache = new base::internal::TaskAllocationCache;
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
  // scheduler's reference has already gone away.
  cache->Deallocate(owner_last, 640, 64);
  std::thread final_return([cache, last] { cache->Deallocate(last, 640, 64); });
  concurrent_return.join();
  final_return.join();
}

void AllocationSizeBoundaries() {
  auto* cache = new base::internal::TaskAllocationCache;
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

int main() {
  DirectCallbackStorage();
  CallbackForms();
  CaptureLifetime();
  ProducerLifetime();
  DelayedAllocationLifetime();
  ConcurrentAllocationReturns();
  AllocationSizeBoundaries();
  std::cout << "callback storage and lifetime passed\n";
}
