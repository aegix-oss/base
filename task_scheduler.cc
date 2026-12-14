#include "base/task_scheduler.h"

namespace base {

void TaskScheduler::Bind() {
  queues_ = std::make_unique<TaskQueues>();
  owner_queue_ = &queues_->owner;
  owner_batch_ = &queues_->owner_batch;
}

void TaskScheduler::Close() {
  owner_queue_->clear();
  queues_->submitted.clear();
  owner_batch_->clear();
  queues_->submitted_batch.clear();
}

void TaskScheduler::Stop() {
  owner_pending_ = false;
  // Preserve slots when capture destruction reenters Stop from Cancel.
  owner_queue_->clear();
  queues_->submitted.clear();
  for (auto* queue : {owner_batch_, &queues_->submitted_batch}) {
    for (auto& entry : *queue) {
      entry.MarkNotPending();
      auto callback = std::move(entry.callback);
    }
  }
}



bool TaskScheduler::RunImmediateMerged(const SchedulerBinding& binding) {
  auto owner = owner_batch_->begin();
  auto producer = queues_->submitted_batch.begin();
  const auto owner_end = owner_batch_->end();
  const auto producer_end = queues_->submitted_batch.end();
  while (owner != owner_end && producer != producer_end) {
    auto& entry = owner->sequence < producer->sequence ? *owner++ : *producer++;
    RunImmediate(entry, binding);
  }
  for (; owner != owner_end; ++owner) {
    RunImmediate(*owner, binding);
  }
  for (; producer != producer_end; ++producer) {
    RunImmediate(*producer, binding);
  }
  owner_batch_->clear_consumed();
  queues_->submitted_batch.clear_consumed();
  batch_pending_ = false;
  return true;
}

}  // namespace base
