#ifndef BASE_SCHEDULED_TASK_H_
#define BASE_SCHEDULED_TASK_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#include "base/check.h"
#include "base/clock.h"
#include "base/compiler.h"
#include "base/timestamp.h"

namespace base {

// Shared task infrastructure: processor lifetime, publication ordering,
// allocation caching, and deadline nodes. Immediate tasks share the lifetime
// and publication definitions but keep their own queue storage.

class TaskProcessor;

// Shared lifetime and allocation state used by task handles and the processor.
// Retaining this metadata does not retain the EventLoop or its queue storage.
// The owner reuses bounded size classes for delayed-task nodes. Other
// threads allocate and free directly, without touching the owner's free lists.
// Outstanding control blocks keep this cache alive after processor destruction.
class TaskAllocationCache {
 private:
  ~TaskAllocationCache();

 public:
  TaskAllocationCache() = default;

  void* Allocate(size_t size, size_t alignment) {
    const int index = TaskSizeClass(size, alignment);
    const size_t allocation_size = index < 0 ? size : size_t{64} << index;
    if (index >= 0 && std::this_thread::get_id() == owner_ && caching_) {
      if (auto* block = free_[index]) {
        free_[index] = block->next;
        cached_bytes_ -= allocation_size;
        return block;
      }
    }
    return AllocateUncached(allocation_size, alignment);
  }

  void Deallocate(void* block, size_t size, size_t alignment) {
    const int index = TaskSizeClass(size, alignment);
    if (index >= 0 && std::this_thread::get_id() == owner_ && caching_) {
      constexpr size_t kMaxCachedBytes = 1024 * 1024;
      const size_t allocation_size = size_t{64} << index;
      if (cached_bytes_ + allocation_size <= kMaxCachedBytes) {
        free_[index] = new (block) FreeBlock{free_[index]};
        cached_bytes_ += allocation_size;
        return;
      }
    }
    DeallocateUncached(block, alignment);
  }
  // Owner only, while the processor's reference is still held. Release cached
  // blocks and make late control-block returns free directly.
  void StopCaching();
  // One reference belongs to SchedulerLifetime, one to each allocated control
  // block, including cached blocks. Reusing a block retains that reference.
  // Allocator copies borrow it instead of touching shared_ptr.
  void Release();

 private:
  // Independent of the calling thread: producers may return blocks on the
  // owner, or after the owner has gone away.
  static constexpr int TaskSizeClass(size_t size, size_t alignment) {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__ || size > 1024) {
      return -1;
    }
    return size <= 64    ? 0
           : size <= 128 ? 1
           : size <= 256 ? 2
           : size <= 512 ? 3
                         : 4;
  }

  void* AllocateUncached(size_t size, size_t alignment);
  void DeallocateUncached(void* block, size_t alignment);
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

// Shared by the processor and handles that may outlive it. Clearing processor
// makes later handle cleanup a no-op; it does not synchronize concurrent loop
// destruction with producers. The owner identity is immutable after creation.
// Separate read-mostly owner metadata from the shared ownership counters.
struct alignas(64) SchedulerLifetime {
  ~SchedulerLifetime();
  std::atomic<TaskProcessor*> processor{nullptr};
  // Allows ScopedTask to inspect its borrowed queue slot.
  // Stop/Close permanently revoke access before clearing callbacks or releasing
  // slots. This does not report whether any coroutine or queued callback is
  // alive.
  std::atomic<bool> cancellation_slots_valid{true};
  std::thread::id owner;
  TaskAllocationCache* const delayed_allocations = new TaskAllocationCache;
};

// Shared admission/lifetime metadata. Bind publishes these once; Close only
// revokes admission and the processor link, preserving surviving handles.
struct SchedulerBinding {
  explicit SchedulerBinding(const Clock& source) : clock(source) {}
  const Clock& clock;
  std::shared_ptr<SchedulerLifetime> lifetime;
  std::atomic<bool> bound{false};
  std::atomic<bool> accepting{false};
  bool closed = false;
};

// One sequence and one producer lock preserve ordering across all task kinds.
// Align the owning member, not this type: tail padding must not enlarge every
// following module or insert an unnecessary cache line.
struct SchedulerIngress {
  BASE_INLINE uint64_t NextSequence() {
    const uint64_t value =
        next_sequence.fetch_add(1, std::memory_order_relaxed);
#if defined(_MSC_VER)
    // Keep diagnostic object cleanup off MSVC's successful inlined path.
    // The sequence must still fail closed on overflow in Release builds.
    if (value == UINT64_MAX) [[unlikely]] {
      BASE_DCHECK(value != UINT64_MAX);
    }
#else
    BASE_DCHECK(value != UINT64_MAX);
#endif
    return value;
  }

  uint64_t sequence() const {
    return next_sequence.load(std::memory_order_acquire) - 1;
  }

  std::atomic<uint64_t> next_sequence{1};
  mutable std::mutex mutex;
  // Producers announce before the release fence and sequence allocation.
  // Only the owner clears this under mutex after collecting both ingress
  // queues.
  std::atomic<bool> pending{false};
};

// Common deadline-scheduling nodes for delayed tasks and reusable timers.
// Immediate tasks use separate queue slots in task.h.
// Type-erased callback entry points; destruction also releases cancelled
// captures.
enum class TaskAction { kRun, kDestroy };

// Shared scheduling metadata for delayed tasks and reusable timers. Container
// membership and non-atomic fields are managed by the owner after publication.
// pending is atomic for handle queries; it does not make Cancel thread-safe.
struct ScheduledTask {
  // Optional owner-thread admission gate for scheduled callbacks.
  // The gate's owner must outlive the processor. Null means unrestricted.
  const bool* run_allowed = nullptr;
  // Shared metadata for cancellation and handles that outlive the processor.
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
  // Zero for nonpositive-delay tasks/unset timers; otherwise the deadline.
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

// Keep the extracted node alive and remember the schedule being delivered.
// A later Cancel/SetDeadline can invalidate it without editing the ready batch.
struct ReadyScheduledTask {
  std::shared_ptr<ScheduledTask> task;
  uint64_t generation;
};

}  // namespace base

#endif  // BASE_SCHEDULED_TASK_H_
