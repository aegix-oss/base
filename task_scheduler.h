#ifndef BASE_TASK_SCHEDULER_H_
#define BASE_TASK_SCHEDULER_H_

#include "base/compiler.h"
#include "base/scheduled_task.h"
#include "base/task.h"

namespace base {

// Immediate callbacks own queue slots, independently of deadline nodes.
// The two owner roles swap pointers; producer handoff stays under
// ingress.mutex.
class TaskScheduler {
 public:
  void Bind();

  bool HasOwnerTasks() const { return owner_pending_; }

  void BeginTurn() {
    BASE_DCHECK(owner_batch_->empty() && queues_->submitted_batch.empty());
    batch_pending_ = owner_pending_;
    if (owner_pending_) {
      std::swap(owner_queue_, owner_batch_);
      owner_pending_ = false;
    }
  }

  void CollectSubmitted() {
    if (!queues_->submitted.empty()) {
      queues_->submitted_batch.swap(queues_->submitted);
      batch_pending_ = true;
    }
  }

  void Close();

  void Stop();

  BASE_INLINE bool RunTasks(const SchedulerBinding& binding) {
    return batch_pending_ && RunImmediateTasks(binding);
  }

  BASE_INLINE ScopedTask SubmitScopedTask(OnceCallback&& task,
                                          const bool* run_allowed,
                                          bool owner,
                                          const SchedulerBinding& binding,
                                          SchedulerIngress& ingress) {
    if (owner) {
      if (!binding.accepting.load(std::memory_order_acquire)) {
        return {};
      }
      owner_queue_->emplace_back(ingress.NextSequence(), run_allowed,
                                 std::move(task));
      owner_pending_ = true;
      return {&owner_queue_->back(), binding.lifetime};
    }
    std::lock_guard<std::mutex> lock(ingress.mutex);
    if (!binding.accepting.load(std::memory_order_acquire)) {
      return {};
    }
    ingress.pending.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    queues_->submitted.emplace_back(ingress.NextSequence(), run_allowed,
                                    std::move(task));
    // Capture the slot identity and query state before publishing this batch to
    // the owner, which may execute and reuse its storage as soon as we unlock.
    return {&queues_->submitted.back(), binding.lifetime};
  }

  template <bool Scoped, class Callback>
  // Clang otherwise retains a forwarding call with six shared-state arguments
  // for nontrivial callbacks, including coroutine submissions.
#if defined(__clang__)
  BASE_INLINE
#endif
      std::conditional_t<Scoped, ScopedTask, bool> SubmitTask(
          Callback&& callback,
          const bool* run_allowed,
          bool owner,
          bool* wake_required,
          const SchedulerBinding& binding,
          SchedulerIngress& ingress) {
    using Result = std::conditional_t<Scoped, ScopedTask, bool>;
    auto publish = [&](TaskQueue& queue)
#if defined(__linux__) || defined(__APPLE__)
                       __attribute__((always_inline))
#endif
    -> Result {
#if defined(__linux__) || defined(__APPLE__)
      if constexpr (OnceCallback::CanEmplaceTrivial<Callback>) {
        queue.emplace_trivial(ingress.NextSequence(), run_allowed,
                              std::forward<Callback>(callback), Scoped);
      } else
#endif
      {
        queue.emplace_back(ingress.NextSequence(), run_allowed,
                           std::forward<Callback>(callback), Scoped);
      }
      if constexpr (Scoped) {
        // Capture identity/query state while the producer lock is still held.
        return {&queue.back(), binding.lifetime};
      } else {
        return true;
      }
    };
    // The owner observes its own Stop writes, including reentrant construction;
    // producers serialize this final check with Stop using the queue mutex.
    if (owner) {
#if defined(__ANDROID__)
      // Admission was acquired by the facade. A trivial capture runs no user
      // construction before publication, and only the owner can call Stop.
      // Other platforms retain the recheck based on their measured tradeoffs.
      if constexpr (!OnceCallback::CanEmplaceTrivial<Callback>)
#endif
      {
        if (!binding.accepting.load(std::memory_order_relaxed)) {
          return {};
        }
      }
      auto result = publish(*owner_queue_);
      owner_pending_ = true;
      return result;
    }
    std::lock_guard<std::mutex> lock(ingress.mutex);
    if (!binding.accepting.load(std::memory_order_relaxed)) {
      return {};
    }
    // The first accepted entry guarantees a wake; later entries are covered by
    // that publication while this same mutex prevents the owner taking it.
    // Use actual queue size: a prior failed allocation can leave only an
    // ingress hint, with no accepted entry and therefore no promised wake.
    if (wake_required) {
      *wake_required = queues_->submitted.empty();
    }
    ingress.pending.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    return publish(queues_->submitted);
  }

 private:
  BASE_INLINE void RunImmediate(Task& entry, const SchedulerBinding& binding) {
    entry.MarkNotPending();
    if (entry.callback && binding.accepting.load(std::memory_order_relaxed) &&
        (!entry.run_allowed || *entry.run_allowed)) {
      // Run consumes the erased capture before invoking user code. Stop can
      // therefore clear this same slot without destroying the active callback.
      entry.callback.Run();
    } else {
      entry.callback.Reset();
    }
  }

  BASE_INLINE bool RunImmediateTasks(const SchedulerBinding& binding) {
    TaskQueue* batch = owner_batch_;
    if (!queues_->submitted_batch.empty()) {
      if (!owner_batch_->empty()) {
        return RunImmediateMerged(binding);
      }
      batch = &queues_->submitted_batch;
    }
    return RunImmediateBatch(*batch, binding);
  }

  BASE_INLINE bool RunImmediateBatch(TaskQueue& queue,
                                     const SchedulerBinding& binding) {
    for (size_t i = 0, size = queue.size(); i != size; ++i) {
      RunImmediate(queue[i], binding);
    }
    queue.clear_consumed();
    batch_pending_ = false;
    return true;
  }

  bool RunImmediateMerged(const SchedulerBinding& binding);

  bool owner_pending_ = false;
  bool batch_pending_ = false;
  struct TaskQueues {
    TaskQueue owner;
    TaskQueue submitted;
    TaskQueue owner_batch;
    TaskQueue submitted_batch;
  };
  std::unique_ptr<TaskQueues> queues_;
  TaskQueue* owner_queue_ = nullptr;
  TaskQueue* owner_batch_ = nullptr;
};

}  // namespace base

#endif  // BASE_TASK_SCHEDULER_H_
