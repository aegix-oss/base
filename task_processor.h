#ifndef BASE_TASK_PROCESSOR_H_
#define BASE_TASK_PROCESSOR_H_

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
#include "base/compiler.h"
#include "base/delayed_task.h"
#include "base/delayed_task_scheduler.h"
#include "base/scheduled_task.h"
#include "base/task_scheduler.h"
#include "base/timer_scheduler.h"

namespace base {
namespace coro {
class Yield;
}
// Scheduling policy independent of epoll/IOCP/kqueue and protocol kernels.
// PostTask and PostDelayedTask may be called by producers; container
// draining, heap operations and callback execution belong to the owner. Callers
// must serialize teardown with producers and prevent nested execution. This
// class does not wake the OS loop; EventLoop handles wakeups after successful
// cross-thread publication.
//
// Ordinary work: owner/producer queues -> BeginTurn snapshots -> RunTasks
// merge. Timed work: owner inserts directly, producer hands off at BeginTurn ->
// indexed heap -> TakeReady snapshot -> RunReady generation check. Both timed
// task kinds share deadline ordering, but no global FIFO is promised between
// ordinary and timed phases. A sequence cutoff bounds the turn's eligible work
// rather than imposing a fixed task count or a time budget on user callbacks.
// After a previously idle wait, EventLoop may request the first ordinary
// snapshot via RunTasksAfterWait while retaining the original timer cutoff.
class TaskProcessor {
 public:
  // Construct unbound and rejecting submissions; clock must outlive this
  // object.
  explicit TaskProcessor(const Clock& clock);
  // May run on any thread after Close, or if Bind was never called.
  ~TaskProcessor();

  // Called once on the owner before publication. Creates the lifetime/cache on
  // that thread, so constructing the containing EventLoop elsewhere is safe.
  void Bind();

  // Owner only, after producers and task dispatch have stopped. Invalidate the
  // lifetime link before destroying captures; surviving handles become inert.
  void Close();

  // Publish a delayed task or return null if empty/stopped. Zero and negative
  // delays become 500 microseconds; every node goes through the timer heap.
  // Store a decayed concrete callable together with its node. The
  // shared_ptr retains the concrete deleter when converted to ScheduledTask
  // ownership; ScheduledTask therefore needs no virtual destructor for this
  // path.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  std::shared_ptr<ScheduledTask> PostDelayedTask(
      Callback&& callback,
      base::TimeDelta delay,
      const bool* run_allowed = nullptr,
      bool* wake_required = nullptr) {
    constexpr auto kNonpositiveDelay = TimeDelta::FromMicroseconds(500);
    const bool owner = IsOwner();
    auto task = delayed_.MakeTask(binding_, std::forward<Callback>(callback),
                                  run_allowed);
    if (!task ||
        !SubmitDelayedTask(
            task, delay <= TimeDelta::Zero() ? kNonpositiveDelay : delay,
            owner)) {
      return nullptr;
    }
    if (wake_required) {
      *wake_required = !owner;
    }
    return task;
  }

  // Shared publication path for public PostTask and Executor.
  // Scoped submissions retain cancellation and cross-thread pending queries.
  // Executor uses Scoped=false: it only needs admission, not a temporary
  // handle.
  template <bool Scoped = true, class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  [[nodiscard]] std::conditional_t<Scoped, ScopedTask, bool> PostTask(
      Callback&& callback,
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
#if defined(__linux__)
      // The successful accepting acquire already published Bind's immutable
      // owner metadata, just as in the unscoped path below. Avoid acquiring the
      // bound flag again on the Linux/Android immediate-handle path.
      const bool owner = binding_.lifetime->owner == std::this_thread::get_id();
#else
      const bool owner = IsOwner();
#endif
      if (wake_required) {
        *wake_required = !owner;
      }
      OnceCallback task(std::forward<Callback>(callback));
      return SubmitScopedImmediateTask(std::move(task), run_allowed, owner);
    } else {
      // The accepting acquire publishes Bind's immutable lifetime/owner fields.
      // It also rejects pre-Bind calls, so no second bound acquire is needed.
      const bool owner = binding_.lifetime->owner == std::this_thread::get_id();
      // EventLoop consumes this only after successful admission. Publication
      // still rechecks acceptance, including a constructor reentering Stop.
      if (wake_required) {
        *wake_required = !owner;
      }
      if constexpr (OnceCallback::CanEmplaceTrivial<Callback>) {
        return immediate_.SubmitTask<Scoped>(std::forward<Callback>(callback),
                                             run_allowed, owner, wake_required,
                                             binding_, ingress_);
      }
      OnceCallback task(std::forward<Callback>(callback));
      return immediate_.SubmitTask<Scoped>(std::move(task), run_allowed, owner,
                                           wake_required, binding_, ingress_);
    }
  }
  // Owner-only reusable node creation; initially absent from the deadline heap.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&>)
  std::shared_ptr<ScheduledTask> MakeTimer(Callback&& callback) {
    CheckOwner();
    return timers_.MakeTimer(std::forward<Callback>(callback),
                             binding_.lifetime);
  }
  // Preserve sequence/generation for an unchanged pending deadline. Otherwise
  // assign a new sequence and invalidate any previously extracted ready entry.
  void SetDeadline(const std::shared_ptr<ScheduledTask>& task, Timestamp time);
  // Owner only and idempotent. Cancel a delayed/timer node and remove its heap
  // entry immediately. Does not interrupt a running callback. ScopedTask owns
  // cancellation of immediate queue slots separately.
  void Cancel(ScheduledTask& task);
  // Swap submitted work into reusable snapshots and return the common sequence
  // cutoff. Work published after the snapshot belongs to a subsequent turn.
  // A completely empty owner may skip the lock when no publication is visible.
  // Dispatch phases below rely on EventLoop::RunOnce's owner check; their
  // repeated owner assertions are debug-only.
#if defined(_WIN32)
  uint64_t BeginTurn();
#else
  BASE_INLINE uint64_t BeginTurn() {
#if BASE_LINUX_ARM32_GCC
    // ARM GCC's non-LTO build benefits from an independent idle/I/O frame.
    // Keep the frequent owner-post turn inline without inflating that path.
    if (!immediate_.HasOwnerTasks()) {
      return BeginTurnWithoutOwnerTasks();
    }
#endif
    BASE_DCHECK(IsOwner());
    immediate_.BeginTurn();
    const uint64_t cutoff = sequence();
    // The acquire sequence read precedes the ingress hint, as required by
    // producers' release fence. Only a published handoff needs the slow path.
    return ingress_.pending.load(std::memory_order_relaxed) ? CollectSubmitted()
                                                            : cutoff;
  }
#endif
  // Merge the two ordered ordinary snapshots in place and execute all entries
  // that are still pending. Returns whether the snapshots contained any
  // entries.
#if defined(_WIN32)
  bool RunTasks();
#else
  BASE_INLINE bool RunTasks() {
    BASE_DCHECK(IsOwner());
    return immediate_.RunTasks(binding_);
  }
#endif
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
  bool HasTimers() const { return !timers_.empty(); }
  // Zero if new submissions need a turn, infinity if no finite wake is needed,
  // otherwise the earliest heap deadline. This does not consume submissions.
  Timestamp NextDeadline() const;
  // Highest allocated sequence, not a completion counter. Acquire observes
  // ingress hints fenced before producer IDs; the mutex is still required to
  // read producer queues whenever an outstanding hint is visible.
  uint64_t sequence() const { return ingress_.sequence(); }
  // Reject new posts and cancel one-shot tasks, including ordinary snapshots.
  // Existing reusable timers remain available for shutdown/drain logic.
  void Stop();
  // An observation only: submission checks again at the publication boundary to
  // handle a producer racing with Stop. Acceptance never transitions back to
  // true.
  bool accepting() const {
    return binding_.accepting.load(std::memory_order_acquire);
  }
  // Binding must already be published to this caller. Owner identity is
  // immutable until destruction; this avoids acquiring the same publication
  // twice when EventLoop::IsBound or Executor's admission contract did so.
  std::thread::id owner_thread() const {
    BASE_DCHECK(binding_.bound.load(std::memory_order_relaxed));
    return binding_.lifetime->owner;
  }

  bool IsOwner() const {
    return binding_.bound.load(std::memory_order_acquire) &&
           std::this_thread::get_id() == binding_.lifetime->owner;
  }
  // Owner-only operations rely on the caller's thread-affinity contract.
  // Inline so release builds do not retain an empty out-of-line call.
  void CheckOwner() const { BASE_DCHECK(IsOwner()); }

 private:
  friend class coro::Yield;

  // Yield always runs on the owner. Use the same queue, ordering and scoped
  // cancellation as PostTask, without a producer check or wakeup.
  template <class Callback>
  ScopedTask PostYield(Callback callback) {
    static_assert(OnceCallback::CanEmplaceTrivial<Callback>);
    if (!accepting()) {
      return {};
    }
    return immediate_.SubmitTask<true>(std::move(callback), nullptr, true,
                                       nullptr, binding_, ingress_);
  }

  uint64_t CollectSubmitted();
#if BASE_LINUX_ARM32_GCC
  uint64_t BeginTurnWithoutOwnerTasks();
#endif
  // These two ABI boundaries keep publication code out of every I/O caller.
  bool SubmitDelayedTask(std::shared_ptr<ScheduledTask>& task,
                         TimeDelta delay,
                         bool owner);

  ScopedTask SubmitScopedImmediateTask(OnceCallback&& task,
                                       const bool* run_allowed,
                                       bool owner);

 private:
  SchedulerBinding binding_;
  TaskScheduler immediate_;
  alignas(64) SchedulerIngress ingress_;
  DelayedTaskScheduler delayed_;
  TimerScheduler timers_;
};
}  // namespace base
#endif  // BASE_TASK_PROCESSOR_H_
