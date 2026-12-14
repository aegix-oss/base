#include "base/timer_scheduler.h"

namespace base {

void TimerScheduler::AppendOneShotTasks(
    std::vector<std::shared_ptr<ScheduledTask>>& tasks) {
  for (auto& task : heap_) {
    if (!task->reusable) {
      tasks.push_back(task);
    }
  }
}

void TimerScheduler::Close() {
  for (auto& task : deferred_) {
    if (task) {
      task->pending.store(false, std::memory_order_release);
      task->ClearCallback();
    }
  }
  for (auto& task : heap_) {
    task->heap_index = SIZE_MAX;
    task->pending.store(false, std::memory_order_release);
    if (!task->reusable) {
      task->ClearCallback();
    }
  }
  deferred_.clear();
  heap_.clear();
}

namespace {

bool DeadlineBefore(const std::shared_ptr<ScheduledTask>& a,
                    const std::shared_ptr<ScheduledTask>& b) {
  return a->deadline < b->deadline ||
         (a->deadline == b->deadline && a->sequence < b->sequence);
}

}  // namespace

void TimerScheduler::SetDeadline(const std::shared_ptr<ScheduledTask>& task,
                                 Timestamp time,
                                 SchedulerIngress& ingress) {
  if (task->pending.load() && task->deadline == time) {
    // A no-op rearm must not move this timer behind peers at the same
    // deadline.
    return;
  }
  ++task->generation;
  task->deadline = time;
  latest_deadline_ = std::max(latest_deadline_, time);
  task->sequence = ingress.NextSequence();
  task->pending.store(true, std::memory_order_release);
  if (task->heap_index == SIZE_MAX) {
    Insert(task);
  } else {
    AdjustHeap(task->heap_index);
  }
}

void TimerScheduler::TakeReady(Timestamp now,
                               uint64_t cutoff,
                               std::vector<ReadyScheduledTask>& ready) {
  ready.clear();
  deferred_.clear();
  if (!heap_.empty() && !latest_deadline_.IsInfinite() &&
      latest_deadline_ <= now) {
    // No future entry remains: order the batch without repairing every heap
    // index on every pop. Keep the same cutoff and ready-generation contract.
    std::sort(heap_.begin(), heap_.end(), DeadlineBefore);
    for (auto& task : heap_) {
      task->heap_index = SIZE_MAX;
      if (task->sequence > cutoff) {
        deferred_.push_back(std::move(task));
      } else if (task->pending.load()) {
        const uint64_t generation = task->generation;
        ready.push_back({std::move(task), generation});
      }
    }
    heap_.clear();
    latest_deadline_ = Timestamp::Zero();
  } else {
    while (!heap_.empty() && !heap_[0]->deadline.IsInfinite() &&
           heap_[0]->deadline <= now) {
      auto task = Remove(0);
      if (task->sequence > cutoff) {
        // Do not stop at a newly scheduled timer: an older eligible timer can
        // be deeper in the heap. Reinsert these nodes only after extraction
        // ends.
        deferred_.push_back(std::move(task));
        continue;
      }
      if (task->pending.load()) {
        const uint64_t generation = task->generation;
        ready.push_back({std::move(task), generation});
      }
    }
  }
  for (auto& task : deferred_) {
    Insert(std::move(task));
  }
  deferred_.clear();
}

void TimerScheduler::Insert(std::shared_ptr<ScheduledTask> task) {
  const size_t index = heap_.size();
  task->heap_index = index;
  latest_deadline_ = std::max(latest_deadline_, task->deadline);
  heap_.push_back(std::move(task));
  Up(index);
}

void TimerScheduler::Swap(size_t a, size_t b) {
  std::swap(heap_[a], heap_[b]);
  heap_[a]->heap_index = a;
  heap_[b]->heap_index = b;
}

void TimerScheduler::Up(size_t index) {
  while (index != 0) {
    const size_t parent = (index - 1) / 2;
    if (!DeadlineBefore(heap_[index], heap_[parent])) {
      break;
    }
    Swap(index, parent);
    index = parent;
  }
}

void TimerScheduler::Down(size_t index) {
  while (index * 2 + 1 < heap_.size()) {
    size_t child = index * 2 + 1;
    if (child + 1 < heap_.size() &&
        DeadlineBefore(heap_[child + 1], heap_[child])) {
      ++child;
    }
    if (!DeadlineBefore(heap_[child], heap_[index])) {
      break;
    }
    Swap(child, index);
    index = child;
  }
}

void TimerScheduler::AdjustHeap(size_t index) {
  // Only this slot changed. If it precedes its parent, its subtree order is
  // already valid; otherwise only the downward relation can need repair.
  if (index && DeadlineBefore(heap_[index], heap_[(index - 1) / 2])) {
    Up(index);
  } else {
    Down(index);
  }
}

std::shared_ptr<ScheduledTask> TimerScheduler::Remove(size_t index) {
  // Transfer ownership instead of incrementing the control block both here
  // and in TakeReady. The local reference keeps detached tasks alive while
  // the heap is repaired and becomes the ready/deferred queue's reference.
  auto removed = std::move(heap_[index]);
  if (index != heap_.size() - 1) {
    heap_[index] = std::move(heap_.back());
    heap_[index]->heap_index = index;
  }
  heap_.pop_back();
  if (heap_.empty()) {
    latest_deadline_ = Timestamp::Zero();
  }
  removed->heap_index = SIZE_MAX;
  // Removing the last slot needs no repair. Otherwise the moved last node can
  // violate order in either direction, so use AdjustHeap rather than only
  // Down.
  if (index < heap_.size()) {
    AdjustHeap(index);
  }
  return removed;
}

}  // namespace base
