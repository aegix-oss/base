#include "base/executor.h"

#if BASE_ENABLE_COROUTINES
namespace coro = base::coro;
#endif

// Usage: base_timer_benchmark callback|coroutine timers period_us duration_ms
// period_us=0 keeps all workload timers idle. Timed workloads warm up for
// approximately 250ms, then execute an identical fixed number of expirations.
// CPU percent is process user+kernel time / wall time (100% = one logical CPU).
// Windows CPU time can be coarse; cycles are an independent diagnostic, not a
// conversion to elapsed time. Other platforms report zero for cycle counters.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace {
uint64_t ProcessCpuCycles() {
#if defined(_WIN32)
  ULONG64 cycles = 0;
  if (!QueryProcessCycleTime(GetCurrentProcess(), &cycles)) {
    throw std::runtime_error("QueryProcessCycleTime failed");
  }
  return cycles;
#else
  return 0;
#endif
}

double ProcessCpuMs() {
#if defined(_WIN32)
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel,
                       &user)) {
    throw std::runtime_error("GetProcessTimes failed");
  }
  const auto ticks = [](FILETIME value) {
    return (uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
  };
  return double(ticks(kernel) + ticks(user)) / 10000.0;
#else
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    throw std::runtime_error("getrusage failed");
  }
  return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
#endif
}

void Check(base::Status status) {
  if (!status.ok()) {
    throw std::runtime_error(status.ToString());
  }
}

class TimerBenchmark {
 public:
  TimerBenchmark(bool coroutine,
                 size_t count,
                 int64_t period_us,
                 int64_t duration_ms)
      : coroutine_(coroutine),
        slots_(count),
        period_us_(period_us),
        duration_ms_(duration_ms),
        warm_pending_(count),
        measured_pending_(count) {}

  void Run() {
    executor_.Post([this] {
      loop_ = &executor_.event_loop();
      if (!coroutine_) {
        for (size_t i = 0; i < slots_.size(); ++i) {
          auto timer = loop_->CreateTimer([this, i] {
            if (OnFire(i)) {
              Check(slots_[i].timer->SetDeadline(slots_[i].next));
            }
          });
          if (!timer.ok()) {
            throw std::runtime_error(timer.status().ToString());
          }
          slots_[i].timer = std::move(*timer);
          Check(slots_[i].timer->SetDeadline(base::Timestamp::Infinite()));
        }
        StartWarmup();
      }
    });
#if BASE_ENABLE_COROUTINES
    if (coroutine_) {
      for (size_t i = 0; i < slots_.size(); ++i) {
        executor_.Spawn(&TimerBenchmark::RunTimer, this, i);
      }
    }
#endif
    executor_.Start(true);
    const uint64_t expected = period_us_ ? Iterations() * slots_.size() : 0;
    const uint64_t expected_checksum =
        period_us_ ? Iterations() * slots_.size() * (slots_.size() + 1) / 2 : 0;
    if (phase_ != Phase::kDone || fires_ != expected ||
        checksum_ != expected_checksum) {
      throw std::runtime_error("timer workload did not complete exactly");
    }
    std::cout << std::fixed << std::setprecision(6)
              << "{\"coroutines_enabled\":" << BASE_ENABLE_COROUTINES
              << ",\"mode\":\"" << (coroutine_ ? "coroutine" : "callback")
              << "\",\"timers\":" << slots_.size()
              << ",\"period_us\":" << period_us_
              << ",\"target_ms\":" << duration_ms_
              << ",\"wall_ms\":" << wall_ms_ << ",\"cpu_ms\":" << cpu_ms_
              << ",\"cpu_cycles\":" << cpu_cycles_ << ",\"cycles_per_fire\":"
              << (fires_ ? double(cpu_cycles_) / fires_ : 0)
              << ",\"cpu_percent\":" << cpu_ms_ / wall_ms_ * 100.0
              << ",\"fires\":" << fires_ << ",\"expected_fires\":" << expected
              << ",\"fires_per_second\":" << fires_ * 1000.0 / wall_ms_
              << ",\"cpu_us_per_fire\":"
              << (fires_ ? cpu_ms_ * 1000.0 / fires_ : 0)
              << ",\"checksum\":" << checksum_ << "}\n";
  }

 private:
  struct Slot {
    std::unique_ptr<base::Timer> timer;
    base::Timestamp next;
    uint64_t remaining = 0;
  };
  enum class Phase { kWarmup, kMeasured, kDone };

  uint64_t Iterations() const {
    return uint64_t((duration_ms_ * 1000 + period_us_ - 1) / period_us_);
  }

  void ArmAll(uint64_t iterations) {
    const auto start = loop_->clock().Now();
    for (size_t i = 0; i < slots_.size(); ++i) {
      auto& slot = slots_[i];
      slot.remaining = iterations;
      // Spread timers uniformly across a period instead of making every timer
      // share one deadline. Both modes use the same absolute cadence.
      slot.next = start + base::TimeDelta::FromMicroseconds(
                              period_us_ + period_us_ * i / slots_.size());
      Check(slot.timer->SetDeadline(slot.next));
    }
  }

  void StartWarmup() {
    if (period_us_) {
      ArmAll(uint64_t(std::max<int64_t>(1, 250000 / period_us_)));
      return;
    }
    auto controller = loop_->CreateTimer([this] {
      if (phase_ == Phase::kWarmup) {
        BeginMeasurement();
        Check(controller_->SetDeadline(
            loop_->clock().Now() +
            base::TimeDelta::FromMilliseconds(duration_ms_)));
      } else {
        FinishMeasurement();
        // Cancellation/draining and frame destruction are outside the timed
        // idle interval. Coroutine roots return when they receive Cancelled.
        for (auto& slot : slots_) {
          slot.timer->Cancel();
        }
      }
    });
    if (!controller.ok()) {
      throw std::runtime_error(controller.status().ToString());
    }
    controller_ = std::move(*controller);
    Check(controller_->SetDeadline(loop_->clock().Now() +
                                   base::TimeDelta::FromMilliseconds(250)));
  }

  void BeginMeasurement() {
    phase_ = Phase::kMeasured;
    cpu_start_ = ProcessCpuMs();
    cycles_start_ = ProcessCpuCycles();
    wall_start_ = std::chrono::steady_clock::now();
    if (period_us_) {
      ArmAll(Iterations());
    }
  }

  void FinishMeasurement() {
    cpu_cycles_ = ProcessCpuCycles() - cycles_start_;
    cpu_ms_ = ProcessCpuMs() - cpu_start_;
    wall_ms_ = std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - wall_start_)
                   .count();
    phase_ = Phase::kDone;
    executor_.Stop();
  }

  bool OnFire(size_t index) {
    auto& slot = slots_[index];
    if (phase_ == Phase::kMeasured) {
      ++fires_;
      checksum_ += index + 1;
    }
    if (--slot.remaining) {
      slot.next = slot.next + base::TimeDelta::FromMicroseconds(period_us_);
      return true;
    }
    if (phase_ == Phase::kWarmup) {
      slot.next = base::Timestamp::Infinite();
      if (--warm_pending_ == 0) {
        BeginMeasurement();
      }
      return true;
    }
    if (--measured_pending_ == 0) {
      FinishMeasurement();
    }
    return false;
  }

#if BASE_ENABLE_COROUTINES
  coro::Task<void> RunTimer(size_t index) {
    auto& slot = slots_[index];
    auto timer = loop_->CreateTimer();
    if (!timer.ok()) {
      throw std::runtime_error(timer.status().ToString());
    }
    slot.timer = std::move(*timer);
    Check(slot.timer->SetDeadline(base::Timestamp::Infinite()));
    if (++ready_ == slots_.size()) {
      StartWarmup();
    }
    for (;;) {
      auto status = co_await slot.timer->async_wait();
      if (phase_ == Phase::kDone && base::IsCancelled(status)) {
        co_return;
      }
      Check(std::move(status));
      if (!OnFire(index)) {
        co_return;
      }
      Check(slot.timer->SetDeadline(slot.next));
    }
  }
#endif

  base::Executor executor_;
  base::EventLoop* loop_ = nullptr;
  bool coroutine_;
  std::vector<Slot> slots_;
  int64_t period_us_;
  int64_t duration_ms_;
  size_t warm_pending_;
  size_t measured_pending_;
  size_t ready_ = 0;
  Phase phase_ = Phase::kWarmup;
  std::unique_ptr<base::Timer> controller_;
  uint64_t fires_ = 0;
  uint64_t checksum_ = 0;
  uint64_t cycles_start_ = 0, cpu_cycles_ = 0;
  double cpu_start_ = 0, cpu_ms_ = 0, wall_ms_ = 0;
  std::chrono::steady_clock::time_point wall_start_;
};
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc != 5) {
      throw std::invalid_argument(
          "usage: base_timer_benchmark callback|coroutine timers period_us "
          "duration_ms; period_us=0 means idle");
    }
    const std::string mode = argv[1];
    const auto count = std::stoll(argv[2]);
    const auto period = std::stoll(argv[3]);
    const auto duration = std::stoll(argv[4]);
    if ((mode != "callback" && mode != "coroutine") || count < 1 ||
        count > 4096 || period < 0 || period > 1000000 || duration < 10 ||
        duration > 60000) {
      throw std::invalid_argument("invalid benchmark arguments");
    }
#if !BASE_ENABLE_COROUTINES
    if (mode == "coroutine") {
      throw std::invalid_argument("coroutine support disabled");
    }
#endif
    TimerBenchmark(mode == "coroutine", size_t(count), period, duration).Run();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
