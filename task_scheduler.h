#ifndef BASE_TASK_SCHEDULER_H_
#define BASE_TASK_SCHEDULER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/clock.h"
#include "base/immediate_task.h"
#include "base/task.h"

namespace base {
namespace internal {
// Scheduling policy independent of epoll/IOCP/kqueue and protocol kernels.
// PostImmediate and PostDelay may be called by producers; container draining,
// heap operations and callback execution belong to the owner. Callers must
// serialize teardown with producers and prevent nested execution.
// This class does not wake the OS loop;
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
  // Construct unbound and rejecting submissions; clock must outlive this
  // object.
  explicit TaskScheduler(const Clock& clock);
  // May run on any thread after Close, or if Bind was never called.
  ~TaskScheduler();

  // Called once on the owner before publication. Creates the lifetime/cache on
  // that thread, so constructing the containing EventLoop elsewhere is safe.
  void Bind();

  // Owner only, after producers and task dispatch have stopped. Invalidate the
  // lifetime link before destroying captures; surviving handles become inert.
  void Close();

  // Publish a delayed one-shot task or return null if empty/stopped. Always
  // creates a DelayedTask, never an ImmediateTask. Nonpositive delays enter
  // scheduled-node queues in the ordinary phase; positive delays share the
  // reusable-timer heap.
  // Store a decayed concrete callable together with its node. The shared_ptr
  // retains the concrete deleter when converted to ScheduledTask ownership;
  // ScheduledTask therefore needs no virtual destructor for this path.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  std::shared_ptr<ScheduledTask> PostDelay(Callback&& callback,
                                           base::TimeDelta delay,
                                           const bool* run_allowed = nullptr) {
    const bool owner = IsOwner();
    auto task = MakeDelayedTask(std::forward<Callback>(callback), delay, owner,
                                run_allowed);
    if (!task || !SubmitDelay(task, delay, owner)) {
      return nullptr;
    }
    return task;
  }

  // Shared publication path for public PostTask, Yield and Executor.
  // Scoped submissions retain cancellation and cross-thread pending queries.
  // Executor uses Scoped=false: it only needs admission, not a temporary
  // handle.
  template <bool Scoped = true, class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  [[nodiscard]] std::conditional_t<Scoped, ScopedImmediateTask, bool>
  PostImmediate(Callback&& callback,
                const bool* run_allowed = nullptr,
                bool* wake_required = nullptr) {
    if (IsEmptyCallback(callback)) {
      return {};
    }
    if (!accepting()) {
      DiscardCallback(std::forward<Callback>(callback));
      return {};
    }
    if constexpr (Scoped) {
      const bool owner = IsOwner();
      if (wake_required) {
        *wake_required = !owner;
      }
      OnceCallback task(std::forward<Callback>(callback));
      return SubmitScopedImmediate(std::move(task), run_allowed, owner);
    } else {
      // The accepting acquire publishes Bind's immutable lifetime/owner fields.
      // It also rejects pre-Bind calls, so no second bound acquire is needed.
      const bool owner = lifetime_->owner == std::this_thread::get_id();
      // EventLoop consumes this only after successful admission. Publication
      // still rechecks acceptance, including a constructor reentering Stop.
      if (wake_required) {
        *wake_required = !owner;
      }
#if defined(__linux__)
      if constexpr (OnceCallback::CanEmplaceTrivial<Callback>) {
        return SubmitImmediate<Scoped>(std::forward<Callback>(callback),
                                       run_allowed, owner, wake_required);
      }
#endif
      OnceCallback task(std::forward<Callback>(callback));
      return SubmitImmediate<Scoped>(std::move(task), run_allowed, owner,
                                     wake_required);
    }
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
  // Dispatch phases below rely on EventLoop::RunOnce's owner check; their
  // repeated owner assertions are debug-only.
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
  void TakeReady(Timestamp now,
                 uint64_t cutoff,
                 std::vector<ReadyScheduledTask>& ready);
  // Execute only entries whose pending flag and captured generation still
  // match. Clearing ready afterwards releases its temporary ownership.
  void RunReady(std::vector<ReadyScheduledTask>& ready);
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
  // An observation only: submission checks again at the publication boundary to
  // handle a producer racing with Stop. Acceptance never transitions back to
  // true.
  bool accepting() const { return accepting_.load(std::memory_order_acquire); }
  // Binding must already be published to this caller. Owner identity is
  // immutable until destruction; this avoids acquiring the same publication
  // twice when EventLoop::IsBound or Executor's admission contract did so.
  std::thread::id owner_thread() const {
    BASE_DCHECK(bound_.load(std::memory_order_relaxed));
    return lifetime_->owner;
  }
  bool IsOwner() const {
    return bound_.load(std::memory_order_acquire) &&
           std::this_thread::get_id() == lifetime_->owner;
  }
  // Owner-only operations rely on the caller's thread-affinity contract.
  // Inline so release builds do not retain an empty out-of-line call.
  void CheckOwner() const { BASE_DCHECK(IsOwner()); }

 private:
  template <class Callback>
  std::shared_ptr<ScheduledTask> MakeDelayedTask(Callback&& callback,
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
    return AllocateDelayedTask(std::forward<Callback>(callback), delay, owner,
                               run_allowed);
  }
  template <class Callback>
  std::shared_ptr<ScheduledTask> AllocateDelayedTask(Callback&& callback,
                                                     TimeDelta delay,
                                                     bool owner,
                                                     const bool* run_allowed) {
    using Node = DelayedTask<std::decay_t<Callback>>;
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
  bool SubmitDelay(std::shared_ptr<ScheduledTask>& task,
                   base::TimeDelta delay,
                   bool owner);
  // Keep scoped capture construction/publication out of each I/O caller.
  ScopedImmediateTask SubmitScopedImmediate(OnceCallback&& task,
                                            const bool* run_allowed,
                                            bool owner);
  template <bool Scoped, class Callback>
  std::conditional_t<Scoped, ScopedImmediateTask, bool> SubmitImmediate(
      Callback&& callback,
      const bool* run_allowed,
      bool owner,
      bool* wake_required) {
    using Result = std::conditional_t<Scoped, ScopedImmediateTask, bool>;
    auto publish = [&](ImmediateTaskQueue& queue)
#if defined(__linux__)
                       __attribute__((always_inline))
#endif
    -> Result {
#if defined(__linux__)
      if constexpr (OnceCallback::CanEmplaceTrivial<Callback>) {
        queue.emplace_trivial(NextSequence(), run_allowed,
                              std::forward<Callback>(callback), Scoped);
      } else
#endif
      {
        queue.emplace_back(NextSequence(), run_allowed,
                           std::forward<Callback>(callback), Scoped);
      }
      if constexpr (Scoped) {
        // Capture identity/query state while the producer lock is still held.
        return {&queue.back(), lifetime_};
      } else {
        return true;
      }
    };
    // The owner observes its own Stop writes, including reentrant construction;
    // producers serialize this final check with Stop using the queue mutex.
    if (owner) {
      if (!accepting_.load(std::memory_order_relaxed)) {
        return {};
      }
      auto result = publish(*owner_queue_);
      owner_immediate_pending_ = true;
      return result;
    }
    std::lock_guard<std::mutex> lock(submissions_mutex_);
    if (!accepting_.load(std::memory_order_relaxed)) {
      return {};
    }
    // The first accepted entry guarantees a wake; later entries are covered by
    // that publication while this same mutex prevents the owner taking it.
    // Use actual queue size: a prior failed allocation can leave only an
    // ingress hint, with no accepted entry and therefore no promised wake.
    if (wake_required) {
      *wake_required = immediate_->submitted.empty();
    }
    submissions_pending_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    return publish(immediate_->submitted);
  }
  // Immediate queues own callback storage separately from delayed nodes.
  bool RunImmediateTasks();
  bool RunImmediateBatch(ImmediateTaskQueue& queue);
  bool RunImmediateMerged();
  bool RunMixedTasks();
  void RunImmediate(ImmediateTask& entry);
  // A common ordering source for owner posts, producer posts and timer rearms.
  // The counter gives unique order; queue locks provide producer publication.
  uint64_t NextSequence() {
    // Relaxed RMWs assign unique IDs and extend the hypothetical release
    // sequence used by submission ingress fences. The publication mutex, rather
    // than this counter, still protects producer-written task fields.
    const uint64_t value =
        next_sequence_.fetch_add(1, std::memory_order_relaxed);
    // Wrapping would break both FIFO merges and cutoff comparisons.
    BASE_CHECK_NE(value, UINT64_MAX);
    return value;
  }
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
  // Published once by Bind; lifetime_ and its owner remain stable until object
  // destruction. Close invalidates the scheduler link, not the owner metadata.
  std::atomic<bool> bound_{false};
  std::atomic<bool> accepting_{false};
  bool closed_ = false;
  // The existing cache-line padding holds this pointer and owner-only hints.
  // Turns containing only delayed tasks need not inspect immediate queues.
  bool owner_immediate_pending_ = false;
  bool immediate_batch_pending_ = false;
  struct ImmediateTaskQueues {
    // Initially receives immediate tasks posted by the event-loop owner thread.
    // Swapping owner_queue_ and owner_batch_ exchanges its role with
    // owner_batch.
    ImmediateTaskQueue owner;
    // Receives immediate tasks posted by other threads under
    // submissions_mutex_.
    ImmediateTaskQueue submitted;
    // Initially holds owner-thread submissions selected for the current turn.
    // Its role alternates with owner; owner_batch_ identifies the active batch.
    ImmediateTaskQueue owner_batch;
    // Holds cross-thread submissions selected for the current turn. BeginTurn
    // swaps it with submitted under the mutex; the owner executes it unlocked.
    ImmediateTaskQueue submitted_batch;
  };
  std::unique_ptr<ImmediateTaskQueues> immediate_;
  // Stable storage, cheap owner/batch role exchange. No additional allocation
  // or pointer indirection on the hot owner publication path.
  ImmediateTaskQueue* owner_queue_ = nullptr;
  ImmediateTaskQueue* owner_batch_ = nullptr;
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
