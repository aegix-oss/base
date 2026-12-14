#ifndef BASE_BENCHMARKS_IO_COMPARE_COROUTINE_EXTRA_H_
#define BASE_BENCHMARKS_IO_COMPARE_COROUTINE_EXTRA_H_

#include "common.h"

namespace io_compare {

// Additional coroutine APIs, separate from the I/O executable so adding these
// cases cannot change the already measured network/timer translation unit.
template <class Adapter>
class CoroutineExtra {
 public:
  template <class... Args>
  explicit CoroutineExtra(const Options& options, Args... args)
      // These cases never record deadlines. Reserving an unused timing buffer
      // changes the heap layout of coroutine frames with the sample duration.
      : options_(options), record_(options, /*collect_lateness=*/false),
        adapter_(args...) {}

  void Run() {
    Require(options_.coroutine, "extra cases require coroutine mode");
    std::cout << "TARGET_CPU " << PinThread(1) << std::endl;
    if (options_.test == "spawn_internal") {
      adapter_.Run([this] {
        record_.Start();
        SpawnBatch();
      });
    } else if (options_.test == "await_task") {
      adapter_.RunCoroutine([this]() -> typename Adapter::template Task<void> {
        record_.Start();
        do {
          uint64_t actual = 0;
          const uint64_t first = next_;
          for (unsigned i = 0; i != 256; ++i) {
            actual += co_await Value(next_++);
          }
          Require(actual == 256 * first + 255 * 256 / 2,
                  "nested task returned an incorrect value");
        } while (record_.Tick(256));
        adapter_.Stop();
      });
    } else {
      throw std::runtime_error("unknown extra coroutine case");
    }
    record_.Print(Adapter::Name(), Adapter::Version());
  }

 private:
  typename Adapter::template Task<uint64_t> Value(uint64_t value) {
    co_return value;
  }

  void SpawnBatch() {
    constexpr size_t kBatchSize = 1024;
    remaining_ = kBatchSize;
    for (size_t i = 0; i != kBatchSize; ++i) {
      adapter_.Spawn([this]() -> typename Adapter::template Task<void> {
        if (--remaining_ == 0) {
          if (record_.Tick(kBatchSize)) {
            // Bound call depth even when a framework starts a child inline.
            adapter_.Post([this] { SpawnBatch(); });
          } else {
            adapter_.Stop();
          }
        }
        co_return;
      });
    }
  }

  Options options_;
  Recorder record_;
  Adapter adapter_;
  size_t remaining_ = 0;
  uint64_t next_ = 0;
};

}  // namespace io_compare

#endif  // BASE_BENCHMARKS_IO_COMPARE_COROUTINE_EXTRA_H_
