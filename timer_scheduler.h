#ifndef BASE_TIMER_SCHEDULER_H_
#define BASE_TIMER_SCHEDULER_H_

#include <algorithm>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/compiler.h"
#include "base/scheduled_task.h"

namespace base {

// Owner-only indexed deadline heap shared by delayed work and Timer nodes.
// Inline policies preserve the existing non-LTO scheduling call boundaries.
class TimerScheduler {
 public:
  template <class Callback>
  std::shared_ptr<ScheduledTask> MakeTimer(
      Callback&& callback,
      const std::shared_ptr<SchedulerLifetime>& lifetime) {
    auto task = std::make_shared<ReusableTimerTask<std::decay_t<Callback>>>(
        std::forward<Callback>(callback));
    task->lifetime = lifetime;
    return task;
  }

  bool empty() const { return heap_.empty(); }

  Timestamp NextDeadline() const {
    return heap_.empty() ? Timestamp::Infinite() : heap_[0]->deadline;
  }

  void AppendOneShotTasks(std::vector<std::shared_ptr<ScheduledTask>>& tasks);

  void Close();

  void SetDeadline(const std::shared_ptr<ScheduledTask>& task,
                   Timestamp time,
                   SchedulerIngress& ingress);

  BASE_INLINE void Cancel(ScheduledTask& task) {
    if (!task.pending.load(std::memory_order_acquire)) {
      return;
    }
    // After publication, only the owner changes pending. Queries on other
    // threads need atomic visibility, but cancellation needs no
    // read-modify-write.
    task.pending.store(false, std::memory_order_release);
    ++task.generation;
    if (task.heap_index != SIZE_MAX) {
      Remove(task.heap_index);
    }
    task.deadline = Timestamp::Zero();
    // Only one-shot captures are released here. Reusable Timer callbacks stay
    // available until the Timer/node is destroyed, even after cancellation.
    if (!task.reusable) {
      task.ClearCallback();
    }
  }

  void TakeReady(Timestamp now,
                 uint64_t cutoff,
                 std::vector<ReadyScheduledTask>& ready);

  template <class RunOneShot>
  void RunReady(std::vector<ReadyScheduledTask>& ready, RunOneShot&& run_task) {
    for (auto& entry : ready) {
      auto& task = entry.task;
      if (!task->pending.load() || task->generation != entry.generation) {
        // An earlier callback may have cancelled or rearmed this ready node.
        continue;
      }
      if (task->reusable) {
        // Clear before calling so self-rearm creates a new pending schedule.
        // The ready entry keeps the callback alive even if it destroys its
        // Timer.
        task->pending.store(false, std::memory_order_release);
        task->deadline = Timestamp::Zero();
        task->dispatch(task.get(), TaskAction::kRun);
      } else {
        run_task(*task);
      }
    }
    ready.clear();
  }

  void Insert(std::shared_ptr<ScheduledTask> task);

 private:
  void Swap(size_t a, size_t b);

  void Up(size_t index);

  void Down(size_t index);

  void AdjustHeap(size_t index);

  std::shared_ptr<ScheduledTask> Remove(size_t index);

  std::vector<std::shared_ptr<ScheduledTask>> heap_;
  Timestamp latest_deadline_ = Timestamp::Zero();
  std::vector<std::shared_ptr<ScheduledTask>> deferred_;
};

}  // namespace base

#endif  // BASE_TIMER_SCHEDULER_H_
