#include "base/clock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

#if defined(__linux__) || defined(__ANDROID__)
#include <time.h>
#endif

#include "absl/log/absl_check.h"

namespace base {
namespace {

std::atomic<int64_t> offset_microseconds{0};

int64_t CurrentMicroseconds() {
#if defined(__linux__) || defined(__ANDROID__)
  timespec value;
  ABSL_CHECK_EQ(clock_gettime(CLOCK_MONOTONIC, &value), 0);
  ABSL_CHECK_GE(value.tv_sec, 0);
  ABSL_CHECK_LE(value.tv_sec, (INT64_MAX - 999999) / 1000000);
  return static_cast<int64_t>(value.tv_sec) * 1000000 + value.tv_nsec / 1000;
#else
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
#endif
}

}  // namespace

Clock* Clock::Get() {
  static Clock clock;
  return &clock;
}

Timestamp Clock::Now() const {
  const int64_t now = CurrentMicroseconds();
  const int64_t offset = offset_microseconds.load(std::memory_order_acquire);
  ABSL_CHECK_GE(now, 0);
  ABSL_CHECK_LT(now, INT64_MAX - std::max(int64_t{0}, offset));
  return Timestamp::FromMicroseconds(std::max(int64_t{1}, now + offset));
}

void SyncClock(int64_t time_base_microseconds) {
  ABSL_CHECK_GE(time_base_microseconds, 0);
  ABSL_CHECK_LT(time_base_microseconds, INT64_MAX);
  const int64_t now = CurrentMicroseconds();
  ABSL_CHECK_GE(now, 0);
  offset_microseconds.store(time_base_microseconds - now,
                            std::memory_order_release);
}

}  // namespace base
