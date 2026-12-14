#ifndef BASE_DELAYED_TASK_SCHEDULER_H_
#define BASE_DELAYED_TASK_SCHEDULER_H_

#include "base/compiler.h"
#include "base/delayed_task.h"
#include "base/scheduled_task.h"
#include "base/timer_scheduler.h"

namespace base {

// Positive-delay publication and one-shot capture execution. No ordinary
// task enters these ingress vectors or the deadline heap.
class DelayedTaskScheduler {
 public:
  void CollectSubmitted() { incoming_.swap(submitted_); }

  void InsertSubmitted(TimerScheduler& timers);

  void TakeSubmitted(std::vector<std::shared_ptr<ScheduledTask>>& tasks);
  void Close();

  template <class Callback>
  std::shared_ptr<ScheduledTask> MakeTask(const SchedulerBinding& binding,
                                          Callback&& callback,
                                          const bool* run_allowed) {
    if (IsEmptyCallback(callback)) {
      return nullptr;
    }
    if (!binding.accepting.load(std::memory_order_acquire)) {
      DiscardCallback(std::forward<Callback>(callback));
      return nullptr;
    }
    using Node = DelayedTask<std::decay_t<Callback>>;
    auto task = std::allocate_shared<Node>(
        DelayedTaskAllocator<Node>(binding.lifetime->delayed_allocations),
        std::forward<Callback>(callback));
    task->run_allowed = run_allowed;
    return task;
  }

  BASE_INLINE bool Submit(std::shared_ptr<ScheduledTask>& task,
                          base::TimeDelta delay,
                          bool owner,
                          const SchedulerBinding& binding,
                          SchedulerIngress& ingress,
                          TimerScheduler& timers) {
    BASE_DCHECK(delay > TimeDelta::Zero());
    if (!binding.accepting.load(std::memory_order_acquire)) {
      return false;
    }
    // Take the deadline before publication/lock waiting. PostDelayedTask has
    // already normalized nonpositive delays to 500 microseconds.
    task->deadline = binding.clock.Now().SaturatingAdd(delay);
    // Cancellable handles can outlive the scheduler and need its lifetime link.
    task->lifetime = binding.lifetime;
    if (owner) {
      task->sequence = ingress.NextSequence();
      task->pending.store(true, std::memory_order_release);
      timers.Insert(task);
    } else {
      std::lock_guard<std::mutex> lock(ingress.mutex);
      // Stop can race with allocation. Recheck acceptance at the publication
      // boundary so a producer cannot enqueue behind Stop's cancellation sweep.
      if (!binding.accepting.load(std::memory_order_acquire)) {
        return false;
      }
      // Publish the ingress hint before the ordering key, not after the vector
      // push. BeginTurn can then avoid the mutex when its cutoff includes no
      // outstanding producer. The mutex still publishes all task/vector fields;
      // seeing this hint alone is never permission to read either ingress
      // queue.
      ingress.pending.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      task->sequence = ingress.NextSequence();
      task->pending.store(true, std::memory_order_release);
      submitted_.push_back(task);
    }
    return true;
  }

  static void RunTask(ScheduledTask& task,
                      const SchedulerBinding& binding,
                      TimerScheduler& timers);

 private:
  std::vector<std::shared_ptr<ScheduledTask>> submitted_;
  std::vector<std::shared_ptr<ScheduledTask>> incoming_;
};

}  // namespace base

#endif  // BASE_DELAYED_TASK_SCHEDULER_H_
