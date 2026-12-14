#ifndef BASE_BENCHMARKS_IO_COMPARE_WORKLOAD_H_
#define BASE_BENCHMARKS_IO_COMPARE_WORKLOAD_H_

#include "common.h"
#include <memory>
#include <semaphore>

namespace io_compare {

// Shared work and verification, statically bound to each library's real APIs.
// Coroutine I/O awaits the native awaiter directly, without per-I/O wrapper Tasks.
template <class Adapter>
class Workload {
 public:
  using Task = typename Adapter::template Task<void>;

  template <class... Args>
  explicit Workload(const Options& options, Args... args)
      : options_(options), record_(options), adapter_(args...) {}

  void Run() {
    const auto cpu = PinThread(options_.test == "post_external" ? 0 : 1);
    std::cout << "TARGET_CPU " << cpu << std::endl;
    if (options_.test == "post_external") {
      RunExternal();
    } else if (options_.coroutine) {
      adapter_.RunCoroutine([this]() -> Task {
        co_await adapter_.WithCleanup([this]() -> Task { co_await Coroutine(); });
        adapter_.Stop();
      });
    } else {
      adapter_.Run([this] { StartCallback(); });
    }
    record_.Print(Adapter::Name(), Adapter::Version());
  }

 private:
  void RunExternal() {
    adapter_.StartWorker();
    // Worker writes must not share a cache line with the producer's hot stack.
    // Allocate before measurement; keep the same batch and semaphore protocol.
#if defined(__APPLE__) && defined(__aarch64__)
    constexpr size_t kCompletionAlignment = 128;
#else
    constexpr size_t kCompletionAlignment = 64;
#endif
    struct alignas(kCompletionAlignment) Completion {
      std::binary_semaphore semaphore{0};
      size_t remaining = 0;
    };
    auto completion = std::make_unique<Completion>();
    auto& complete = completion->semaphore;
    auto& remaining = completion->remaining;
    record_.Start();
    do {
      remaining = 4096;
      for (size_t i = 0; i < 4096; ++i) {
        if (options_.coroutine) {
          adapter_.Spawn([&]() -> Task {
            if (--remaining == 0) complete.release();
            co_return;
          });
        } else {
          adapter_.Post([&] { if (--remaining == 0) complete.release(); });
        }
      }
      complete.acquire();
    } while (record_.Tick(4096));
    adapter_.Stop();
    adapter_.Join();
  }

  void StartCallback() {
    if (options_.test == "post_internal") {
      record_.Start();
      PostNext();
    } else if (options_.test == "timer" || options_.test == "delay") {
      record_.Start();
      next_ = Clock::now() + std::chrono::milliseconds(options_.period_ms);
      ArmTick();
    } else if (options_.test.starts_with("udp_")) {
      StartNetwork<true>();
    } else if (options_.test.starts_with("tcp_")) {
      StartNetwork<false>();
    } else {
      throw std::runtime_error("unknown case");
    }
  }

  void PostNext() {
    adapter_.Post([this] {
      if (++operations_ % 256 == 0 && !record_.Tick(256)) {
        adapter_.Stop();
      } else {
        PostNext();
      }
    });
  }

  void ArmTick() {
    if (options_.test == "delay") {
      if constexpr (Adapter::kDelayedPost) {
        adapter_.Delay(options_.period_ms, [this] { OnTick(); });
      } else {
        throw std::runtime_error("direct delayed post is not available");
      }
    } else {
      adapter_.WaitUntil(next_, [this] { OnTick(); });
    }
  }

  void OnTick() {
    if (!record_.Tick(1, 0, 0, &next_)) {
      adapter_.Stop();
      return;
    }
    next_ = (options_.test == "delay" ? Clock::now() : next_) +
            std::chrono::milliseconds(options_.period_ms);
    ArmTick();
  }

  Task Coroutine() {
    if (options_.test == "post_internal") {
      record_.Start();
      do {
        for (int i = 0; i < 256; ++i) co_await adapter_.Yield();
      } while (record_.Tick(256));
    } else if (options_.test == "timer" || options_.test == "delay") {
      record_.Start();
      next_ = Clock::now() + std::chrono::milliseconds(options_.period_ms);
      do {
        if (options_.test == "delay") {
          if constexpr (Adapter::kDelayedPost) {
            co_await adapter_.AsyncDelay(options_.period_ms);
          } else {
            throw std::runtime_error("direct delayed post is not available");
          }
        } else {
          if constexpr (Adapter::kDelayedPost) {
            auto status = co_await adapter_.AsyncTimer(next_);
            Require(status.ok(), "timer wait failed");
          } else {
            co_await adapter_.AsyncTimer(next_);
          }
        }
        if (!record_.Tick(1, 0, 0, &next_)) break;
        next_ = (options_.test == "delay" ? Clock::now() : next_) +
                std::chrono::milliseconds(options_.period_ms);
      } while (true);
    } else if (options_.test.starts_with("udp_")) {
      co_await NetworkCoroutine<true>();
    } else if (options_.test.starts_with("tcp_")) {
      co_await NetworkCoroutine<false>();
    } else {
      throw std::runtime_error("unknown case");
    }
  }

  template <bool Udp>
  void StartNetwork() {
    const bool sender = options_.test.ends_with("_send");
    adapter_.template StartNetwork<Udp>(sender, options_.port, [this, sender] {
      record_.Start();
      if (sender) {
        network_start_ = Clock::now() + 50ms;
        WaitFrame<Udp>();
      } else {
        adapter_.template Receive<Udp>([this](const std::byte* data, size_t size) {
          Consume<Udp>(data, size);
          if (verifier_.bytes() == FrameEnd(options_.Frames())) {
            adapter_.Finish();
            return false;
          }
          return true;
        });
      }
    });
  }

  template <bool Udp>
  void WaitFrame() {
    if (frame_ == options_.Frames()) {
      adapter_.Finish();
      return;
    }
    adapter_.WaitUntil(FrameTime(network_start_, frame_), [this] {
      PrepareFrame();
      SendChunk<Udp>();
    });
  }

  void PrepareFrame() {
    frame_size_ = FrameSize(frame_);
    offset_ = 0;
    Fill(buffer_.data(), frame_size_, FrameEnd(frame_));
  }

  template <bool Udp>
  size_t PrepareChunk() {
    const size_t count = Udp ? std::min<size_t>(1200, frame_size_ - offset_) : frame_size_;
    if constexpr (Udp) {
      Store64(buffer_.data() + offset_, sequence_++);
      Store64(buffer_.data() + offset_ + 8, FrameEnd(frame_) + offset_);
    }
    return count;
  }

  template <bool Udp>
  void SendChunk() {
    const size_t count = PrepareChunk<Udp>();
    adapter_.template Send<Udp>(buffer_.data() + offset_, count, [this, count](size_t sent) {
      Require(sent == count, "incomplete asynchronous send");
      offset_ += count;
      record_.Tick(1, count, offset_ == frame_size_ ? 1 : 0);
      if (offset_ == frame_size_) {
        ++frame_;
        WaitFrame<Udp>();
      } else {
        SendChunk<Udp>();
      }
    });
  }

  template <bool Udp>
  void Consume(const std::byte* data, size_t size) {
    Require(size > 0, "stream ended before the expected payload");
    const auto before = verifier_.frames();
    verifier_.Consume(data, size, Udp);
    Require(verifier_.bytes() <= FrameEnd(options_.Frames()), "extra network data");
    record_.Tick(1, size, verifier_.frames() - before);
  }

  template <bool Udp>
  Task NetworkCoroutine() {
    const bool sender = options_.test.ends_with("_send");
    co_await adapter_.template OpenNetwork<Udp>(sender, options_.port);
    record_.Start();
    if (sender) {
      network_start_ = Clock::now() + 50ms;
      for (frame_ = 0; frame_ < options_.Frames(); ++frame_) {
        if constexpr (Adapter::kDelayedPost) {
          auto status = co_await adapter_.AsyncTimer(FrameTime(network_start_, frame_));
          Require(status.ok(), "frame pacing wait failed");
        } else {
          co_await adapter_.AsyncTimer(FrameTime(network_start_, frame_));
        }
        PrepareFrame();
        while (offset_ < frame_size_) {
          const size_t count = PrepareChunk<Udp>();
          auto result = co_await adapter_.template AsyncSend<Udp>(buffer_.data() + offset_, count);
          Require(adapter_.Sent(result) == count, "incomplete coroutine send");
          offset_ += count;
          record_.Tick(1, count, offset_ == frame_size_ ? 1 : 0);
        }
      }
    } else {
      while (verifier_.bytes() != FrameEnd(options_.Frames())) {
        auto result = co_await adapter_.template AsyncReceive<Udp>();
        adapter_.template Received<Udp>(result, [this](const std::byte* data, size_t size) {
          Consume<Udp>(data, size);
        });
      }
    }
  }

  Options options_;
  Recorder record_;
  Adapter adapter_;
  Time next_, network_start_;
  uint64_t operations_ = 0, frame_ = 0, sequence_ = 0;
  size_t frame_size_ = 0, offset_ = 0;
  std::array<std::byte, 20834> buffer_;
  Verifier verifier_;
};

}  // namespace io_compare

#endif  // BASE_BENCHMARKS_IO_COMPARE_WORKLOAD_H_
