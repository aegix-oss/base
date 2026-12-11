#include "base/timer.h"

#include <utility>

#include "base/task_scheduler.h"

namespace base {

Timer::~Timer() {
#if BASE_ENABLE_COROUTINES
  if (wait_context_) {
    wait_context_->Close();
    return;
  }
#endif
  Cancel();
}

base::Status Timer::SetDeadline(Timestamp deadline) {
  if (!deadline.IsInitialized()) {
    return base::InvalidArgumentError("invalid deadline");
  }
  auto* scheduler = task_->lifetime->scheduler.load(std::memory_order_acquire);
  if (!scheduler) {
    return base::FailedPreconditionError("event loop destroyed");
  }
  // Existing timers can still be scheduled after StopAcceptingTasks to support
  // draining; only scheduler destruction makes this handle unusable.
  scheduler->SetDeadline(task_, deadline);
#if BASE_ENABLE_COROUTINES
  if (wait_context_) {
    wait_context_->OnSet();
  }
#endif
  return base::OkStatus();
}
void Timer::Cancel() {
#if BASE_ENABLE_COROUTINES
  if (wait_context_) {
    wait_context_->Cancel();
    return;
  }
#endif
  if (auto* scheduler =
          task_->lifetime->scheduler.load(std::memory_order_acquire)) {
    scheduler->Cancel(*task_);
  }
}
bool Timer::IsSet() const {
  auto* scheduler = task_->lifetime->scheduler.load(std::memory_order_acquire);
  if (!scheduler) {
    return false;
  }
  scheduler->CheckOwner();
  return task_->pending.load();
}
Timestamp Timer::deadline() const {
  // IsSet enforces owner access before reading non-atomic deadline metadata.
  return IsSet() ? task_->deadline : Timestamp::Zero();
}

Timer::Timer(std::shared_ptr<internal::ScheduledTask> task)
    : task_(std::move(task)) {}

#if BASE_ENABLE_COROUTINES
Timer::Timer(std::shared_ptr<coro::detail::TimerContext> context)
    : task_(context->task()), wait_context_(std::move(context)) {}

coro::TimerAwaiter Timer::async_wait() {
  return coro::TimerAwaiter(wait_context_);
}
#endif

}  // namespace base
