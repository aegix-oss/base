#pragma once
#include <cstddef>
#include <new>

namespace corral::detail {
// Bounded frame recycling; no live coroutine/capture is retained.
// A raw block can be returned on another thread. Cache it there, with no link
// to the allocating thread or to any Executor's lifetime.
// A single TLS pointer load avoids the repeated
// destructor-registration guard and retirement check on the warm path.
#if defined(__APPLE__) || defined(__ANDROID__) || \
    (defined(__linux__) && defined(__arm__))
inline constexpr bool cacheFramePointer = true;
#else
inline constexpr bool cacheFramePointer = false;
#endif
class FrameCache;
inline thread_local FrameCache* activeFrameCache = nullptr;
inline thread_local bool frameCacheRetired = false;
class FrameCache {
  static constexpr std::size_t MinBlockSize = 64;
  static constexpr std::size_t ClassCount = 6;
  static constexpr std::size_t MaxBlockSize = 2048;
  static constexpr unsigned BlocksPerClass = 16;
  // At most 16 * (64 + 128 + ... + 2048) = 63 KiB per thread.
  struct Block {
    Block* next;
  };
  Block* free_[ClassCount]{};
  unsigned count_[ClassCount]{};

 public:
  ~FrameCache() {
    if constexpr (cacheFramePointer) {
      activeFrameCache = nullptr;
    }
    frameCacheRetired = true;
    for (auto* head : free_) {
      while (head) {
        auto* block = head;
        head = head->next;
        ::operator delete(block);
      }
    }
  }
  static int sizeClass(std::size_t size) {
    if (size > MaxBlockSize) {
      return -1;
    }
    return size <= 64     ? 0
           : size <= 128  ? 1
           : size <= 256  ? 2
           : size <= 512  ? 3
           : size <= 1024 ? 4
                          : 5;
  }
  static FrameCache* current() {
    if constexpr (cacheFramePointer) {
      if (activeFrameCache) {
        return activeFrameCache;
      }
    }
    // A TLS Task constructed before this cache can be destroyed after it.
    // Keep the trivial flag alive and fall back to direct deletion then.
    if (frameCacheRetired) {
      return nullptr;
    }
    thread_local FrameCache cache;
    if constexpr (cacheFramePointer) {
      activeFrameCache = &cache;
    }
    return &cache;
  }
  static void* allocate(std::size_t size) {
    const auto index = sizeClass(size);
    if (index < 0) {
      return ::operator new(size);
    }
    auto* cache = current();
    if (cache && cache->free_[index]) {
      auto* block = cache->free_[index];
      cache->free_[index] = block->next;
      --cache->count_[index];
      return block;
    }
    return ::operator new(MinBlockSize << index);
  }
  static void deallocate(void* ptr, std::size_t size) noexcept {
    const auto index = sizeClass(size);
    auto* cache = index < 0 ? nullptr : current();
    if (cache && cache->count_[index] < BlocksPerClass) {
      cache->free_[index] = new (ptr) Block{cache->free_[index]};
      ++cache->count_[index];
    } else {
      ::operator delete(ptr);
    }
  }
};
}  // namespace corral::detail
