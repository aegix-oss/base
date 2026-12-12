#ifndef BASE_TIMER_H_
#define BASE_TIMER_H_

#include <memory>

#include "base/status.h"
#include "base/timestamp.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/timer_awaiter.h"
#endif

namespace base {
namespace internal {
struct ScheduledTask;
}
class EventLoop;

// Owner-thread-only, reusable, one-shot timer. Not automatically periodic.
// Thread-affinity assertions on ordinary operations are debug-only; callers
// must still obey the owner-thread contract in release builds.
// SetDeadline reuses the same scheduling node. In callback mode, the callback
// may rearm or destroy its Timer. A Timer may outlive the loop but cannot
// schedule after loop Close; active coroutine waits must finish before Close.
// It never owns or extends the lifetime of its EventLoop.
class Timer {
 public:
  ~Timer();
  Timer(const Timer&) = delete;
  Timer& operator=(const Timer&) = delete;
  Timer(Timer&&) = delete;
  Timer& operator=(Timer&&) = delete;

  // Absolute deadline in the owning loop's Clock domain. Zero is invalid;
  // infinity leaves the timer set without a finite wake deadline. An unchanged
  // pending deadline preserves its place among equal-deadline entries. A new
  // deadline/cancel-and-set gets a new scheduling sequence. Past deadlines are
  // delivered by a later dispatch phase, never inline in this call.
  base::Status SetDeadline(Timestamp deadline);
  // Idempotent. Removes the pending schedule. Callback mode retains captures
  // for reuse and does not abort a callback that has already started executing.
  // Coroutine mode completes a pending wait with Cancelled, without reentrancy.
  void Cancel();
  // False before initial SetDeadline, after Cancel/firing, or after loop Close.
  // The scheduler clears the pending flag before invoking the callback.
  bool IsSet() const;
  // Returns Zero when unset; otherwise the scheduled absolute deadline.
  Timestamp deadline() const;

#if BASE_ENABLE_COROUTINES
  // Only timers created with EventLoop::CreateTimer() support async_wait.
  // One waiter at a time; SetDeadline moves its expiry without completing it.
  // Expiry returns OK; external Cancel/destruction returns Cancelled, deferred
  // to a later dispatch phase. Corral cancellation removes the pending wait.
  // Completion before registration is retained and consumed once. Unset,
  // already-consumed, callback-mode, or concurrently awaited timers return
  // FailedPrecondition. The EventLoop must outlive every active wait.
  coro::TimerAwaiter async_wait();
#endif

 private:
  friend class EventLoop;
  explicit Timer(std::shared_ptr<internal::ScheduledTask> task);
  std::shared_ptr<internal::ScheduledTask> task_;
#if BASE_ENABLE_COROUTINES
  explicit Timer(std::shared_ptr<coro::detail::TimerContext> context);
  // Null for callback mode. A Timer's mode never changes after construction.
  std::shared_ptr<coro::detail::TimerContext> wait_context_;
#endif
};
}  // namespace base
#endif  // BASE_TIMER_H_
