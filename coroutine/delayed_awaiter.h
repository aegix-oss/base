#ifndef BASE_COROUTINE_DELAYED_AWAITER_H_
#define BASE_COROUTINE_DELAYED_AWAITER_H_

#include <corral/Task.h>
#include <exception>

#include <optional>
#include <stdexcept>

#include "base/check.h"
#include "base/event_loop.h"

namespace base {
namespace coro {

// A leaf awaiter implementing corral's synchronous cancellation protocol.
// All methods and destruction run on the EventLoop owner. The coroutine frame
// must keep the loop alive until this wait finishes or is cancelled.
// Suspension checks thread affinity in debug builds only.
class DelayedAwaiter {
 public:
  DelayedAwaiter(EventLoop& loop, TimeDelta delay)
      : loop_(loop), delay_(delay) {}
  DelayedAwaiter(EventLoop& loop, Timestamp deadline)
      : loop_(loop), deadline_(deadline) {}
  DelayedAwaiter(DelayedAwaiter&&) noexcept = default;
  DelayedAwaiter(const DelayedAwaiter&) = delete;

  bool await_ready() const noexcept { return false; }
  void await_suspend(corral::Handle continuation) {
    BASE_DCHECK(loop_.IsOnLoopThread());
    auto delay = delay_;
    if (deadline_) {
      if (!deadline_->IsInitialized()) {
        throw std::runtime_error("invalid coroutine wait deadline");
      }
      if (deadline_->IsInfinite()) {
        delay = TimeDelta::Infinite();
      } else {
        const auto now = loop_.clock().Now();
        delay = *deadline_ > now ? *deadline_ - now : TimeDelta::Zero();
      }
    }
    task_ =
        loop_.PostDelayedTask([continuation] { continuation.resume(); }, delay);
    if (!task_.IsValid()) {
      throw std::runtime_error("EventLoop rejected coroutine wait");
    }
  }
  void await_resume() const noexcept {}
  std::true_type await_cancel(corral::Handle) noexcept {
    // Cancellation also invalidates an already extracted ready notification.
    // Returning true promises that no callback will resume this wait later.
    task_.Cancel();
    return {};
  }

 private:
  EventLoop& loop_;
  TimeDelta delay_ = TimeDelta::Zero();
  std::optional<Timestamp> deadline_;
  ScopedDelayedTask task_;
};
}  // namespace coro
}  // namespace base
#endif
