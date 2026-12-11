#ifndef BASE_COROUTINE_TIMER_AWAITER_H_
#define BASE_COROUTINE_TIMER_AWAITER_H_

#include <memory>
#include <type_traits>
#include <utility>

#include <corral/defs.h>

#include "base/status.h"

namespace base {
class Timer;
namespace internal {
struct ScheduledTask;
class TaskScheduler;
}  // namespace internal
namespace coro {
namespace detail {
class TimerContext;
}  // namespace detail

// One owner-thread wait on a coroutine-mode Timer. The Timer may be destroyed
// while suspended, but the EventLoop must live until the wait is completed or
// cancelled. Moving an awaiter is allowed only before registering its wait.
class TimerAwaiter {
 public:
  TimerAwaiter(TimerAwaiter&& other) noexcept;
  ~TimerAwaiter();
  TimerAwaiter(const TimerAwaiter&) = delete;
  TimerAwaiter& operator=(const TimerAwaiter&) = delete;

  bool await_ready() const noexcept { return false; }
  bool await_suspend(corral::Handle continuation);
  Status await_resume();
  std::true_type await_early_cancel() noexcept;
  std::true_type await_cancel(corral::Handle) noexcept;

 private:
  friend class ::base::Timer;
  friend class detail::TimerContext;
  explicit TimerAwaiter(std::shared_ptr<detail::TimerContext> context)
      : context_(std::move(context)) {}
  std::shared_ptr<detail::TimerContext> context_;
  Status result_;
  corral::Handle continuation_{};
  bool registered_ = false;
  bool completed_ = false;
};

namespace detail {
// Shared by the Timer and its awaiters, without extending EventLoop lifetime.
// Scheduler callbacks borrow this context weakly to avoid ownership cycles.
class TimerContext {
 public:
  static std::shared_ptr<TimerContext> Create(
      internal::TaskScheduler& scheduler);
  ~TimerContext();
  const std::shared_ptr<internal::ScheduledTask>& task() const { return task_; }
  void OnSet();
  void Cancel();
  void Close();

 private:
  friend class ::base::coro::TimerAwaiter;
  enum class Phase { kUnset, kPending, kCompleted };
  internal::TaskScheduler* scheduler() const;
  bool Prepare(TimerAwaiter& waiter);
  void Release(TimerAwaiter& waiter, bool cancel);
  void Complete(Status result, bool defer);
  void Resume();
  std::shared_ptr<internal::ScheduledTask> task_;
  // A reusable deferred notification for Cancel/destruction, also usable when
  // the loop has stopped accepting ordinary tasks. It never measures a wait.
  std::shared_ptr<internal::ScheduledTask> notification_;
  TimerAwaiter* waiter_ = nullptr;
  Phase phase_ = Phase::kUnset;
  Status result_;
  bool closed_ = false;
  bool notification_pending_ = false;
};
}  // namespace detail

// Keep the short, per-wait operations visible to the coroutine's translation
// unit so they can be inlined without requiring whole-program optimization.
inline TimerAwaiter::~TimerAwaiter() {
  if (registered_) {
    context_->Release(*this, true);
  }
}

inline bool TimerAwaiter::await_suspend(corral::Handle continuation) {
  if (!context_) {
    result_ = FailedPreconditionError("async_wait requires a coroutine Timer");
    return false;
  }
  if (context_->Prepare(*this)) {
    return false;
  }
  continuation_ = continuation;
  return true;
}

inline Status TimerAwaiter::await_resume() {
  if (registered_) {
    context_->Release(*this, false);
  }
  return std::move(result_);
}

}  // namespace coro
}  // namespace base
#endif  // BASE_COROUTINE_TIMER_AWAITER_H_
