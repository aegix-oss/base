#include "base/scheduled_task.h"

#include <new>

#include "base/check.h"

namespace base {
namespace {
// Class selection is independent of the calling thread: a block allocated by
// a producer may be returned on the owner, or after the owner has gone away.
int TaskSizeClass(size_t size, size_t alignment) {
  if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__ || size > 1024) {
    return -1;
  }
  return size <= 64    ? 0
         : size <= 128 ? 1
         : size <= 256 ? 2
         : size <= 512 ? 3
                       : 4;
}

void DeleteTaskBlock(void* block, size_t alignment) {
  if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    ::operator delete(block, std::align_val_t(alignment));
  } else {
    ::operator delete(block);
  }
}
}  // namespace

TaskAllocationCache::~TaskAllocationCache() {
  for (auto* head : free_) {
    while (head) {
      auto* block = head;
      head = block->next;
      ::operator delete(block);
    }
  }
}

void* TaskAllocationCache::Allocate(size_t size, size_t alignment) {
  const int index = TaskSizeClass(size, alignment);
  const size_t allocation_size = index < 0 ? size : size_t{64} << index;
  if (index >= 0 && std::this_thread::get_id() == owner_ && caching_) {
    if (auto* block = free_[index]) {
      free_[index] = block->next;
      cached_bytes_ -= allocation_size;
      return block;
    }
  }
  void* block =
      alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__
          ? ::operator new(allocation_size, std::align_val_t(alignment))
          : ::operator new(allocation_size);
  // Retain only after allocation succeeds. The posting scheduler owns a
  // reference throughout Allocate, including an allocation-failure unwind.
  references_.fetch_add(1, std::memory_order_relaxed);
  return block;
}

void TaskAllocationCache::Deallocate(void* block,
                                     size_t size,
                                     size_t alignment) {
  const int index = TaskSizeClass(size, alignment);
  if (index >= 0 && std::this_thread::get_id() == owner_ && caching_) {
    constexpr size_t max_cached_bytes = 1024 * 1024;
    const size_t allocation_size = size_t{64} << index;
    if (cached_bytes_ + allocation_size <= max_cached_bytes) {
      free_[index] = new (block) FreeBlock{free_[index]};
      cached_bytes_ += allocation_size;
      return;
    }
  }
  DeleteTaskBlock(block, alignment);
  // Last operation: Release can destroy this cache and its retained blocks.
  Release();
}

void TaskAllocationCache::StopCaching() {
  BASE_CHECK(std::this_thread::get_id() == owner_);
  caching_ = false;
  for (auto& head : free_) {
    while (head) {
      auto* block = head;
      head = block->next;
      ::operator delete(block);
      Release();
    }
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

}  // namespace base
