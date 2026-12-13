#ifndef BASE_DELAYED_TASK_H_
#define BASE_DELAYED_TASK_H_

#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include "base/scheduled_task.h"

namespace base {

// Each allocation retains the cache through reuse, including while only weak
// references remain. Allocator copies borrow that reference. Cached raw blocks
// contain no live task or capture; StopCaching releases them before the
// scheduler's lifetime reference can disappear.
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
// Used by PostDelayedTask, including nonpositive delays. PostTask uses separate
// ImmediateTask queue storage instead of this shared node.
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
// Returned by PostDelayedTask; PostTask returns ScopedImmediateTask instead.
class ScopedDelayedTask {
 public:
  ScopedDelayedTask() = default;

  ~ScopedDelayedTask();

  ScopedDelayedTask(ScopedDelayedTask&&) noexcept;

  ScopedDelayedTask& operator=(ScopedDelayedTask&&) noexcept;

  ScopedDelayedTask(const ScopedDelayedTask&) = delete;

  ScopedDelayedTask& operator=(const ScopedDelayedTask&) = delete;

  // Cancel/destruction before the scheduler is closed require the owner thread,
  // even if the callback has already finished. Idempotent, not preemptive: a
  // running callback completes normally. Cancellation preserves handle
  // validity.
  void Cancel();

  // Relinquish cancellation without cancelling the task; safe on a producer
  // thread. The scheduler retains pending work. This handle becomes invalid.
  void Detach();

  // Snapshot of pending state, not proof that a callback has finished. It is
  // cleared before invocation. May be queried cross-thread provided nobody is
  // concurrently moving, detaching or destroying this same handle object.
  bool IsPending() const;

  // True after successful submission until moved-from/detached, even when the
  // task has completed, was cancelled, or its EventLoop was closed/destroyed.
  bool IsValid() const { return task_ != nullptr; }

 private:
  friend class EventLoop;
  explicit ScopedDelayedTask(std::shared_ptr<ScheduledTask> task);
  std::shared_ptr<ScheduledTask> task_;
};

}  // namespace base

#endif  // BASE_DELAYED_TASK_H_
