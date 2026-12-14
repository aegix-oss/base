#ifndef BASE_DELAYED_TASK_H_
#define BASE_DELAYED_TASK_H_

#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

#include "base/check.h"
#include "base/scheduled_task.h"

namespace base {

// Each allocation retains the cache through reuse, including while only weak
// references remain. Allocator copies borrow that reference. Cached raw blocks
// contain no live task or capture; StopCaching releases them before the
// processor's lifetime reference can disappear.
template <typename T>
class DelayedTaskAllocator {
 public:
  using value_type = T;
  explicit DelayedTaskAllocator(TaskAllocationCache* cache) : cache_(cache) {}

  template <typename U>
  DelayedTaskAllocator(const DelayedTaskAllocator<U>& other)
      : cache_(other.cache_) {}

  T* allocate(size_t count) {
    if (count > std::numeric_limits<size_t>::max() / sizeof(T)) {
      throw std::bad_array_new_length();
    }
    return static_cast<T*>(cache_->Allocate(sizeof(T) * count, alignof(T)));
  }

  void deallocate(T* block, size_t count) {
    cache_->Deallocate(block, sizeof(T) * count, alignof(T));
  }

  template <typename U>
  bool operator==(const DelayedTaskAllocator<U>& other) const {
    return cache_ == other.cache_;
  }

 private:
  template <typename>
  friend class DelayedTaskAllocator;
  TaskAllocationCache* cache_;
};

// Store the concrete capture with its node. Dispatch owns capture cleanup
// during execution, so self-cancellation cannot release a running capture.
// Used by PostDelayedTask, including nonpositive delays normalized to 500us.
// PostTask uses Task queue storage instead of this shared node.
template <typename Callback>
struct DelayedTask : ScheduledTask {
  template <typename F>
  explicit DelayedTask(F&& callback)
      : stored_callback(std::in_place, std::forward<F>(callback)) {
    dispatch = [](ScheduledTask* task, TaskAction action) {
      auto& callback = static_cast<DelayedTask*>(task)->stored_callback;
      if (action == TaskAction::kRun) {
        std::invoke(std::move(*callback));
      } else {
        callback.reset();
      }
    };
  }

  ~DelayedTask() { ClearCallback(); }

  std::optional<Callback> stored_callback;
};

class EventLoop;

// Move-only cancellation handle for a one-shot EventLoop task. Keeping the
// handle does not keep the loop alive. Destruction cancels unless detached;
// moving transfers that responsibility, and move assignment cancels old work.
// Returned directly by EventLoop::PostDelayedTask.
class ScopedDelayedTask {
 public:
  ScopedDelayedTask() = default;

  ~ScopedDelayedTask() { Cancel(); }

  ScopedDelayedTask(ScopedDelayedTask&&) noexcept = default;

  ScopedDelayedTask& operator=(ScopedDelayedTask&&) noexcept;

  ScopedDelayedTask(const ScopedDelayedTask&) = delete;

  ScopedDelayedTask& operator=(const ScopedDelayedTask&) = delete;

  // Cancel/destruction before the processor is closed require the owner thread,
  // even if the callback has already finished. Idempotent, not preemptive: a
  // running callback completes normally. Cancellation preserves handle
  // validity.
  void Cancel() {
    if (!task_) {
      return;
    }
    if (!task_->pending.load(std::memory_order_acquire)) {
#ifndef NDEBUG
      if (task_->lifetime->processor.load(std::memory_order_acquire)) {
        BASE_DCHECK(task_->lifetime->owner == std::this_thread::get_id());
      }
#endif
      return;
    }
    CancelPendingTask();
  }

  // Relinquish cancellation without cancelling the task; safe on a producer
  // thread. The processor retains pending work. This handle becomes invalid.
  void Detach() { task_.reset(); }

  // Snapshot of pending state, not proof that a callback has finished. It is
  // cleared before invocation. May be queried cross-thread provided nobody is
  // concurrently moving, detaching or destroying this same handle object.
  bool IsPending() const {
    return task_ && task_->pending.load(std::memory_order_acquire);
  }

  // True after successful submission until moved-from/detached, even when the
  // task has completed, was cancelled, or its EventLoop was closed/destroyed.
  bool IsValid() const { return task_ != nullptr; }

 private:
  friend class EventLoop;
  void CancelPendingTask();
  explicit ScopedDelayedTask(std::shared_ptr<ScheduledTask> task)
      : task_(std::move(task)) {}
  std::shared_ptr<ScheduledTask> task_;
};

}  // namespace base

#endif  // BASE_DELAYED_TASK_H_
