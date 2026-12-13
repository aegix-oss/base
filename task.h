#ifndef BASE_TASK_H_
#define BASE_TASK_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

#include "base/timestamp.h"

namespace base {
namespace internal {
class TaskScheduler;

// The owner reuses bounded size classes for ordinary and delayed nodes. Other
// threads allocate and free directly, without touching the owner's free lists.
// Outstanding control blocks keep this cache alive after scheduler destruction.
class TaskAllocationCache {
 private:
  ~TaskAllocationCache();

 public:
  TaskAllocationCache() = default;
  void* Allocate(size_t size, size_t alignment);
  void Deallocate(void* block, size_t size, size_t alignment);
  // Owner only, while the scheduler's reference is still held. Release cached
  // blocks and make late control-block returns free directly.
  void StopCaching();
  // One reference belongs to SchedulerLifetime, one to each allocated control
  // block, including cached blocks. Reusing a block retains that reference.
  // Allocator copies borrow it instead of touching shared_ptr.
  void Release();

 private:
  struct FreeBlock {
    FreeBlock* next;
  };
  std::atomic<size_t> references_{1};
  const std::thread::id owner_ = std::this_thread::get_id();
  // 64, 128, 256, 512 and 1024 byte blocks, with ordinary new alignment. A
  // different startup capture must not prevent steady-state node reuse.
  FreeBlock* free_[5]{};
  size_t cached_bytes_ = 0;
  bool caching_ = true;
};

// Shared by the scheduler and handles that may outlive it. Clearing scheduler
// makes later handle cleanup a no-op; it does not synchronize concurrent loop
// destruction with producers. The owner identity is immutable after creation.
// Separate read-mostly owner metadata from the shared ownership counters.
struct alignas(64) SchedulerLifetime {
  ~SchedulerLifetime();
  std::atomic<TaskScheduler*> scheduler{nullptr};
  // Allows ScopedImmediateTask to inspect its borrowed queue slot.
  // Stop/Close permanently revoke access before clearing callbacks or releasing
  // slots. This does not report whether any coroutine or queued callback is
  // alive.
  std::atomic<bool> cancellation_slots_valid{true};
  std::thread::id owner;
  TaskAllocationCache* const delayed_allocations = new TaskAllocationCache;
};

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

// Type-erased callback entry points; destruction also releases cancelled
// captures.
enum class TaskAction { kRun, kDestroy };

// Shared scheduling metadata for one-shot tasks and reusable timers. Container
// membership and non-atomic fields are managed by the owner after publication.
// pending is atomic for handle queries; it does not make Cancel thread-safe.
struct ScheduledTask {
  // Optional owner-thread admission gate used by Executor during shutdown.
  // The gate's owner must outlive the scheduler. Null means unrestricted.
  const bool* run_allowed = nullptr;
  // Present for cancellable tasks; detached nodes rely on queue ownership.
  std::shared_ptr<SchedulerLifetime> lifetime;
  // One-shot captures are released on completion/cancellation. Reusable timers
  // keep their capture in ReusableTimerTask until the node is destroyed.
  void (*dispatch)(ScheduledTask*, TaskAction) = nullptr;
  void ClearCallback() {
    if (auto callback = std::exchange(dispatch, nullptr)) {
      callback(this, TaskAction::kDestroy);
    }
  }
  // Initially false and cleared before callback entry, not only after callback
  // return. A true value may describe a queued, heap-resident or ready task.
  std::atomic<bool> pending{false};
  bool reusable = false;
  // Zero for ordinary/unset work; a finite or infinite deadline for set timers.
  Timestamp deadline;
  uint64_t sequence = 0;    // Common ordering key across all submission paths.
  uint64_t generation = 0;  // Invalidates already-extracted ready entries.
  size_t heap_index = SIZE_MAX;  // SIZE_MAX means not currently in the heap.
};

// Reusable timers retain their callback independently of pending schedules.
template <class Callback>
struct ReusableTimerTask : ScheduledTask {
  template <class F>
  explicit ReusableTimerTask(F&& callback)
      : callback(std::forward<F>(callback)) {
    reusable = true;
    dispatch = [](ScheduledTask* task, TaskAction action) {
      if (action == TaskAction::kRun) {
        std::invoke(static_cast<ReusableTimerTask*>(task)->callback);
      }
    };
  }
  Callback callback;
};

// Recognize empty nullable callback wrappers without requiring every callable
// object to define operator bool. Ordinary lambdas/functors are considered
// valid.
template <typename Callback>
bool IsEmptyCallback(const Callback& callback) {
  if constexpr (std::is_pointer_v<Callback>) {
    return callback == nullptr;
  }
  return false;
}

template <typename Signature>
bool IsEmptyCallback(const std::function<Signature>& callback) {
  return !callback;
}

template <class Callback>
void DiscardCallback(Callback&& callback) {
  // Retain the former by-value API's capture consumption on rejection.
  std::decay_t<Callback> discarded(std::forward<Callback>(callback));
  (void)discarded;
}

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

// Keep the extracted node alive and remember the schedule being delivered.
// A later Cancel/SetDeadline can invalidate it without editing the ready batch.
struct ReadyScheduledTask {
  std::shared_ptr<ScheduledTask> task;
  uint64_t generation;
};

}  // namespace internal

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
  explicit ScopedDelayedTask(std::shared_ptr<internal::ScheduledTask> task);
  std::shared_ptr<internal::ScheduledTask> task_;
};
}  // namespace base
#endif  // BASE_TASK_H_
