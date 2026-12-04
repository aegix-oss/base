#include "base/task_scheduler.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "absl/log/absl_check.h"

namespace base {
namespace internal {

TaskAllocationCache::~TaskAllocationCache() {
  while (free_) {
    auto* block = free_;
    free_ = block->next;
    ::operator delete(block, std::align_val_t(block_alignment_));
  }
}

void* TaskAllocationCache::Allocate(size_t size, size_t alignment) {
  if (std::this_thread::get_id() == owner_ && caching_) {
    if (block_size_ == 0 && size >= sizeof(FreeBlock) && size <= 1024 &&
        alignment >= alignof(FreeBlock)) {
      block_size_ = size;
      block_alignment_ = alignment;
    }
    if (size == block_size_ && alignment == block_alignment_ && free_) {
      auto* block = free_;
      free_ = block->next;
      cached_bytes_ -= size;
      return block;
    }
  }
  void* block = ::operator new(size, std::align_val_t(alignment));
  // Retain only after allocation succeeds. The posting scheduler owns a
  // reference throughout Allocate, including an allocation-failure unwind.
  references_.fetch_add(1, std::memory_order_relaxed);
  return block;
}

void TaskAllocationCache::Deallocate(void* block,
                                     size_t size,
                                     size_t alignment) {
  if (std::this_thread::get_id() == owner_ && caching_) {
    constexpr size_t max_cached_bytes = 1024 * 1024;
    if (size == block_size_ && alignment == block_alignment_ &&
        cached_bytes_ + size <= max_cached_bytes) {
      free_ = new (block) FreeBlock{free_};
      cached_bytes_ += size;
      return;
    }
  }
  ::operator delete(block, std::align_val_t(alignment));
  // Last operation: Release can destroy this cache and its retained blocks.
  Release();
}

void TaskAllocationCache::StopCaching() {
  ABSL_CHECK(std::this_thread::get_id() == owner_);
  caching_ = false;
  while (free_) {
    auto* block = free_;
    free_ = block->next;
    ::operator delete(block, std::align_val_t(block_alignment_));
    Release();
  }
  cached_bytes_ = 0;
}

void TaskAllocationCache::Release() {
  if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    delete this;
  }
}

SchedulerLifetime::~SchedulerLifetime() {
  delayed_allocations->Release();
}

TaskScheduler::TaskScheduler(const Clock& clock)
    : clock_(clock), lifetime_(std::make_shared<SchedulerLifetime>()) {
  lifetime_->owner = std::this_thread::get_id();
  lifetime_->scheduler.store(this);
}

TaskScheduler::~TaskScheduler() {
  CheckOwner();
  accepting_.store(false);
  // Surviving handles must stop calling into this scheduler before clearing
  // captures, whose destructors may themselves release other task handles.
  lifetime_->scheduler.store(nullptr, std::memory_order_release);
  lifetime_->delayed_allocations->StopCaching();
  // Producers must have stopped before destroying their EventLoop.
  const auto cancel_all = [](auto& container) {
    for (auto& task : container) {
      if (task) {
        task->pending.store(false, std::memory_order_release);
        task->ClearCallback();
      }
    }
  };
  cancel_all(owner_tasks_);
  cancel_all(submitted_tasks_);
  cancel_all(owner_task_batch_);
  cancel_all(submitted_task_batch_);
  cancel_all(submitted_delayed_tasks_);
  for (auto& task : heap_) {
    task->heap_index = SIZE_MAX;
    task->pending.store(false, std::memory_order_release);
    if (!task->reusable) {
      task->ClearCallback();
    }
  }
}

std::shared_ptr<ScheduledTask> TaskScheduler::Post(
    absl::AnyInvocable<void() &&> callback,
    base::TimeDelta delay) {
  return Post<absl::AnyInvocable<void() &&>>(std::move(callback), delay);
}

std::shared_ptr<ScheduledTask> TaskScheduler::MakeTimer(
    absl::AnyInvocable<void()> callback) {
  CheckOwner();
  auto task = std::make_shared<ReusableTimerTask>(std::move(callback));
  task->lifetime = lifetime_;
  return task;
}

void TaskScheduler::SetDeadline(const std::shared_ptr<ScheduledTask>& task,
                                Timestamp time) {
  CheckOwner();
  if (task->pending.load() && task->deadline == time) {
    // A no-op rearm must not move this timer behind peers at the same deadline.
    return;
  }
  ++task->generation;
  task->deadline = time;
  latest_deadline_ = std::max(latest_deadline_, time);
  task->sequence = NextSequence();
  task->pending.store(true, std::memory_order_release);
  if (task->heap_index == SIZE_MAX) {
    Insert(task);
  } else {
    AdjustHeap(task->heap_index);
  }
}

void TaskScheduler::Cancel(ScheduledTask& task) {
  CheckOwner();
  if (!task.pending.load(std::memory_order_acquire)) {
    return;
  }
  // After publication, only the owner changes pending. Queries on other
  // threads need atomic visibility, but cancellation needs no
  // read-modify-write.
  task.pending.store(false, std::memory_order_release);
  ++task.generation;
  if (task.heap_index != SIZE_MAX) {
    Remove(task.heap_index);
  }
  task.deadline = Timestamp::Zero();
  // Only one-shot captures are released here. Reusable Timer callbacks stay
  // available until the Timer/node is destroyed, even after cancellation.
  if (!task.reusable) {
    task.ClearCallback();
  }
}

uint64_t TaskScheduler::BeginTurn() {
  CheckOwner();
  ABSL_CHECK(owner_task_batch_.empty() && submitted_task_batch_.empty());
  uint64_t cutoff = sequence();
  if (!submissions_pending_.load(std::memory_order_relaxed)) {
    // A producer announces ingress before allocating its sequence. The release
    // fence in Submit pairs with the cutoff's acquire load (including later
    // RMWs in that release sequence). Thus a producer included in this cutoff
    // cannot hide an unfinished publication behind a false ingress hint.
    // Owner work needs no queue lock; later producers belong to a later turn.
    owner_task_batch_.swap(owner_tasks_);
    return cutoff;
  }
  {
    std::lock_guard<std::mutex> lock(submissions_mutex_);
    submitted_task_batch_.swap(submitted_tasks_);
    incoming_delayed_tasks_.swap(submitted_delayed_tasks_);
    submissions_pending_.store(false, std::memory_order_release);
    // Cross-thread sequence assignment and publication use this same lock.
    // A producer cannot obtain an eligible sequence yet miss this handoff.
    cutoff = sequence();
  }
  owner_task_batch_.swap(owner_tasks_);
  for (auto& task : incoming_delayed_tasks_) {
    if (task->pending.load()) {
      Insert(std::move(task));
    }
  }
  incoming_delayed_tasks_.clear();
  return cutoff;
}

bool TaskScheduler::RunTasks() {
  CheckOwner();
  auto owner = owner_task_batch_.begin();
  auto producer = submitted_task_batch_.begin();
  const auto owner_end = owner_task_batch_.end();
  const auto producer_end = submitted_task_batch_.end();
  const bool had_tasks = owner != owner_end || producer != producer_end;
  // Both snapshots are sequence-ordered: the owner posts serially and producers
  // assign their sequence under the publication lock. Merge while executing;
  // no third buffer or reference-count copy is needed. This is submission
  // order, not a promise about wall-clock call start times across producer
  // threads.
  while (owner != owner_end && producer != producer_end) {
    const bool from_owner = (*owner)->sequence < (*producer)->sequence;
    auto& task = from_owner ? *owner++ : *producer++;
    RunTask(*task);
    if (from_owner) {
      task.reset();
    }
  }
  for (; owner != owner_end; ++owner) {
    RunTask(**owner);
    owner->reset();
  }
  for (; producer != producer_end; ++producer) {
    RunTask(**producer);
  }
  owner_task_batch_.clear();
  submitted_task_batch_.clear();
  return had_tasks;
}

void TaskScheduler::RunTasksAfterWait() {
  CheckOwner();
  if (!owner_tasks_.empty() ||
      !submissions_pending_.load(std::memory_order_acquire)) {
    return;
  }
  BeginTurn();
  RunTasks();
}

void TaskScheduler::TakeReady(Timestamp now,
                              uint64_t cutoff,
                              std::vector<ReadyTask>& ready) {
  CheckOwner();
  ready.clear();
  deferred_.clear();
  if (!heap_.empty() && !latest_deadline_.IsInfinite() &&
      latest_deadline_ <= now) {
    // No future entry remains: order the batch without repairing every heap
    // index on every pop. Keep the same cutoff and ready-generation contract.
    std::sort(heap_.begin(), heap_.end(), Before);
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

void TaskScheduler::RunReady(std::vector<ReadyTask>& ready) {
  for (auto& entry : ready) {
    auto& task = entry.task;
    if (!task->pending.load() || task->generation != entry.generation) {
      // An earlier callback may have cancelled or rearmed this ready node.
      continue;
    }
    if (task->reusable) {
      // Clear before calling so self-rearm creates a new pending schedule. The
      // ready entry keeps the callback alive even if it destroys its Timer.
      task->pending.store(false, std::memory_order_release);
      task->deadline = Timestamp::Zero();
      task->dispatch(task.get(), TaskAction::kRun);
    } else {
      RunTask(*task);
    }
  }
  ready.clear();
}

Timestamp TaskScheduler::NextDeadline() const {
  if (submissions_pending_.load(std::memory_order_acquire)) {
    // Even future delayed submissions need a turn to enter the owner heap.
    // No vector access is needed for this hint. A later producer publication
    // sends a wakeup even if this observation finds no outstanding submissions.
    return Timestamp::Zero();
  }
  if (!owner_tasks_.empty()) {
    return Timestamp::Zero();
  }
  return heap_.empty() ? Timestamp::Infinite() : heap_[0]->deadline;
}

void TaskScheduler::Stop() {
  CheckOwner();
  std::vector<std::shared_ptr<ScheduledTask>> cancel;
  {
    std::lock_guard<std::mutex> lock(submissions_mutex_);
    accepting_.store(false, std::memory_order_release);
    cancel.swap(submitted_tasks_);
    cancel.insert(cancel.end(),
                  std::make_move_iterator(submitted_delayed_tasks_.begin()),
                  std::make_move_iterator(submitted_delayed_tasks_.end()));
    submitted_delayed_tasks_.clear();
    submissions_pending_.store(false, std::memory_order_release);
  }
  cancel.insert(cancel.end(), owner_tasks_.begin(), owner_tasks_.end());
  cancel.insert(cancel.end(), owner_task_batch_.begin(),
                owner_task_batch_.end());
  cancel.insert(cancel.end(), submitted_task_batch_.begin(),
                submitted_task_batch_.end());
  for (auto& task : heap_) {
    if (!task->reusable) {
      cancel.push_back(task);
    }
  }
  // Cancel outside the submission lock: capture destruction may post more work
  // or release other handles. Strong references also survive heap removal.
  for (auto& task : cancel) {
    if (task) {
      Cancel(*task);
    }
  }
  // RunTasks may be iterating these snapshots when Stop is called by a
  // callback.
  owner_tasks_.clear();
}

void TaskScheduler::CheckOwner() const {
  ABSL_CHECK(IsOwner());
}

std::shared_ptr<ScheduledTask> TaskScheduler::Submit(
    std::shared_ptr<ScheduledTask> task,
    base::TimeDelta delay,
    bool owner) {
  if (!accepting()) {
    return nullptr;
  }
  const bool immediate = delay <= base::TimeDelta::Zero();
  // Ordinary tasks need ordering but no timestamp; avoid a clock read on their
  // hot path. Timed tasks take their deadline before publication/lock waiting.
  task->deadline =
      immediate ? Timestamp::Zero() : clock_.Now().SaturatingAdd(delay);
  if (owner) {
    task->lifetime = lifetime_;
    task->sequence = NextSequence();
    task->pending.store(true, std::memory_order_release);
    if (immediate) {
      owner_tasks_.push_back(task);
    } else {
      Insert(task);
    }
  } else {
    std::lock_guard<std::mutex> lock(submissions_mutex_);
    // Stop can race with allocation. Recheck acceptance at the publication
    // boundary so a producer cannot enqueue behind Stop's cancellation sweep.
    if (!accepting()) {
      return nullptr;
    }
    task->lifetime = lifetime_;
    // Publish the ingress hint before the ordering key, not after the vector
    // push. BeginTurn can then avoid the mutex when its cutoff includes no
    // outstanding producer. The mutex still publishes all task/vector fields;
    // seeing this hint alone is never permission to read either ingress queue.
    submissions_pending_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    task->sequence = NextSequence();
    task->pending.store(true, std::memory_order_release);
    auto& submissions = immediate ? submitted_tasks_ : submitted_delayed_tasks_;
    submissions.push_back(task);
  }
  return task;
}

uint64_t TaskScheduler::NextSequence() {
  // Relaxed RMWs assign unique IDs and extend the hypothetical release sequence
  // used by Submit's ingress fence. The publication mutex, rather than this
  // counter, still protects producer-written task fields.
  const uint64_t value = next_sequence_.fetch_add(1, std::memory_order_relaxed);
  // Wrapping would break both FIFO merges and cutoff comparisons.
  ABSL_CHECK_NE(value, UINT64_MAX);
  return value;
}

void TaskScheduler::RunTask(ScheduledTask& task) {
  if (!task.pending.load()) {
    return;
  }
  if (!accepting()) {
    Cancel(task);
    return;
  }
  // Only the owner clears pending; publish the transition to handle queries.
  task.pending.store(false, std::memory_order_release);
  task.deadline = Timestamp::Zero();
  const auto dispatch = std::exchange(task.dispatch, nullptr);
  struct ReleaseCapture {
    ScheduledTask* task;
    void (*dispatch)(ScheduledTask*, TaskAction);
    ~ReleaseCapture() { dispatch(task, TaskAction::kDestroy); }
  } release{&task, dispatch};
  dispatch(&task, TaskAction::kRun);
}

bool TaskScheduler::Before(const std::shared_ptr<ScheduledTask>& a,
                           const std::shared_ptr<ScheduledTask>& b) {
  return a->deadline < b->deadline ||
         (a->deadline == b->deadline && a->sequence < b->sequence);
}

void TaskScheduler::Swap(size_t a, size_t b) {
  std::swap(heap_[a], heap_[b]);
  heap_[a]->heap_index = a;
  heap_[b]->heap_index = b;
}

void TaskScheduler::Up(size_t index) {
  while (index != 0) {
    const size_t parent = (index - 1) / 2;
    if (!Before(heap_[index], heap_[parent])) {
      break;
    }
    Swap(index, parent);
    index = parent;
  }
}

void TaskScheduler::Down(size_t index) {
  while (index * 2 + 1 < heap_.size()) {
    size_t child = index * 2 + 1;
    if (child + 1 < heap_.size() && Before(heap_[child + 1], heap_[child])) {
      ++child;
    }
    if (!Before(heap_[child], heap_[index])) {
      break;
    }
    Swap(child, index);
    index = child;
  }
}

void TaskScheduler::AdjustHeap(size_t index) {
  // Only this slot changed. If it precedes its parent, its subtree order is
  // already valid; otherwise only the downward relation can need repair.
  if (index && Before(heap_[index], heap_[(index - 1) / 2])) {
    Up(index);
  } else {
    Down(index);
  }
}

void TaskScheduler::Insert(std::shared_ptr<ScheduledTask> task) {
  const size_t index = heap_.size();
  task->heap_index = index;
  latest_deadline_ = std::max(latest_deadline_, task->deadline);
  heap_.push_back(std::move(task));
  Up(index);
}

std::shared_ptr<ScheduledTask> TaskScheduler::Remove(size_t index) {
  // Transfer ownership instead of incrementing the control block both here
  // and in TakeReady. The local reference keeps detached tasks alive while the
  // heap is repaired and becomes the ready/deferred queue's reference.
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
  // violate order in either direction, so use AdjustHeap rather than only Down.
  if (index < heap_.size()) {
    AdjustHeap(index);
  }
  return removed;
}
}  // namespace internal
}  // namespace base
