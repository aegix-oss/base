#ifndef BASE_TIMER_H_
#define BASE_TIMER_H_

#include <memory>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "base/timestamp.h"

namespace base {
namespace internal {
struct ScheduledTask;
}
class EventLoop;
using TimerCallback = absl::AnyInvocable<void()>;

// Owner-thread-only, reusable, one-shot timer. Not automatically periodic.
// SetDeadline reuses the same node and callback; the callback may rearm or
// destroy its Timer. A Timer may outlive the loop but cannot schedule after
// loop destruction. It never owns or extends the lifetime of its EventLoop.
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
  absl::Status SetDeadline(Timestamp deadline);
  // Idempotent. Removes the pending schedule but retains callback captures for
  // reuse. Does not abort a callback that has already started executing.
  void Cancel();
  // False before initial SetDeadline, after Cancel/firing, or after loop death.
  // The scheduler clears the pending state before invoking the callback.
  bool IsSet() const;
  // Returns Zero when unset; otherwise the scheduled absolute deadline.
  Timestamp deadline() const;

 private:
  friend class EventLoop;
  explicit Timer(std::shared_ptr<internal::ScheduledTask> task);
  std::shared_ptr<internal::ScheduledTask> task_;
};
}  // namespace base
#endif  // BASE_TIMER_H_
