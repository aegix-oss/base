#include "base/task_processor.h"

namespace base {

TaskProcessor::TaskProcessor(const Clock& clock) : binding_(clock) {}

TaskProcessor::~TaskProcessor() {
  BASE_CHECK(!binding_.bound.load(std::memory_order_relaxed) ||
             binding_.closed);
}

void TaskProcessor::Bind() {
  BASE_CHECK(!binding_.bound.load(std::memory_order_relaxed));
  binding_.lifetime = std::make_shared<SchedulerLifetime>();
  immediate_.Bind();
  binding_.lifetime->owner = std::this_thread::get_id();
  binding_.lifetime->processor.store(this);
  binding_.bound.store(true, std::memory_order_release);
  binding_.accepting.store(true, std::memory_order_release);
}

void TaskProcessor::Close() {
  BASE_CHECK(IsOwner());
  if (binding_.closed) {
    return;
  }
  binding_.closed = true;
  binding_.lifetime->cancellation_slots_valid.store(false,
                                                    std::memory_order_release);
  binding_.accepting.store(false);
  // Revoke the link before capture destruction can release another handle.
  binding_.lifetime->processor.store(nullptr, std::memory_order_release);
  binding_.lifetime->delayed_allocations->StopCaching();
  immediate_.Close();
  delayed_.Close();
  timers_.Close();
}

void TaskProcessor::SetDeadline(const std::shared_ptr<ScheduledTask>& task,
                                Timestamp time) {
  CheckOwner();
  timers_.SetDeadline(task, time, ingress_);
}

void TaskProcessor::Cancel(ScheduledTask& task) {
  CheckOwner();
  timers_.Cancel(task);
}

#if defined(_WIN32)
// Keep the native-wait frame small. Pure task loops still skip empty IOCP
// polls.
uint64_t TaskProcessor::BeginTurn() {
  BASE_DCHECK(IsOwner());
  immediate_.BeginTurn();
  const uint64_t cutoff = sequence();
  return ingress_.pending.load(std::memory_order_relaxed) ? CollectSubmitted()
                                                          : cutoff;
}

bool TaskProcessor::RunTasks() {
  BASE_DCHECK(IsOwner());
  return immediate_.RunTasks(binding_);
}
#endif

#if defined(__linux__) && defined(__arm__) && defined(__GNUC__) && \
    !defined(__clang__)
uint64_t TaskProcessor::BeginTurnWithoutOwnerTasks() {
  BASE_DCHECK(IsOwner());
  immediate_.BeginTurn();
  const uint64_t cutoff = sequence();
  return ingress_.pending.load(std::memory_order_relaxed) ? CollectSubmitted()
                                                          : cutoff;
}
#endif

uint64_t TaskProcessor::CollectSubmitted() {
  uint64_t cutoff;
  {
    std::lock_guard<std::mutex> lock(ingress_.mutex);
    immediate_.CollectSubmitted();
    delayed_.CollectSubmitted();
    ingress_.pending.store(false, std::memory_order_release);
    cutoff = sequence();
  }
  delayed_.InsertSubmitted(timers_);
  return cutoff;
}

void TaskProcessor::RunTasksAfterWait() {
  BASE_DCHECK(IsOwner());
  if (immediate_.HasOwnerTasks() ||
      !ingress_.pending.load(std::memory_order_acquire)) {
    return;
  }
  BeginTurn();
  RunTasks();
}

void TaskProcessor::TakeReady(Timestamp now,
                              uint64_t cutoff,
                              std::vector<ReadyScheduledTask>& ready) {
  BASE_DCHECK(IsOwner());
  timers_.TakeReady(now, cutoff, ready);
}

void TaskProcessor::RunReady(std::vector<ReadyScheduledTask>& ready) {
  timers_.RunReady(ready, [this](ScheduledTask& task) {
    delayed_.RunTask(task, binding_, timers_);
  });
}

Timestamp TaskProcessor::NextDeadline() const {
  if (ingress_.pending.load(std::memory_order_acquire) ||
      immediate_.HasOwnerTasks()) {
    return Timestamp::Zero();
  }
  return timers_.NextDeadline();
}

void TaskProcessor::Stop() {
  BASE_CHECK(IsOwner());
  if (binding_.closed) {
    return;
  }
  binding_.lifetime->cancellation_slots_valid.store(false,
                                                    std::memory_order_release);
  std::vector<std::shared_ptr<ScheduledTask>> cancel;
  {
    std::lock_guard<std::mutex> lock(ingress_.mutex);
    binding_.accepting.store(false, std::memory_order_release);
    delayed_.TakeSubmitted(cancel);
    ingress_.pending.store(false, std::memory_order_release);
  }
  immediate_.Stop();
  timers_.AppendOneShotTasks(cancel);
  // Capture destruction may reenter Stop; hold nodes and stay outside the lock.
  for (auto& task : cancel) {
    if (task) {
      Cancel(*task);
    }
  }
}

bool TaskProcessor::SubmitDelayedTask(std::shared_ptr<ScheduledTask>& task,
                                      TimeDelta delay,
                                      bool owner) {
  return delayed_.Submit(task, delay, owner, binding_, ingress_, timers_);
}

ScopedTask TaskProcessor::SubmitScopedImmediateTask(OnceCallback&& task,
                                                    const bool* run_allowed,
                                                    bool owner) {
  return immediate_.SubmitScopedTask(std::move(task), run_allowed, owner,
                                     binding_, ingress_);
}

}  // namespace base
