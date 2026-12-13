#include "base/delayed_task.h"

#include <utility>

#include "base/task_scheduler.h"

namespace base {

ScopedDelayedTask::~ScopedDelayedTask() {
  Cancel();
}

ScopedDelayedTask::ScopedDelayedTask(ScopedDelayedTask&& other) noexcept =
    default;

ScopedDelayedTask& ScopedDelayedTask::operator=(
    ScopedDelayedTask&& other) noexcept {
  if (this != &other) {
    // Install the new handle before releasing captures that may destroy this.
    // The return expression is evaluated before previous is destroyed, so no
    // member access follows cancellation of the displaced task.
    ScopedDelayedTask previous(std::move(task_));
    task_ = std::move(other.task_);
    return *this;
  }
  return *this;
}

void ScopedDelayedTask::Cancel() {
  if (!task_) {
    return;
  }
  // Completion clears pending before invocation. Cancelling that node cannot
  // release its capture, so avoid acquiring another shared reference.
  if (!task_->pending.load(std::memory_order_acquire)) {
#ifndef NDEBUG
    if (auto* scheduler =
            task_->lifetime->scheduler.load(std::memory_order_acquire)) {
      scheduler->CheckOwner();
    }
#endif
    return;
  }
  // Cancel may destroy the object containing this handle through its captures.
  // Retain the node until cancellation finishes, including destruction of an
  // inline capture stored in that same node. Do not access this afterwards.
  const auto task = task_;
  if (auto* scheduler =
          task->lifetime->scheduler.load(std::memory_order_acquire)) {
    scheduler->Cancel(*task);
  }
}

void ScopedDelayedTask::Detach() {
  // Dropping handle ownership alone does not change the task's pending flag.
  task_.reset();
}

bool ScopedDelayedTask::IsPending() const {
  return task_ && task_->pending.load(std::memory_order_acquire);
}

ScopedDelayedTask::ScopedDelayedTask(std::shared_ptr<ScheduledTask> task)
    : task_(std::move(task)) {}

}  // namespace base
