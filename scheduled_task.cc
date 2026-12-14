#include "base/scheduled_task.h"

#include <new>

#include "base/check.h"

namespace base {
namespace {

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

void* TaskAllocationCache::AllocateUncached(size_t size, size_t alignment) {
  void* block = alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__
                    ? ::operator new(size, std::align_val_t(alignment))
                    : ::operator new(size);
  // Retain only after allocation succeeds; the scheduler owns a reference
  // throughout Allocate, including an allocation-failure unwind.
  references_.fetch_add(1, std::memory_order_relaxed);
  return block;
}

void TaskAllocationCache::DeallocateUncached(void* block, size_t alignment) {
  DeleteTaskBlock(block, alignment);
  // Release may destroy this cache; do not access it afterwards.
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
