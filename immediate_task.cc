#include "base/immediate_task.h"

namespace base {
namespace internal {

void ImmediateTaskQueue::Grow(uint64_t sequence,
                             const bool* run_allowed,
                             OnceCallback&& callback,
                             bool track_pending) {
  auto state = track_pending ? std::make_shared<ImmediateTaskState>() : nullptr;
  if (state) {
    state->pending_sequence.store(sequence, std::memory_order_relaxed);
  }
  entries_.emplace_back(sequence, run_allowed, std::move(callback),
                        std::move(state));
  if (size_ == 0) {
    first_ = &entries_.front();
  }
  ++size_;
}

}  // namespace internal
}  // namespace base
