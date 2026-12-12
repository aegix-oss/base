#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "base/executor.h"
#include "base/tests/test_support.h"

#if !defined(_WIN32)
#include <dirent.h>
#endif

namespace {
using SteadyClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Totals {
  uint64_t posts = 0;
  uint64_t invokes = 0;
  uint64_t cancelled = 0;
  uint64_t owner_posts = 0;
  uint64_t cleanups = 0;
};

template <class Callback>
void Rejected(Callback&& callback) {
  bool rejected = false;
  try {
    callback();
  } catch (const std::logic_error&) {
    rejected = true;
  }
  REQUIRE(rejected);
}

void CheckStopped(base::Executor& executor) {
  Rejected([&] { executor.Post([] { REQUIRE(false); }); });
  Rejected([&] { executor.Invoke([] { REQUIRE(false); }); });
#if BASE_ENABLE_COROUTINES
  Rejected([&] {
    executor.Spawn([]() -> base::coro::Task<void> {
      REQUIRE(false);
      co_return;
    });
  });
#endif
}

void Ready(std::future<void>& future) {
  REQUIRE(future.wait_for(10s) == std::future_status::ready);
  future.get();
}

uint64_t Resources() {
#if defined(_WIN32)
  DWORD count = 0;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &count));
  return count;
#else
#if defined(__APPLE__)
  auto* directory = opendir("/dev/fd");
#else
  auto* directory = opendir("/proc/self/fd");
#endif
  REQUIRE(directory);
  uint64_t count = 0;
  while (auto* entry = readdir(directory)) {
    if (entry->d_name[0] != '.') {
      ++count;
    }
  }
  REQUIRE(closedir(directory) == 0);
  return count;
#endif
}

void ParallelWork(size_t producers, size_t tasks, Totals& totals) {
  base::Executor executor;
  CheckStopped(executor);
  executor.Start();
  std::vector<size_t> expected(producers);
  size_t posts = 0, invokes = 0;
  std::vector<std::thread> threads;
  for (size_t producer = 0; producer < producers; ++producer) {
    threads.emplace_back([&, producer] {
      REQUIRE(!executor.IsCurrent());
      for (size_t sequence = 0; sequence < tasks; ++sequence) {
        executor.Post([&, producer, sequence] {
          REQUIRE(executor.IsCurrent());
          REQUIRE(base::Executor::Current() == &executor);
          REQUIRE(expected[producer]++ == sequence);
          ++posts;
        });
        if ((sequence % 32) == 0) {
          const auto observed = executor.Invoke([&] {
            REQUIRE(executor.IsCurrent());
            ++invokes;
            return expected[producer];
          });
          REQUIRE(observed == sequence + 1);
        }
      }
    });
  }
  // The API contract waits for submission calls, not for queued callbacks.
  for (auto& thread : threads) {
    thread.join();
  }
  executor.Stop();
  CheckStopped(executor);
  executor.Join();
  CheckStopped(executor);
  REQUIRE(posts == producers * tasks);
  REQUIRE(invokes == producers * ((tasks + 31) / 32));
  for (auto value : expected) {
    REQUIRE(value == tasks);
  }
  totals.posts += posts;
  totals.invokes += invokes;
}

void CancelQueued(size_t producers, size_t tasks, Totals& totals) {
  base::Executor executor;
  executor.Start();
  const auto owner = executor.Invoke([] { return std::this_thread::get_id(); });
  std::promise<void> entered, release;
  auto entered_result = entered.get_future();
  auto gate = release.get_future().share();
  executor.Post([&] {
    entered.set_value();
    gate.wait();
  });
  Ready(entered_result);
  size_t destroyed = 0, executed = 0;
  struct Capture {
    std::thread::id owner;
    size_t& destroyed;

    ~Capture() {
      REQUIRE(std::this_thread::get_id() == owner);
      ++destroyed;
    }
  };
  std::vector<std::thread> threads;
  for (size_t producer = 0; producer < producers; ++producer) {
    threads.emplace_back([&] {
      for (size_t i = 0; i < tasks; ++i) {
        auto capture = std::make_unique<Capture>(owner, destroyed);
        executor.Post(
            [capture = std::move(capture), &executed] { ++executed; });
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  executor.Shutdown();
  CheckStopped(executor);
  release.set_value();
  executor.Join();
  REQUIRE(executed == 0 && destroyed == producers * tasks);
  totals.cancelled += destroyed;
}

void OwnerAndNestedRun(Totals& totals) {
  base::Executor executor;
  const auto owner = std::this_thread::get_id();
  size_t count = 0;
  std::function<void()> next = [&] {
    REQUIRE(std::this_thread::get_id() == owner);
    REQUIRE(executor.IsCurrent());
    if (++count == 64) {
      executor.Stop();
      CheckStopped(executor);
    } else {
      executor.Post(next);
    }
  };
  executor.Run([&, value = std::make_unique<int>(42)] {
    REQUIRE(*value == 42);
    base::Executor nested;
    nested.Run([&] {
      REQUIRE(nested.IsCurrent() && executor.IsCurrent());
      REQUIRE(base::Executor::Current() == &nested);
      nested.Stop();
    });
    REQUIRE(base::Executor::Current() == &executor);
    executor.Post(next);
  });
  REQUIRE(count == 64 && !executor.IsCurrent());
  REQUIRE(base::Executor::Current() == nullptr);
  totals.owner_posts += count;
}

#if BASE_ENABLE_COROUTINES
void StopThenShutdown(Totals& totals) {
  base::Executor executor;
  executor.Start();
  std::promise<void> entered;
  auto ready = entered.get_future();
  size_t cleaned = 0;
  executor.Spawn([&]() -> base::coro::Task<void> {
    co_await base::coro::try_([&]() -> base::coro::Task<void> {
      entered.set_value();
      co_await executor.WaitFor(base::TimeDelta::Infinite());
      REQUIRE(false);
    }).finally([&]() -> base::coro::Task<void> {
      REQUIRE(executor.IsCurrent());
      co_await executor.WaitFor(base::TimeDelta::FromMilliseconds(1));
      REQUIRE(executor.IsCurrent());
      ++cleaned;
    });
  });
  Ready(ready);
  executor.Stop();
  CheckStopped(executor);
  // Give the driver a chance to drain its fence and wait on the live nursery.
  // Shutdown must still wake it even though running_ is already false.
  std::this_thread::sleep_for(1ms);
  executor.Shutdown();
  executor.Join();
  REQUIRE(cleaned == 1);
  totals.cleanups += cleaned;
}
#endif

void Round(size_t producers, size_t tasks, Totals& totals) {
  ParallelWork(producers, tasks, totals);
  CancelQueued(producers, std::max<size_t>(1, tasks / 4), totals);
  OwnerAndNestedRun(totals);
#if BASE_ENABLE_COROUTINES
  StopThenShutdown(totals);
#endif
}
}  // namespace

int main(int argc, char** argv) {
  const int seconds = argc > 1 ? std::stoi(argv[1]) : 2;
  const size_t producers = argc > 2 ? std::stoul(argv[2]) : 4;
  const size_t tasks = argc > 3 ? std::stoul(argv[3]) : 512;
  REQUIRE(seconds > 0 && seconds <= 3600);
  REQUIRE(producers > 0 && producers <= 32 && tasks > 0 && tasks <= 16384);
  Totals warmup;
  for (int i = 0; i < 3; ++i) {
    Round(producers, tasks, warmup);
  }
  const auto initial_resources = Resources();
  const auto start = SteadyClock::now();
  auto progress = start;
  Totals totals;
  size_t rounds = 0;
  do {
    Round(producers, tasks, totals);
    ++rounds;
    REQUIRE(Resources() <= initial_resources);
    if (SteadyClock::now() - progress >= 10s) {
      std::cout << "progress rounds=" << rounds << " posts=" << totals.posts
                << " resources=" << Resources() << std::endl;
      progress = SteadyClock::now();
    }
  } while (SteadyClock::now() - start < std::chrono::seconds(seconds));
  std::cout << "PASS seconds=" << seconds << " producers=" << producers
            << " rounds=" << rounds << " posts=" << totals.posts
            << " invokes=" << totals.invokes
            << " cancelled=" << totals.cancelled
            << " owner_posts=" << totals.owner_posts
            << " cleanups=" << totals.cleanups
            << " resources_before=" << initial_resources
            << " resources_after=" << Resources() << std::endl;
}
