#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>

#include "absl/log/absl_check.h"

#include "absl/types/optional.h"

namespace base {

// Owner-thread byte pool. Every operation, including queries, handle moves,
// returns and destruction, must run on the thread that constructed the pool.
// Borrowed addresses remain stable during growth. Suballocations are byte
// aligned only; this is not an allocator for arbitrary C++ objects.
// The pool must outlive every allocation. There is no cross-thread return path.
class BufferPool {
  struct Block;

 public:
  struct Allocation {
    // Construct an empty handle; it owns no pool storage.
    Allocation() = default;
    // Transfer the loan without copying bytes; leave other empty.
    Allocation(Allocation&& other) noexcept { *this = std::move(other); }
    // The destination must be empty. Release an existing loan before assigning.
    Allocation& operator=(Allocation&& other) noexcept {
      ABSL_DCHECK(!data);
      if (this != &other) {
        data = std::exchange(other.data, nullptr);
        size = std::exchange(other.size, 0);
        block = std::exchange(other.block, nullptr);
        pool = std::exchange(other.pool, nullptr);
      }
      return *this;
    }
    Allocation(const Allocation&) = delete;
    Allocation& operator=(const Allocation&) = delete;
    // The owner must explicitly Release before destroying a nonempty handle.
    ~Allocation() { ABSL_DCHECK(!data); }
    char* data = nullptr;
    size_t size = 0;
    // True only while this handle holds an outstanding loan.
    explicit operator bool() const { return data != nullptr; }

   private:
    friend class BufferPool;
    Block* block = nullptr;
    BufferPool* pool = nullptr;
  };

  enum class ParameterStatus { kNotProvided, kIgnored, kAccepted };
  enum class UpdateState { kComplete, kPending, kNoChange, kAllocationFailed };
  struct UpdateResult {
    ParameterStatus count = ParameterStatus::kNotProvided;
    ParameterStatus capacity = ParameterStatus::kNotProvided;
    UpdateState state = UpdateState::kNoChange;
  };

  // Bind to the current thread and attempt initial preallocation. Invalid
  // capacity produces an invalid pool; partial allocation is observable below.
  BufferPool(size_t initial_block_count, size_t initial_block_capacity);
  // All loans must already have been returned on the owner thread.
  ~BufferPool();
  BufferPool(const BufferPool&) = delete;
  BufferPool& operator=(const BufferPool&) = delete;

  // Increase count/capacity, preserving borrowed addresses. Fields are accepted
  // independently; occupied old blocks are resized by later Maintain calls.
  UpdateResult Update(absl::optional<size_t> min_block_count = absl::nullopt,
                      absl::optional<size_t> block_capacity = absl::nullopt);
  // Borrow uninitialized bytes. Zero/unsupported sizes or allocation failure
  // return an empty handle. No pointer moves until its loan is released.
  Allocation Acquire(size_t requested_bytes);
  // Return exactly one loan to its original pool; an empty handle is allowed.
  // A block is reusable only after all of its loans have been returned.
  void Release(Allocation allocation);
  // Zero/unsupported initial capacity leaves an invalid, safely destructible
  // pool. Partial preallocation is observable through actual/target counts.
  bool valid() const { return block_capacity_ != 0; }
  // Target capacity for ordinary blocks; oversized loans use temporary blocks.
  size_t block_capacity() const { return block_capacity_; }
  // Number of ordinary blocks, excluding oversized temporary blocks.
  size_t block_count() const { return block_count_; }
  // Target minimum ordinary block count, which may exceed allocation success.
  size_t min_block_count() const { return min_block_count_; }
  // Number of ordinary blocks still awaiting capacity growth.
  size_t pending_growth_blocks() const { return pending_growth_blocks_; }
  // True while block count or capacity growth is incomplete.
  bool NeedsMaintenance() const;
  // Perform at most max_blocks successful allocation/resize operations. The
  // caller schedules this on the owner thread; the pool owns no timer or loop.
  UpdateState Maintain(size_t max_blocks);

 private:
  friend class BufferPoolTestPeer;
  struct Block {
    std::unique_ptr<char[]> bytes;
    size_t capacity = 0;
    size_t used_bytes = 0;
    size_t live_allocations = 0;
    bool temporary = false;
    Block* prev = nullptr;
    Block* next = nullptr;
    Block* idle_next = nullptr;
  };
  void CheckThread() const;
  std::unique_ptr<char[]> AllocateBytes(size_t size);
  Block* AddBlock(size_t capacity, bool temporary);
  void DeleteBlock(Block* block);
  void MakeIdle(Block* block);
  void GrowBlockCapacity(size_t capacity);
  bool ResizeBlock(Block* block);
  UpdateState State() const;

  const std::thread::id owner_thread_;
  size_t block_capacity_ = 0;
  size_t min_block_count_ = 0;
  size_t block_count_ = 0;
  size_t pending_growth_blocks_ = 0;
  Block* blocks_ = nullptr;
  Block* current_ = nullptr;
  Block* ready_ = nullptr;
  Block* pending_ = nullptr;
};

}  // namespace base
