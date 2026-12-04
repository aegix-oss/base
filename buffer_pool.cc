#include "base/buffer_pool.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

#include "absl/log/absl_check.h"
#include "absl/log/absl_log.h"

namespace base {
namespace {
bool ValidCapacity(size_t size) {
  return size != 0 && size <= static_cast<size_t>(PTRDIFF_MAX);
}
}  // namespace

BufferPool::BufferPool(size_t count, size_t capacity)
    : owner_thread_(std::this_thread::get_id()) {
  min_block_count_ = count;
  if (!ValidCapacity(capacity)) {
    return;
  }
  block_capacity_ = capacity;
  Maintain(count);
}

BufferPool::~BufferPool() {
  CheckThread();
  while (blocks_) {
    ABSL_DCHECK(blocks_->live_allocations == 0);
    DeleteBlock(blocks_);
  }
}

auto BufferPool::Update(absl::optional<size_t> count,
                        absl::optional<size_t> capacity) -> UpdateResult {
  CheckThread();
  UpdateResult result;
  if (count) {
    result.count = *count >= std::max(block_count_, min_block_count_)
                       ? ParameterStatus::kAccepted
                       : ParameterStatus::kIgnored;
  }
  if (capacity) {
    result.capacity = ValidCapacity(*capacity) && *capacity >= block_capacity_
                          ? ParameterStatus::kAccepted
                          : ParameterStatus::kIgnored;
  }
  if (result.count != ParameterStatus::kAccepted &&
      result.capacity != ParameterStatus::kAccepted) {
    return result;
  }
  bool failed = false;
  if (result.capacity == ParameterStatus::kAccepted) {
    if (*capacity > block_capacity_) {
      GrowBlockCapacity(*capacity);
    }
    // Only the supplied field triggers work; count is handled independently.
    while (pending_) {
      Block* block = pending_;
      if (!ResizeBlock(block)) {
        failed = true;
        break;
      }
      pending_ = block->idle_next;
      block->idle_next = nullptr;
      MakeIdle(block);
    }
  }
  if (result.count == ParameterStatus::kAccepted) {
    min_block_count_ = *count;
    while (valid() && block_count_ < *count) {
      Block* block = AddBlock(static_cast<size_t>(block_capacity_), false);
      if (!block) {
        failed = true;
        break;
      }
      MakeIdle(block);
    }
  }
  result.state = failed || !valid() ? UpdateState::kAllocationFailed : State();
  return result;
}

auto BufferPool::Acquire(size_t size) -> Allocation {
  CheckThread();
  Allocation result;
  if (!ValidCapacity(size)) {
    return result;
  }
  Block* block = nullptr;
  if (valid()) {
    if (size > block_capacity_) {
      ABSL_LOG(WARNING) << "BufferPool: allocation exceeds block capacity; "
                           "requesting temporary block"
                        << ", requested_bytes=" << size
                        << ", block_capacity_bytes=" << block_capacity_;
      block = AddBlock(size, true);
    } else if (current_ && size <= current_->capacity - current_->used_bytes) {
      block = current_;
    } else {
      if (ready_) {
        block = ready_;
        ready_ = block->idle_next;
        block->idle_next = nullptr;
      } else {
        block = AddBlock(static_cast<size_t>(block_capacity_), false);
      }
      if (block) {
        current_ = block;
      }
    }
  }
  if (!block) {
    return result;
  }
  result.data = block->bytes.get() + block->used_bytes;
  result.size = size;
  result.block = block;
  result.pool = this;
  block->used_bytes += size;
  ++block->live_allocations;
  return result;
}

void BufferPool::Release(Allocation allocation) {
  CheckThread();
  if (!allocation) {
    return;
  }
  ABSL_DCHECK(allocation.pool == this);
  Block* block = allocation.block;
  ABSL_DCHECK(block && block->live_allocations > 0);
  --block->live_allocations;
  allocation.data = nullptr;
  allocation.size = 0;
  allocation.block = nullptr;
  allocation.pool = nullptr;
  if (block->live_allocations) {
    return;
  }
  if (block->temporary) {
    DeleteBlock(block);
    return;
  }
  block->used_bytes = 0;
  if (block != current_) {
    MakeIdle(block);
  }
}

bool BufferPool::NeedsMaintenance() const {
  CheckThread();
  return valid() &&
         (pending_growth_blocks_ != 0 || block_count_ < min_block_count_);
}

auto BufferPool::Maintain(size_t max_blocks) -> UpdateState {
  CheckThread();
  if (!valid()) {
    return UpdateState::kAllocationFailed;
  }
  while (max_blocks && pending_) {
    Block* block = pending_;
    if (!ResizeBlock(block)) {
      return UpdateState::kAllocationFailed;
    }
    pending_ = block->idle_next;
    block->idle_next = nullptr;
    MakeIdle(block);
    --max_blocks;
  }
  while (max_blocks && block_count_ < min_block_count_) {
    Block* block = AddBlock(static_cast<size_t>(block_capacity_), false);
    if (!block) {
      return UpdateState::kAllocationFailed;
    }
    MakeIdle(block);
    --max_blocks;
  }
  return State();
}

void BufferPool::CheckThread() const {
  ABSL_DCHECK(owner_thread_ == std::this_thread::get_id());
}

std::unique_ptr<char[]> BufferPool::AllocateBytes(size_t size) {
  return std::unique_ptr<char[]>(new (std::nothrow) char[size]);
}

auto BufferPool::AddBlock(size_t capacity, bool temporary) -> Block* {
  if (!ValidCapacity(capacity)) {
    return nullptr;
  }
  std::unique_ptr<Block> block(new (std::nothrow) Block);
  if (!block || !(block->bytes = AllocateBytes(capacity))) {
    return nullptr;
  }
  block->capacity = capacity;
  block->temporary = temporary;
  block->next = blocks_;
  if (blocks_) {
    blocks_->prev = block.get();
  }
  blocks_ = block.release();
  if (!temporary) {
    ++block_count_;
  }
  return blocks_;
}

void BufferPool::DeleteBlock(Block* block) {
  if (block->prev) {
    block->prev->next = block->next;
  } else {
    blocks_ = block->next;
  }
  if (block->next) {
    block->next->prev = block->prev;
  }
  if (!block->temporary) {
    --block_count_;
  }
  delete block;
}

void BufferPool::MakeIdle(Block* block) {
  ABSL_DCHECK(!block->temporary && block->live_allocations == 0 &&
              block != current_);
  if (block->capacity < block_capacity_) {
    block->idle_next = pending_;
    pending_ = block;
  } else {
    block->idle_next = ready_;
    ready_ = block;
  }
}

void BufferPool::GrowBlockCapacity(size_t capacity) {
  block_capacity_ = capacity;
  current_ = ready_ = pending_ = nullptr;
  pending_growth_blocks_ = 0;
  for (Block* block = blocks_; block; block = block->next) {
    if (block->temporary) {
      continue;
    }
    block->idle_next = nullptr;
    ++pending_growth_blocks_;
    if (!block->live_allocations) {
      MakeIdle(block);
    }
  }
}

bool BufferPool::ResizeBlock(Block* block) {
  const size_t capacity = static_cast<size_t>(block_capacity_);
  auto bytes = AllocateBytes(capacity);
  if (!bytes) {
    return false;
  }
  block->bytes = std::move(bytes);
  block->capacity = capacity;
  --pending_growth_blocks_;
  return true;
}

auto BufferPool::State() const -> UpdateState {
  return NeedsMaintenance() ? UpdateState::kPending : UpdateState::kComplete;
}

}  // namespace base
