#include "base/network/network_monitor.h"

#include "base/coroutine/coroutine.h"
#include "base/executor.h"
#include "base/tests/test_support.h"

namespace coro = base::coro;
using namespace base;

namespace base::internal {
struct NetworkMonitorTestAccess {
  static auto Open(Executor& executor,
                   std::function<StatusOr<NetworkSnapshot>()> reader) {
    return NetworkMonitor::Create(executor, {TimeDelta::FromMilliseconds(10)},
                                  std::move(reader));
  }
};
}  // namespace base::internal

std::unique_ptr<NetworkMonitor> NewMonitor(
    Executor& executor,
    std::function<StatusOr<NetworkSnapshot>()> reader) {
  auto opened =
      internal::NetworkMonitorTestAccess::Open(executor, std::move(reader));
  REQUIRE(opened.ok());
  return std::move(*opened);
}

NetworkSnapshot Sample(const char* name = "test") {
  NetworkSnapshot sample;
  sample.interfaces.push_back({1, name, true, 1500, {}});
  return sample;
}

void ChangesAndRecovery(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    int reads = 0;
    auto monitor = NewMonitor(executor, [&]() -> StatusOr<NetworkSnapshot> {
      ++reads;
      if (reads == 4) {
        return UnavailableError("read failed");
      }
      return Sample(reads < 3 ? "old" : "new");
    });
    auto first = co_await monitor->async_wait_change();
    REQUIRE(first.ok() && first->generation == 1);
    REQUIRE(IsFailedPrecondition(monitor->Start([](auto) {})));
    auto changed = co_await monitor->async_wait_change();
    REQUIRE(changed.ok() && changed->generation == 2 && reads == 3);
    REQUIRE(IsUnavailable((co_await monitor->async_wait_change()).status()));
    REQUIRE(IsUnavailable(monitor->snapshot().status()));
    auto recovered = co_await monitor->async_wait_change();
    REQUIRE(recovered.ok() && recovered->generation == 3);
    REQUIRE_OK(co_await monitor->async_close());
    REQUIRE_OK(co_await monitor->async_close());
    REQUIRE(IsCancelled((co_await monitor->async_wait_change()).status()));
    monitor.reset();
    REQUIRE(first->interfaces[0].name == "old");
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void ModesCancellationAndClose(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto callback_monitor = NewMonitor(executor, [] { return Sample(); });
    REQUIRE_OK(callback_monitor->Start([](auto) {}));
    REQUIRE(IsFailedPrecondition(
        (co_await callback_monitor->async_wait_change()).status()));
    REQUIRE_OK(co_await callback_monitor->async_close());

    int attempts = 0;
    auto retry = NewMonitor(executor, [&]() -> StatusOr<NetworkSnapshot> {
      if (++attempts == 1) {
        return UnavailableError("initial read failed");
      }
      return Sample();
    });
    REQUIRE(IsUnavailable((co_await retry->async_wait_change()).status()));
    auto initial = co_await retry->async_wait_change();
    REQUIRE(initial.ok() && initial->generation == 1);
    REQUIRE_OK(co_await retry->async_close());

    auto monitor = NewMonitor(executor, [] { return Sample(); });
    REQUIRE((co_await monitor->async_wait_change()).ok());
    // Cancelling a wait leaves the monitor reusable and sampling active.
    auto race =
        co_await coro::anyOf(monitor->async_wait_change(), executor.Yield());
    REQUIRE(!std::get<0>(race) && std::get<1>(race));
    auto control = [&]() -> coro::Task<void> {
      REQUIRE(IsFailedPrecondition(
          (co_await monitor->async_wait_change()).status()));
      REQUIRE_OK(co_await monitor->async_close());
    };
    auto closed = co_await coro::allOf(monitor->async_wait_change(), control());
    REQUIRE(IsCancelled(std::get<0>(closed).status()));
    monitor.reset();
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void BufferedLatestAndEarlyCancel(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    int reads = 0;
    auto monitor = NewMonitor(executor, [&] {
      ++reads;
      return Sample(reads < 3 ? "old" : "latest");
    });
    // Merely creating (or early-cancelling) an awaiter must not start sampling.
    {
      auto unregistered = monitor->async_wait_change();
      REQUIRE(unregistered.await_early_cancel());
      REQUIRE(reads == 0);
    }
    REQUIRE((co_await monitor->async_wait_change()).ok());
    auto timer = executor.event_loop().CreateTimer();
    REQUIRE(timer.ok());
    REQUIRE_OK((*timer)->SetDeadline(executor.event_loop().clock().Now() +
                                     TimeDelta::FromMilliseconds(55)));
    REQUIRE_OK(co_await (*timer)->async_wait());
    auto latest = co_await monitor->async_wait_change();
    REQUIRE(latest.ok() && latest->interfaces[0].name == "latest");
    REQUIRE(latest->generation == 2);
    REQUIRE_OK(co_await monitor->async_close());
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void CancelQueuedDeliveryAndDrain(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto monitor = NewMonitor(executor, [] { return Sample(); });
    coro::Event interrupt;
    // The initial result is queued; cancel before its notification executes.
    auto interrupt_now = [&]() -> coro::Task<void> {
      interrupt.trigger();
      co_return;
    };
    auto waiting = [&]() -> coro::Task<void> {
      auto race =
          co_await coro::anyOf(monitor->async_wait_change(), interrupt.get());
      REQUIRE(!std::get<0>(race));
    };
    co_await coro::allOf(waiting(), interrupt_now());
    auto initial = co_await monitor->async_wait_change();
    REQUIRE(initial.ok() && initial->generation == 1);

    // Existing notification timers can drain after ordinary admission stops.
    auto close = [&]() -> coro::Task<void> {
      executor.event_loop().StopAcceptingTasks();
      REQUIRE_OK(co_await monitor->async_close());
    };
    auto results = co_await coro::allOf(monitor->async_wait_change(), close());
    REQUIRE(IsCancelled(std::get<0>(results).status()));
    done = true;
    executor.Shutdown();
  });
  REQUIRE(done);
}

void FinallyClosesOnCancellation(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool cleaned = false;
  executor.Run([&]() -> coro::Task<void> {
    auto monitor = NewMonitor(executor, [] { return Sample(); });
    REQUIRE((co_await monitor->async_wait_change()).ok());
    co_await coro::try_([&]() -> coro::Task<void> {
      executor.Shutdown();
      co_await monitor->async_wait_change();
      REQUIRE(false);
    }).finally([&]() -> coro::Task<void> {
      REQUIRE_OK(co_await monitor->async_close());
      monitor.reset();
      cleaned = true;
    });
  });
  REQUIRE(cleaned);
}

void WorkerMode(CoroutineResumeMode mode) {
  Executor executor({}, mode);
  bool done = false;
  executor.Start();
  executor.Spawn([&]() -> coro::Task<void> {
    REQUIRE(executor.IsCurrent());
    auto monitor = NewMonitor(executor, [] { return Sample(); });
    REQUIRE((co_await monitor->async_wait_change()).ok());
    REQUIRE_OK(co_await monitor->async_close());
    done = true;
    executor.Stop();
  });
  executor.Join();
  REQUIRE(done);
}

int main() {
  for (auto mode : {CoroutineResumeMode::kBaseChained,
                    CoroutineResumeMode::kCorralFifo}) {
    ChangesAndRecovery(mode);
    ModesCancellationAndClose(mode);
    BufferedLatestAndEarlyCancel(mode);
    CancelQueuedDeliveryAndDrain(mode);
    FinallyClosesOnCancellation(mode);
    WorkerMode(mode);
  }
}
