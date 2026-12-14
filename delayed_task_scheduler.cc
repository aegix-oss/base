#include "base/delayed_task_scheduler.h"

namespace base {

void DelayedTaskScheduler::TakeSubmitted(
    std::vector<std::shared_ptr<ScheduledTask>>& tasks) {
  tasks.swap(submitted_);
}

void DelayedTaskScheduler::Close() {
  for (auto* queue : {&submitted_, &incoming_}) {
    for (auto& task : *queue) {
      if (task) {
        task->pending.store(false, std::memory_order_release);
        task->ClearCallback();
      }
    }
    queue->clear();
  }
}

void DelayedTaskScheduler::InsertSubmitted(TimerScheduler& timers) {
  for (auto& task : incoming_) {
    if (task->pending.load()) {
      timers.Insert(std::move(task));
    }
  }
  incoming_.clear();
}

void DelayedTaskScheduler::RunTask(ScheduledTask& task,
                                   const SchedulerBinding& binding,
                                   TimerScheduler& timers) {
  if (!task.pending.load()) {
    return;
  }
  if (!binding.accepting.load(std::memory_order_acquire) ||
      (task.run_allowed && !*task.run_allowed)) {
    timers.Cancel(task);
    return;
  }
  // Only the owner clears pending; publish the transition to handle queries.
  task.pending.store(false, std::memory_order_release);
  task.deadline = Timestamp::Zero();
  const auto dispatch = std::exchange(task.dispatch, nullptr);
  struct ReleaseCapture {
    ScheduledTask* task;
    void (*dispatch)(ScheduledTask*, TaskAction);
    ~ReleaseCapture() { dispatch(task, TaskAction::kDestroy); }
  } release{&task, dispatch};
  dispatch(&task, TaskAction::kRun);
}

}  // namespace base
