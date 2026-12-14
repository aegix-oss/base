#include "base/timer.h"

#include <utility>

#include "base/task_processor.h"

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
  auto* processor = task_->lifetime->processor.load(std::memory_order_acquire);
  if (!processor) {
    return base::FailedPreconditionError("event loop closed");
  }
  // Existing timers can still be scheduled after StopAcceptingTasks to support
  // draining; terminal processor Close makes this handle unusable.
  processor->SetDeadline(task_, deadline);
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
  if (auto* processor =
          task_->lifetime->processor.load(std::memory_order_acquire)) {
    processor->Cancel(*task_);
  }
}
bool Timer::IsSet() const {
  auto* processor = task_->lifetime->processor.load(std::memory_order_acquire);
  if (!processor) {
    return false;
  }
  processor->CheckOwner();
  return task_->pending.load();
}
Timestamp Timer::deadline() const {
  // IsSet asserts owner access in debug before reading deadline metadata.
  return IsSet() ? task_->deadline : Timestamp::Zero();
}

Timer::Timer(std::shared_ptr<ScheduledTask> task) : task_(std::move(task)) {}

#if BASE_ENABLE_COROUTINES
Timer::Timer(std::shared_ptr<coro::detail::TimerContext> context)
    : task_(context->task()), wait_context_(std::move(context)) {}

coro::TimerAwaiter Timer::async_wait() {
  return coro::TimerAwaiter(wait_context_);
}
#endif

}  // namespace base
