#include "base/timer.h"

#include <utility>

#include "base/task_scheduler.h"

namespace base {
Timer::~Timer() {
  Cancel();
}

absl::Status Timer::SetDeadline(Timestamp deadline) {
  if (!deadline.IsInitialized()) {
    return absl::InvalidArgumentError("invalid deadline");
  }
  auto* scheduler = task_->lifetime->scheduler.load(std::memory_order_acquire);
  if (!scheduler) {
    return absl::FailedPreconditionError("event loop destroyed");
  }
  // Existing timers can still be scheduled after StopAcceptingTasks to support
  // draining; only scheduler destruction makes this handle unusable.
  scheduler->SetDeadline(task_, deadline);
  return absl::OkStatus();
}
void Timer::Cancel() {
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

}  // namespace base
