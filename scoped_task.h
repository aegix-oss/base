#ifndef BASE_SCOPED_TASK_H_
#define BASE_SCOPED_TASK_H_

#include <memory>

namespace base {
namespace internal {
struct ScheduledTask;
}
class EventLoop;

// Move-only cancellation handle for a one-shot EventLoop task. Keeping the
// handle does not keep the loop alive. Destruction cancels unless detached;
// moving transfers that responsibility, and move assignment cancels old work.
class ScopedTask {
 public:
  ScopedTask() = default;
  ~ScopedTask();
  ScopedTask(ScopedTask&&) noexcept;
  ScopedTask& operator=(ScopedTask&&) noexcept;
  ScopedTask(const ScopedTask&) = delete;
  ScopedTask& operator=(const ScopedTask&) = delete;

  // Cancel/destruction while the scheduler exists require the owner thread,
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
  // task has completed, was cancelled, or its EventLoop has been destroyed.
  bool IsValid() const { return task_ != nullptr; }

 private:
  friend class EventLoop;
  explicit ScopedTask(std::shared_ptr<internal::ScheduledTask> task);
  std::shared_ptr<internal::ScheduledTask> task_;
};
}  // namespace base
#endif  // BASE_SCOPED_TASK_H_
