#ifndef BASE_TASK_SCHEDULER_H_
#define BASE_TASK_SCHEDULER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/clock.h"
#include "base/logging.h"

namespace base {
namespace internal {
class TaskScheduler;

// The owner reuses one bounded allocation shape. Other threads allocate and
// free directly, without touching the owner's free list. Outstanding control
// blocks keep this cache alive after the scheduler has been destroyed.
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
  FreeBlock* free_ = nullptr;
  size_t block_size_ = 0;
  size_t block_alignment_ = 0;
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

enum class TaskAction { kRun, kDestroy };

// Shared scheduling metadata for one-shot tasks and reusable timers. Container
// membership and non-atomic fields are managed by the owner after publication.
// pending is atomic for handle queries; it does not make Cancel thread-safe.
struct ScheduledTask {
  // Optional owner-thread admission gate used by Executor during shutdown.
  // The gate's owner must outlive the scheduler. Null means unrestricted.
  const bool* run_allowed = nullptr;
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
template <typename Callback>
struct CallableTask : ScheduledTask {
  template <typename F>
  explicit CallableTask(F&& callback)
      : stored_callback(std::in_place, std::forward<F>(callback)) {
    dispatch = [](ScheduledTask* task, TaskAction action) {
      auto& callback = static_cast<CallableTask*>(task)->stored_callback;
      if (action == TaskAction::kRun) {
        std::invoke(std::move(*callback));
      } else {
        callback.reset();
      }
    };
  }
  ~CallableTask() { ClearCallback(); }
  std::optional<Callback> stored_callback;
};

// Keep the extracted node alive and remember the schedule being delivered.
// A later Cancel/SetDeadline can invalidate it without editing the ready batch.
struct ReadyTask {
  std::shared_ptr<ScheduledTask> task;
  uint64_t generation;
};

// Scheduling policy independent of epoll/IOCP/kqueue and protocol kernels.
// Post may be called by producers; all container draining, heap operations and
// callback execution belong to the owner. Callers must serialize teardown with
// producers and prevent nested execution. This class does not wake the OS loop;
// EventLoop handles wakeups after successful cross-thread publication.
//
// Ordinary work: owner/producer queues -> BeginTurn snapshots -> RunTasks
// merge. Timed work: owner inserts directly, producer hands off at BeginTurn ->
// indexed heap -> TakeReady snapshot -> RunReady generation check. Both timed
// task kinds share deadline ordering, but no global FIFO is promised between
// ordinary and timed phases. A sequence cutoff bounds the turn's eligible work
// rather than imposing a fixed task count or a time budget on user callbacks.
// After a previously idle wait, EventLoop may request the first ordinary
// snapshot via RunTasksAfterWait while retaining the original timer cutoff.
class TaskScheduler {
 public:
  // Bind ownership to the constructing thread; clock must outlive this object.
  explicit TaskScheduler(const Clock& clock);
  // Owner only, with producers already stopped. Invalidate the lifetime link
  // before releasing pending work so surviving handles cannot reenter teardown.
  ~TaskScheduler();
  // Publish a one-shot task or return null if empty/stopped. Nonpositive delays
  // enter ordinary queues; positive delays share the reusable-timer heap.
  // Store a decayed concrete callable together with its node. The shared_ptr
  // retains the concrete deleter when converted to ScheduledTask ownership;
  // ScheduledTask therefore needs no virtual destructor for this path.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  std::shared_ptr<ScheduledTask> Post(Callback&& callback,
                                      base::TimeDelta delay,
                                      const bool* run_allowed = nullptr) {
    const bool owner = IsOwner();
    auto task =
        MakeTask(std::forward<Callback>(callback), delay, owner, run_allowed);
    if (!task || !Submit(task, delay, owner, false)) {
      return nullptr;
    }
    return task;
  }
  // Executor does not expose a cancellation handle. Transfer the sole node
  // reference into its queue instead of creating and discarding a second one.
  template <class Callback>
  bool PostDetached(Callback&& callback, const bool* run_allowed) {
    const bool owner = IsOwner();
    auto task = MakeTask(std::forward<Callback>(callback), TimeDelta::Zero(),
                         owner, run_allowed);
    return task && Submit(task, TimeDelta::Zero(), owner, true);
  }
  // Owner-only reusable node creation; initially absent from the deadline heap.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&>)
  std::shared_ptr<ScheduledTask> MakeTimer(Callback&& callback) {
    CheckOwner();
    auto task = std::make_shared<ReusableTimerTask<std::decay_t<Callback>>>(
        std::forward<Callback>(callback));
    task->lifetime = lifetime_;
    return task;
  }
  // Preserve sequence/generation for an unchanged pending deadline. Otherwise
  // assign a new sequence and invalidate any previously extracted ready entry.
  void SetDeadline(const std::shared_ptr<ScheduledTask>& task, Timestamp time);
  // Owner only and idempotent. Remove heap entries immediately; ordinary queue
  // slots stay until the snapshot is drained. Does not interrupt running code.
  void Cancel(ScheduledTask& task);
  // Swap submitted work into reusable snapshots and return the common sequence
  // cutoff. Work published after the snapshot belongs to a subsequent turn.
  // A completely empty owner may skip the lock when no publication is visible.
  uint64_t BeginTurn();
  // Merge the two ordered ordinary snapshots in place and execute all entries
  // that are still pending. Returns whether the snapshots contained any
  // entries.
  bool RunTasks();
  // Consume one producer snapshot after an idle native wait. Owner posts made
  // by native callbacks remain next-turn work and prevent this handoff from
  // overtaking them. Call only if no ordinary/timer batch ran before waiting;
  // retain the original timer cutoff when subsequently extracting due timers.
  void RunTasksAfterWait();
  // Extract finite deadlines <= now with sequence <= cutoff in heap order.
  // Scheduling order, not task type, breaks ties between equal deadlines.
  void TakeReady(Timestamp now, uint64_t cutoff, std::vector<ReadyTask>& ready);
  // Execute only entries whose pending flag and captured generation still
  // match. Clearing ready afterwards releases its temporary ownership.
  void RunReady(std::vector<ReadyTask>& ready);
  bool HasTimers() const { return !heap_.empty(); }
  // Zero if new submissions need a turn, infinity if no finite wake is needed,
  // otherwise the earliest heap deadline. This does not consume submissions.
  Timestamp NextDeadline() const;
  // Highest allocated sequence, not a completion counter. Acquire observes
  // ingress hints fenced before producer IDs; the mutex is still required to
  // read producer queues whenever an outstanding hint is visible.
  uint64_t sequence() const {
    return next_sequence_.load(std::memory_order_acquire) - 1;
  }
  // Reject new posts and cancel one-shot tasks, including ordinary snapshots.
  // Existing reusable timers remain available for shutdown/drain logic.
  void Stop();
  // An observation only: Submit checks again at the publication boundary to
  // handle a producer racing with Stop. Acceptance never transitions back to
  // true.
  bool accepting() const { return accepting_.load(std::memory_order_acquire); }
  bool IsOwner() const {
    return std::this_thread::get_id() == lifetime_->owner;
  }
  void CheckOwner() const;

 private:
  template <class Callback>
  std::shared_ptr<ScheduledTask> MakeTask(Callback&& callback,
                                          TimeDelta delay,
                                          bool owner,
                                          const bool* run_allowed) {
    if (IsEmptyCallback(callback)) {
      return nullptr;
    }
    if (!accepting()) {
      DiscardCallback(std::forward<Callback>(callback));
      return nullptr;
    }
    using Node = CallableTask<std::decay_t<Callback>>;
    auto task =
        (delay > TimeDelta::Zero() || owner)
            ? std::allocate_shared<Node>(
                  DelayedTaskAllocator<Node>(lifetime_->delayed_allocations),
                  std::forward<Callback>(callback))
            : std::make_shared<Node>(std::forward<Callback>(callback));
    task->run_allowed = run_allowed;
    return task;
  }
  // Publish a fully constructed callback node. Assign lifetime, deadline and
  // sequence here so every concrete callback type shares the same policy.
  bool Submit(std::shared_ptr<ScheduledTask>& task,
              base::TimeDelta delay,
              bool owner,
              bool detached);
  // A common ordering source for owner posts, producer posts and timer rearms.
  // The counter gives unique order; queue locks provide producer publication.
  uint64_t NextSequence();
  // Execute one pending one-shot task, or cancel it if Stop has been requested.
  // Its caller must retain ownership throughout capture invocation/destruction.
  void RunTask(ScheduledTask& task);
  // Heap order: deadline first, then submission/rearm sequence for equal times.
  static bool Before(const std::shared_ptr<ScheduledTask>& a,
                     const std::shared_ptr<ScheduledTask>& b);
  // Swap heap slots and repair both reverse indices as one owner-only
  // operation.
  void Swap(size_t a, size_t b);
  // Restore order toward the root after insertion or a key decrease.
  void Up(size_t index);
  // Restore order toward the leaves, selecting the earlier child at each step.
  void Down(size_t index);
  // Choose one repair direction after a key change or replacement on removal.
  void AdjustHeap(size_t index);
  // Requires heap_index == SIZE_MAX. An ingress/deferred queue can transfer its
  // reference; callers retaining a handle pass a copy instead.
  void Insert(std::shared_ptr<ScheduledTask> task);
  // Requires a valid heap index. Clears membership and repairs the replacement
  // slot in O(log N), transferring the heap's reference to the caller. Does not
  // cancel the task or change its generation.
  std::shared_ptr<ScheduledTask> Remove(size_t index);

  const Clock& clock_;
  std::shared_ptr<SchedulerLifetime> lifetime_;
  std::atomic<bool> accepting_{true};
  // Keep sequence writes off the acceptance/owner metadata cache line.
  alignas(64) std::atomic<uint64_t> next_sequence_{1};
  // The lock protects cross-thread publication and BeginTurn/Stop handoff.
  // Owner-only queues and the heap require no per-operation submission lock.
  mutable std::mutex submissions_mutex_;
  // Producers set this under the lock before a release fence and their sequence
  // allocation. It covers both in-flight and queued ingress; only the owner
  // clears it, under the same lock, when collecting/clearing both queues.
  // BeginTurn first acquires its sequence cutoff, then checks this hint, so it
  // can skip the lock without overtaking an included producer. NextDeadline
  // uses it only as a wait hint; publication still requests a native wake.
  std::atomic<bool> submissions_pending_{false};
  std::vector<std::shared_ptr<ScheduledTask>>
      owner_tasks_;  // Owner-only ingress.
  // Producer ingress; all access is protected by submissions_mutex_.
  std::vector<std::shared_ptr<ScheduledTask>> submitted_tasks_;
  // Swapping retains vector capacity for subsequent turns. Callbacks append to
  // the live queues above, never the snapshots being iterated below.
  std::vector<std::shared_ptr<ScheduledTask>> owner_task_batch_;
  std::vector<std::shared_ptr<ScheduledTask>> submitted_task_batch_;
  // Delayed producer ingress uses the same lock but stays separate from
  // ordinary tasks, which never need to pass through the deadline heap.
  std::vector<std::shared_ptr<ScheduledTask>> submitted_delayed_tasks_;
  // Temporary owner-side handoff keeps heap insertion outside the producer
  // lock.
  std::vector<std::shared_ptr<ScheduledTask>> incoming_delayed_tasks_;
  // Indexed min-heap ordered by (deadline, sequence); index updates accompany
  // every swap so cancel/rearm do not search linearly for a timer.
  std::vector<std::shared_ptr<ScheduledTask>> heap_;
  // Conservative upper bound; reset on empty, never used to delay work.
  Timestamp latest_deadline_ = Timestamp::Zero();
  // Due nodes newer than the turn cutoff are held aside during extraction so
  // they cannot hide older eligible nodes beneath them in the heap.
  std::vector<std::shared_ptr<ScheduledTask>> deferred_;
};
}  // namespace internal
}  // namespace base
#endif  // BASE_TASK_SCHEDULER_H_
