#include "base/executor.h"

#include "base/coroutine/coroutine.h"

namespace coro = base::coro;

#include <memory>

#include "base/tests/test_support.h"

using base::TimeDelta;
using base::Timestamp;

std::unique_ptr<base::Timer> NewTimer(base::EventLoop& loop) {
  auto result = loop.CreateTimer();
  REQUIRE(result.ok());
  return std::move(*result);
}

void ModesAndReuse(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    REQUIRE(base::IsFailedPrecondition(co_await timer->async_wait()));
    REQUIRE(!timer->SetDeadline(Timestamp::Zero()).ok());
    REQUIRE(!timer->IsSet());

    int callbacks = 0;
    auto callback = loop.CreateTimer([&] { ++callbacks; });
    REQUIRE(callback.ok());
    REQUIRE(base::IsFailedPrecondition(co_await (*callback)->async_wait()));
    REQUIRE_OK((*callback)->SetDeadline(loop.clock().Now()));
    for (int i = 0; i != 3; ++i) {
      const auto deadline = loop.clock().Now() + TimeDelta::FromMilliseconds(2);
      REQUIRE_OK(timer->SetDeadline(deadline));
      REQUIRE(timer->IsSet() && timer->deadline() == deadline);
      REQUIRE_OK(co_await timer->async_wait());
      REQUIRE(loop.clock().Now() >= deadline);
      REQUIRE(!timer->IsSet() && timer->deadline() == Timestamp::Zero());
      REQUIRE(base::IsFailedPrecondition(co_await timer->async_wait()));
    }
    REQUIRE(callbacks == 1);

    // Retain an expiry that happens before async_wait, and consume it once.
    REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    co_await executor.Yield();
    co_await executor.Yield();
    REQUIRE(!timer->IsSet());
    REQUIRE_OK(co_await timer->async_wait());
    REQUIRE(base::IsFailedPrecondition(co_await timer->async_wait()));

    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    timer->Cancel();
    timer->Cancel();
    REQUIRE(base::IsCancelled(co_await timer->async_wait()));
    REQUIRE(base::IsFailedPrecondition(co_await timer->async_wait()));
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void RescheduleAndSingleWaiter(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    // A due timer can be postponed before its ready entry is dispatched.
    REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    auto later = Timestamp::Zero();
    loop.PostTask([&] {
          later = loop.clock().Now() + TimeDelta::FromMilliseconds(3);
          REQUIRE_OK(timer->SetDeadline(later));
          REQUIRE(!timer->SetDeadline(Timestamp::Zero()).ok());
          REQUIRE(timer->deadline() == later);
        })
        .Detach();
    REQUIRE_OK(co_await timer->async_wait());
    REQUIRE(later.IsInitialized() && loop.clock().Now() >= later);

    // Move a pending wait to infinity, then bring it forward to the past.
    auto controller = loop.CreateTimer([&] {
      REQUIRE(timer->IsSet() && timer->deadline().IsInfinite());
      REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    });
    REQUIRE(controller.ok());
    REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    loop.PostTask([&] {
          REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
          REQUIRE_OK((*controller)
                         ->SetDeadline(loop.clock().Now() +
                                       TimeDelta::FromMilliseconds(2)));
        })
        .Detach();
    REQUIRE_OK(co_await timer->async_wait());

    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    loop.PostTask([&] { REQUIRE_OK(timer->SetDeadline(loop.clock().Now())); })
        .Detach();
    auto results =
        co_await coro::allOf(timer->async_wait(), timer->async_wait());
    REQUIRE(std::get<0>(results).ok());
    REQUIRE(base::IsFailedPrecondition(std::get<1>(results)));
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void CancelAndDestroy(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    bool returned = false;
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    loop.PostTask([&] {
          timer->Cancel();
          REQUIRE(!returned && !timer->IsSet());
          // Re-arm before the cancelled waiter has received its result.
          REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
        })
        .Detach();
    REQUIRE(base::IsCancelled(co_await timer->async_wait()));
    returned = true;
    REQUIRE(timer->IsSet());
    loop.PostTask([&] { REQUIRE_OK(timer->SetDeadline(loop.clock().Now())); })
        .Detach();
    REQUIRE_OK(co_await timer->async_wait());

    returned = false;
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    loop.PostTask([&] {
          timer.reset();
          REQUIRE(!returned);  // Destruction must not reenter the waiting
                               // coroutine.
        })
        .Detach();
    REQUIRE(base::IsCancelled(co_await timer->async_wait()));
    returned = true;
    REQUIRE(!timer);

    // Awaiters obtained before destruction retain safe cancellation state.
    timer = NewTimer(loop);
    auto wait = timer->async_wait();
    timer.reset();
    REQUIRE(base::IsCancelled(co_await std::move(wait)));
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void CorralCancellation(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    auto race = co_await coro::anyOf(timer->async_wait(), executor.Yield());
    REQUIRE(!std::get<0>(race) && std::get<1>(race));
    REQUIRE(!timer->IsSet());

    // Cancelling a completed-but-not-delivered old wait must preserve a new
    // schedule, and must invalidate the queued cancellation notification.
    coro::Event interrupt;
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    loop.PostTask([&] {
          timer->Cancel();
          REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
          interrupt.trigger();
        })
        .Detach();
    auto cancelled = co_await coro::anyOf(timer->async_wait(), interrupt.get());
    REQUIRE(!std::get<0>(cancelled) && std::get<1>(cancelled));
    REQUIRE(timer->IsSet());
    co_await executor.Yield();
    REQUIRE(timer->IsSet());
    REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    REQUIRE_OK(co_await timer->async_wait());
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

void SameBatchAndStoppedAdmission(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    auto cancelling = loop.CreateTimer([&] { timer->Cancel(); });
    REQUIRE(cancelling.ok());
    const auto now = loop.clock().Now();
    REQUIRE_OK((*cancelling)->SetDeadline(now));
    REQUIRE_OK(timer->SetDeadline(now));
    REQUIRE(base::IsCancelled(co_await timer->async_wait()));

    // An existing Timer is still usable after ordinary admission is closed.
    auto destroy = loop.CreateTimer([&] { timer.reset(); });
    REQUIRE(destroy.ok());
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    REQUIRE_OK((*destroy)->SetDeadline(loop.clock().Now()));
    loop.StopAcceptingTasks();
    REQUIRE(base::IsCancelled(co_await timer->async_wait()));
    REQUIRE(!timer);
    done = true;
    // Ordinary EventLoop admission is already closed, so no drain fence can
    // be posted. Timer cleanup above has completed; request immediate exit.
    executor.Shutdown();
  });
  REQUIRE(done);
}

void ShutdownAndLoopLifetime(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool unwound = false;
  executor.Run([&]() -> coro::Task<void> {
    struct Guard {
      bool& unwound;
      ~Guard() { unwound = true; }
    } guard{unwound};
    auto timer = NewTimer(executor.event_loop());
    REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
    executor.Shutdown();
    co_await timer->async_wait();
    REQUIRE(false);
  });
  REQUIRE(unwound);

  auto loop = NewLoop();
  auto timer = NewTimer(*loop);
  REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
  loop.reset();
  REQUIRE(!timer->IsSet());
  REQUIRE(!timer->SetDeadline(Timestamp::Infinite()).ok());
  timer->Cancel();
  auto wait = timer->async_wait();
  REQUIRE(!wait.await_suspend(std::noop_coroutine()));
  REQUIRE(base::IsFailedPrecondition(wait.await_resume()));
  timer.reset();
}

void DeferredNotificationReuse(base::CoroutineResumeMode mode) {
  base::Executor executor("", mode);
  bool done = false;
  executor.Run([&]() -> coro::Task<void> {
    auto& loop = executor.event_loop();
    auto timer = NewTimer(loop);
    for (int i = 0; i != 8; ++i) {
      REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
      // From the second iteration onward, this queues the next cancellation
      // while the preceding notification is still resuming its waiter.
      auto cancel = [&]() -> coro::Task<void> {
        timer->Cancel();
        co_return;
      };
      auto results = co_await coro::allOf(timer->async_wait(), cancel());
      REQUIRE(base::IsCancelled(std::get<0>(results)));

      // Cancel a queued notification through corral, then immediately reuse
      // the same timer; the stale notification must not resume the new wait.
      coro::Event interrupt;
      REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
      auto cancel_wait = [&]() -> coro::Task<void> {
        timer->Cancel();
        REQUIRE_OK(timer->SetDeadline(Timestamp::Infinite()));
        interrupt.trigger();
        co_return;
      };
      auto wait = [&]() -> coro::Task<void> {
        auto result =
            co_await coro::anyOf(timer->async_wait(), interrupt.get());
        REQUIRE(!std::get<0>(result));
        REQUIRE(timer->IsSet());
      };
      co_await coro::allOf(wait(), cancel_wait());
    }
    REQUIRE_OK(timer->SetDeadline(loop.clock().Now()));
    REQUIRE_OK(co_await timer->async_wait());
    done = true;
    executor.Stop();
  });
  REQUIRE(done);
}

int main() {
  for (auto mode : {base::CoroutineResumeMode::kCorralFifo,
                    base::CoroutineResumeMode::kBaseChained}) {
    ModesAndReuse(mode);
    RescheduleAndSingleWaiter(mode);
    CancelAndDestroy(mode);
    CorralCancellation(mode);
    SameBatchAndStoppedAdmission(mode);
    ShutdownAndLoopLifetime(mode);
    DeferredNotificationReuse(mode);
  }
}
