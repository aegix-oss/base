#include "base/scoped_task.h"

#include <utility>

#include "base/task_scheduler.h"

namespace base {
ScopedTask::~ScopedTask() {
  Cancel();
}

ScopedTask::ScopedTask(ScopedTask&& other) noexcept = default;

ScopedTask& ScopedTask::operator=(ScopedTask&& other) noexcept {
  if (this != &other) {
    // Install the new handle before releasing captures that may destroy this.
    // The return expression is evaluated before previous is destroyed, so no
    // member access follows cancellation of the displaced task.
    ScopedTask previous(std::move(task_));
    task_ = std::move(other.task_);
    return *this;
  }
  return *this;
}

void ScopedTask::Cancel() {
  if (!task_) {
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

void ScopedTask::Detach() {
  // Dropping handle ownership alone does not change the task's pending flag.
  task_.reset();
}

bool ScopedTask::IsPending() const {
  return task_ && task_->pending.load(std::memory_order_acquire);
}

ScopedTask::ScopedTask(std::shared_ptr<internal::ScheduledTask> task)
    : task_(std::move(task)) {}

}  // namespace base
