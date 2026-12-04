#include "base/buffer_pool.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <random>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <crtdbg.h>
#include <windows.h>
#endif

#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << "\n"; \
      std::abort();                                \
    }                                              \
  } while (0)

// Failure injection belongs to the test, not the allocator's production path.
static absl::optional<size_t> arrays_before_failure;
void* operator new[](size_t size, const std::nothrow_t&) noexcept {
  if (arrays_before_failure) {
    if (*arrays_before_failure == 0) {
      return nullptr;
    }
    --*arrays_before_failure;
  }
  return ::operator new[](size);
}

namespace base {
class BufferPoolTestPeer {
 public:
  // Inspect invariants only in tests; production maintains no usage statistics.
  static size_t UsedBytes(const BufferPool& pool) {
    size_t bytes = 0;
    for (auto* block = pool.blocks_; block; block = block->next) {
      bytes += block->used_bytes;
    }
    return bytes;
  }
  static size_t LiveAllocations(const BufferPool& pool) {
    size_t count = 0;
    for (auto* block = pool.blocks_; block; block = block->next) {
      count += block->live_allocations;
    }
    return count;
  }
};
}  // namespace base

using base::BufferPool;
using Peer = base::BufferPoolTestPeer;
using State = BufferPool::UpdateState;
using Parameter = BufferPool::ParameterStatus;

void TestPackingAndRelease() {
  BufferPool pool(1, 262144);
  std::vector<BufferPool::Allocation> frames;
  size_t total = 0;
  for (size_t size : {20870, 22000, 70000, 23000, 21000}) {
    auto frame = pool.Acquire(size);
    CHECK(frame);
    if (!frames.empty()) {
      CHECK(frame.data == frames[0].data + total);
    }
    std::memset(frame.data, static_cast<int>(frames.size() + 1), size);
    total += size;
    frames.push_back(std::move(frame));
  }
  CHECK(total == 156870 && pool.block_count() == 1);
  pool.Release(std::move(frames[1]));
  CHECK(Peer::UsedBytes(pool) == total && Peer::LiveAllocations(pool) == 4);
  auto next = pool.Acquire(100);
  CHECK(next.data == frames[0].data + total);
  char* first = frames[0].data;
  for (size_t i : {4, 0, 3, 2}) {
    CHECK(frames[i].data[0] == i + 1);
    pool.Release(std::move(frames[i]));
  }
  CHECK(Peer::UsedBytes(pool) == total + 100);
  pool.Release(std::move(next));
  CHECK(Peer::UsedBytes(pool) == 0);
  auto again = pool.Acquire(262144);
  CHECK(again.data == first);
  auto extra = pool.Acquire(1);
  CHECK(pool.block_count() == 2 && pool.min_block_count() == 1);
  pool.Release(std::move(again));
  pool.Release(std::move(extra));
  CHECK(pool.block_count() == 2);
}

void TestGrowthAndOptional() {
  BufferPool pool(5, 24 * 1024);
  auto a = pool.Acquire(24 * 1024);
  auto b = pool.Acquire(24 * 1024);
  char* original = a.data;
  std::memset(a.data, 0x5a, a.size);
  auto update = pool.Update(6, 48 * 1024);
  CHECK(update.state == State::kPending);
  CHECK(pool.block_count() == 6 && pool.pending_growth_blocks() == 2);
  CHECK(a.data == original && a.data[0] == 0x5a);
  CHECK(pool.Update().state == State::kNoChange);
  auto c = pool.Acquire(48 * 1024);
  CHECK(c && c.data != original);
  pool.Release(std::move(a));
  pool.Release(std::move(b));
  CHECK(pool.Maintain(1) == State::kPending);
  CHECK(pool.Maintain(1) == State::kComplete);
  pool.Release(std::move(c));
  CHECK(pool.Update(4, 96 * 1024).count == Parameter::kIgnored);
  CHECK(pool.block_capacity() == 96 * 1024);
  update = pool.Update(7, 12 * 1024);
  CHECK(update.capacity == Parameter::kIgnored &&
        update.count == Parameter::kAccepted);
  CHECK(pool.block_count() == 7);
  CHECK(pool.Update(4, 12 * 1024).state == State::kNoChange);
  CHECK(pool.Update(absl::nullopt, 0).state == State::kNoChange);
  CHECK(pool.Update(7).state == State::kComplete);
}

void TestFailuresAndOversize() {
  arrays_before_failure = 2;
  BufferPool partial(5, 24);
  CHECK(partial.valid() && partial.block_count() == 2 &&
        partial.min_block_count() == 5);
  arrays_before_failure = absl::nullopt;
  CHECK(partial.Maintain(4) == State::kComplete);

  BufferPool pool(0, 128);
  auto a = pool.Acquire(100);
  char* old = a.data;
  arrays_before_failure = 0;
  CHECK(!pool.Acquire(50) && pool.block_count() == 1);
  auto tail = pool.Acquire(28);
  CHECK(tail.data == old + 100);
  CHECK(pool.Update(3, 256).state == State::kAllocationFailed);
  CHECK(pool.min_block_count() == 3 && pool.block_capacity() == 256);
  pool.Release(std::move(a));
  pool.Release(std::move(tail));
  CHECK(pool.Maintain(4) == State::kAllocationFailed);
  arrays_before_failure = absl::nullopt;
  CHECK(pool.Maintain(4) == State::kComplete && pool.block_count() == 3);
  auto ordinary = pool.Acquire(10);
  auto huge = pool.Acquire(1000);
  auto following = pool.Acquire(10);
  CHECK(following.data == ordinary.data + 10);
  CHECK(pool.block_count() == 3);
  pool.Release(std::move(huge));
  CHECK(Peer::LiveAllocations(pool) == 2);
  pool.Release(std::move(ordinary));
  pool.Release(std::move(following));
  CHECK(Peer::UsedBytes(pool) == 0);
  BufferPool invalid(5, 0);
  CHECK(!invalid.valid() && !invalid.Acquire(1));
}

void TestMixedLifetimes() {
  BufferPool pool(5, 2400);
  std::mt19937 random(12345);
  struct Frame {
    BufferPool::Allocation allocation;
    unsigned char value;
  };
  std::vector<Frame> frames;
  for (size_t i = 0; i < 1500; ++i) {
    if (!frames.empty() && (frames.size() >= 50 || random() % 3 == 0)) {
      const size_t index = random() % frames.size();
      pool.Release(std::move(frames[index].allocation));
      frames.erase(frames.begin() + index);
    } else {
      const size_t size = 1 + random() % 3000;
      auto allocation = pool.Acquire(size);
      CHECK(allocation);
      unsigned char value = static_cast<unsigned char>(i);
      std::memset(allocation.data, value, size);
      frames.push_back({std::move(allocation), value});
    }
    if (i == 400) {
      pool.Update(absl::nullopt, 4800);
    }
    if (i == 800) {
      pool.Update(absl::nullopt, 9600);
    }
    pool.Maintain(2);
    for (const auto& frame : frames) {
      for (size_t j = 0; j < frame.allocation.size; ++j) {
        CHECK(static_cast<unsigned char>(frame.allocation.data[j]) ==
              frame.value);
      }
    }
    CHECK(Peer::LiveAllocations(pool) == frames.size());
  }
  for (auto& frame : frames) {
    pool.Release(std::move(frame.allocation));
  }
  CHECK(pool.Maintain(10000) == State::kComplete);
  CHECK(Peer::UsedBytes(pool) == 0 && Peer::LiveAllocations(pool) == 0);
}

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--wrong-thread") {
#ifndef NDEBUG
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    BufferPool pool(1, 64);
    std::thread wrong_owner([&] {
      auto loan = pool.Acquire(1);
      pool.Release(std::move(loan));
    });
    wrong_owner.join();
    return 0;  // A Debug build must terminate before this point.
#else
    return 77;  // Thread checks are a Debug diagnostic, not synchronization.
#endif
  }
  TestPackingAndRelease();
  TestGrowthAndOptional();
  TestFailuresAndOversize();
  TestMixedLifetimes();
  std::cout << "Video frame buffer pool tests passed\n";
}
