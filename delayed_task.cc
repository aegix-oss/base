#include "base/delayed_task.h"

#include <utility>

#include "base/task_processor.h"

namespace base {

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

void ScopedDelayedTask::CancelPendingTask() {
  // Cancel may destroy the object containing this handle through its captures.
  // Retain the node until cancellation finishes, including destruction of an
  // inline capture stored in that same node. Do not access this afterwards.
  const auto task = task_;
  if (auto* processor =
          task->lifetime->processor.load(std::memory_order_acquire)) {
    processor->Cancel(*task);
  }
}

}  // namespace base
