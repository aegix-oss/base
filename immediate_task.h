#ifndef BASE_IMMEDIATE_TASK_H_
#define BASE_IMMEDIATE_TASK_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <thread>
#include <utility>

#include "base/check.h"
#include "base/once_callback.h"
#include "base/scheduled_task.h"

namespace base {

// Immediate task storage and cancellation for TaskScheduler. This module owns
// queue slots and callback storage; scheduling order and thread admission
// remain the scheduler's responsibility. Cancellation shares the
// SchedulerLifetime metadata in scheduled_task.h with delayed-task and timer
// handles. Immediate callbacks use their own queue slots, not ScheduledTask
// nodes or the deadline heap.
//
// Linux/Android branches below preserve measured CPU tradeoffs, not OS API
// requirements. Lifetime caching, trivial emplacement and consumed-batch
// cleanup are portable in principle, but are not uniformly faster on
// Windows/macOS. See docs/021 and docs/022 for measurements and the portability
// assessment.

// Stable query state for scoped immediate handles. A slot creates this lazily
// and reuses it across submissions; old handles retain their own sequence.
// Keeping only this state alive makes IsPending safe after queue destruction
// without retaining the queue or its captures. Zero means no pending delivery.
struct ImmediateTaskState {
  std::atomic<uint64_t> pending_sequence{0};
#if defined(__linux__)
  // ARM Linux/Android measurements benefit from retaining this once per slot.
  // Initialize before publishing the first handle; keep it immutable
  // thereafter.
  std::shared_ptr<SchedulerLifetime> lifetime;
#endif
};

// An immediate, one-shot task owned directly by ImmediateTaskQueue, without
// timer metadata or a shared ScheduledTask node. Used for Executor posts and
// queued coroutine resumptions; ScopedImmediateTask may withdraw a queued
// callback. OnceCallback detaches the target before invoking user code, so a
// reentrant Stop cannot destroy the currently executing capture.
struct ImmediateTask {
  uint64_t sequence;
  const bool* run_allowed;
  OnceCallback callback;
  std::shared_ptr<ImmediateTaskState> state;

  void MarkNotPending() noexcept {
    if (state) {
      state->pending_sequence.store(0, std::memory_order_release);
    }
  }
  void Reset() noexcept {
    MarkNotPending();
    callback.Reset();
  }
};

// Stores ImmediateTask submissions or a frozen execution batch, retaining deque
// slots across turns for reuse. Standard deque::clear/pop_front block retention
// differs between STL implementations; empty slots own no capture. Only the
// prefix [0, size_) belongs to the current submission/batch.
class ImmediateTaskQueue {
 public:
  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }
  auto begin() { return entries_.begin(); }
  auto end() { return entries_.begin() + static_cast<ptrdiff_t>(size_); }
  ImmediateTask& back() { return (*this)[size_ - 1]; }
  ImmediateTask& operator[](size_t i) { return i == 0 ? *first_ : entries_[i]; }
  void emplace_back(uint64_t sequence,
                    const bool* run_allowed,
                    OnceCallback&& callback,
                    bool track_pending = true) {
    if (size_ == entries_.size()) {
      Grow(sequence, run_allowed, std::move(callback), track_pending);
      return;
    }
    auto& entry = (*this)[size_];
    if (track_pending && !entry.state) {
      entry.state = std::make_shared<ImmediateTaskState>();
    }
    entry.sequence = sequence;
    entry.run_allowed = run_allowed;
    entry.callback = std::move(callback);
    if (track_pending) {
      entry.state->pending_sequence.store(sequence, std::memory_order_release);
    }
    ++size_;
  }

#if defined(__linux__)
  template <class Callback>
    requires(OnceCallback::CanEmplaceTrivial<Callback>)
#if defined(__ANDROID__)
  __attribute__((always_inline))
#endif
  void emplace_trivial(uint64_t sequence,
                       const bool* run_allowed,
                       Callback&& callback,
                       bool track_pending) {
    if (size_ == entries_.size()) {
      Grow(sequence, run_allowed,
           OnceCallback(std::forward<Callback>(callback)), track_pending);
      return;
    }
    auto& entry = (*this)[size_];
    if (track_pending && !entry.state) {
      entry.state = std::make_shared<ImmediateTaskState>();
    }
    entry.sequence = sequence;
    entry.run_allowed = run_allowed;
    entry.callback.EmplaceTrivial(std::forward<Callback>(callback));
    if (track_pending) {
      entry.state->pending_sequence.store(sequence, std::memory_order_release);
    }
    ++size_;
  }
#endif
  void swap(ImmediateTaskQueue& other) noexcept {
    entries_.swap(other.entries_);
    std::swap(size_, other.size_);
    std::swap(first_, other.first_);
  }

  // Only after every entry in a frozen batch was consumed successfully.
  // Exceptions retain the normal clear/Stop cleanup path.
  void clear_consumed() noexcept {
#if defined(__linux__)
#ifndef NDEBUG
    for (size_t i = 0; i != size_; ++i) {
      BASE_DCHECK(!(*this)[i].callback);
      BASE_DCHECK(!(*this)[i].state ||
                  (*this)[i].state->pending_sequence.load() == 0);
    }
#endif
    size_ = 0;
#else
    clear();
#endif
  }

  void clear() noexcept {
    const auto count = std::exchange(size_, 0);
    for (size_t i = 0; i != count; ++i) {
      // Detach before destruction; a capture destructor can reenter Stop.
      (*this)[i].Reset();
    }
  }

 private:
  // Allocation and deque-map growth stay off the reusable-slot inline path.
  void Grow(uint64_t sequence,
            const bool* run_allowed,
            OnceCallback&& callback,
            bool track_pending);
  std::deque<ImmediateTask> entries_;
  // push_back preserves references. Swap transfers this pointer with storage.
  ImmediateTask* first_ = nullptr;
  size_t size_ = 0;
};

// Owns the responsibility to cancel one callback in an
// ImmediateTaskQueue. It does not own the callback, queue, or
// coroutine itself. Destruction clears the pending callback unless Complete()
// has disarmed the handle; moving transfers this responsibility.
//
// Returned by EventLoop::PostTask. Detach() leaves the task queued while giving
// up cancellation responsibility; Cancel() preserves handle validity but clears
// pending delivery. Public handles support cross-thread IsPending() snapshots.
//
// Also used by Yield to withdraw a queued coroutine-resume callback when the
// awaiter is cancelled/destroyed before resumption. Otherwise that callback
// could later resume a coroutine whose frame has already been destroyed. On
// normal resumption, await_resume() calls Complete() because the scheduler
// already consumed the callback. This class neither requests cancellation of
// the whole coroutine nor interrupts a callback that has begun executing.
//
// The slot is borrowed and remains at a stable address across deque growth and
// batch swaps. Its sequence identifies this submission, so an old handle cannot
// cancel newer work that reuses the same slot. Shared SchedulerLifetime
// metadata outlives the queue and disables slot access before Stop/Close
// cleanup; retaining this metadata does not keep the scheduler or its slots
// alive.
//
// Cancellation requires the owner thread while slot access is valid. Detach()
// may run on a producer thread. Concurrent modification of the same handle is
// unsupported. IsPending() only reads retained atomic state and never
// dereferences a retired queue.
class ScopedImmediateTask {
 public:
  // Creates a disarmed handle with no cancellation responsibility.
  ScopedImmediateTask() = default;

  // The scheduler supplies a non-null slot and its matching lifetime metadata.
#if defined(__linux__)
  ScopedImmediateTask(ImmediateTask* entry,
                      const std::shared_ptr<SchedulerLifetime>& lifetime)
      : lifetime_(lifetime.get()),
        state_(entry->state),
        entry_(entry),
        sequence_(entry->sequence) {
    if (!state_->lifetime) {
      state_->lifetime = lifetime;
    }
    BASE_DCHECK(state_->lifetime.get() == lifetime_);
  }

#else
  ScopedImmediateTask(ImmediateTask* entry,
                      std::shared_ptr<SchedulerLifetime> lifetime)
      : lifetime_(std::move(lifetime)),
        state_(entry->state),
        entry_(entry),
        sequence_(entry->sequence) {}

#endif

  // Transfers cancellation responsibility and disarms the source.
  ScopedImmediateTask(ScopedImmediateTask&& other) noexcept
#if defined(__linux__)
      : lifetime_(std::exchange(other.lifetime_, nullptr)),
#else
      : lifetime_(std::move(other.lifetime_)),
#endif
        state_(std::move(other.state_)),
        entry_(std::exchange(other.entry_, nullptr)),
        sequence_(std::exchange(other.sequence_, 0)) {
  }

  // Transfers the new responsibility and cancels the previously guarded
  // callback.
  ScopedImmediateTask& operator=(ScopedImmediateTask&& other) noexcept {
    if (this != &other) {
      // Install the new handle before old captures can destroy its owner.
      ScopedImmediateTask previous(std::move(*this));
#if defined(__linux__)
      lifetime_ = std::exchange(other.lifetime_, nullptr);
#else
      lifetime_ = std::move(other.lifetime_);
#endif
      state_ = std::move(other.state_);
      entry_ = std::exchange(other.entry_, nullptr);
      sequence_ = std::exchange(other.sequence_, 0);
      return *this;
    }
    return *this;
  }
  ScopedImmediateTask(const ScopedImmediateTask&) = delete;
  ScopedImmediateTask& operator=(const ScopedImmediateTask&) = delete;

  // Automatically withdraws the callback if this handle is still armed.
  ~ScopedImmediateTask() { Cancel(); }

  // Validity survives completion, cancellation and loop destruction. Moving,
  // Detach() and Complete() invalidate the handle; validity is not pending
  // state.
  bool IsValid() const noexcept { return sequence_ != 0; }
  explicit operator bool() const noexcept { return IsValid(); }

  // A snapshot, not proof that a callback has returned: pending is cleared
  // before invocation. Public PostTask handles only read stable atomic state.
  bool IsPending() const noexcept {
    if (!entry_ ||
        !lifetime_->cancellation_slots_valid.load(std::memory_order_acquire)) {
      return false;
    }
    return state_->pending_sequence.load(std::memory_order_acquire) ==
           sequence_;
  }

  // Relinquishes cancellation without withdrawing queued work. Safe on a
  // producer thread; does not access the queue slot or execute user captures.
  void Detach() noexcept {
    entry_ = nullptr;
    sequence_ = 0;
    state_.reset();
#if defined(__linux__)
    lifetime_ = nullptr;
#else
    lifetime_.reset();
#endif
  }

  // Disarms after the scheduler has consumed the callback. Does not execute or
  // remove queued work; calling this before execution would waive cancellation.
  // Yield calls this from await_resume() on normal resumption.
  void Complete() noexcept { Detach(); }

  // Disarms and clears this submission's callback if its slot is still valid.
  // Safe to repeat; revoked slot access or a reused slot makes this a no-op.
  // Cancelling releases pending captures but does not erase the queue slot.
  void Cancel() noexcept {
    auto* entry = std::exchange(entry_, nullptr);
    if (!entry ||
        !lifetime_->cancellation_slots_valid.load(std::memory_order_acquire)) {
      return;
    }
    BASE_DCHECK(std::this_thread::get_id() == lifetime_->owner);
    if (entry->sequence == sequence_) {
      // Empty the slot before destroying its capture, which may reenter Stop.
      entry->Reset();
    }
  }

 private:
#if defined(__linux__)
  // Borrowed from state_->lifetime, which outlives queue destruction.
  SchedulerLifetime* lifetime_ = nullptr;
#else
  std::shared_ptr<SchedulerLifetime> lifetime_;
#endif
  std::shared_ptr<ImmediateTaskState> state_;
  ImmediateTask* entry_ = nullptr;
  uint64_t sequence_ = 0;
};

}  // namespace base

#endif  // BASE_IMMEDIATE_TASK_H_
