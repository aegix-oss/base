#include "base/tests/test_support.h"

#include <type_traits>

int main() {
  using base::TimeDelta;
  using base::Timestamp;
  static_assert(sizeof(TimeDelta) == 8 && sizeof(Timestamp) == 8,
                "compact time values");
  static_assert(std::is_trivially_copyable<TimeDelta>::value, "value type");
  static_assert((TimeDelta::FromSeconds(2) - TimeDelta::FromMilliseconds(1))
                        .ToMicroseconds() == 1999000,
                "constexpr finite arithmetic");
  REQUIRE(TimeDelta::FromSeconds(INT64_MAX).IsInfinite());
  REQUIRE(TimeDelta::FromMilliseconds(INT64_MIN).IsMinusInfinite());
  REQUIRE(TimeDelta::FromMilliseconds(INT64_MAX / 1000).IsFinite());
  REQUIRE(TimeDelta::FromMilliseconds(INT64_MAX / 1000 + 1).IsInfinite());
  REQUIRE(TimeDelta::FromMilliseconds(INT64_MIN / 1000).IsFinite());
  REQUIRE(TimeDelta::FromMilliseconds(INT64_MIN / 1000 - 1).IsMinusInfinite());
  for (int64_t ns = -10001; ns <= 10001; ++ns) {
    const auto us = TimeDelta::FromNanoseconds(ns).ToMicroseconds();
    REQUIRE(us * 1000 >= ns && (us - 1) * 1000 < ns);
  }
  REQUIRE(TimeDelta::Infinite()
              .SaturatingAdd(TimeDelta::FromSeconds(1))
              .IsInfinite());
  REQUIRE(TimeDelta::FromMicroseconds(INT64_MAX - 1)
              .SaturatingAdd(TimeDelta::FromMicroseconds(1))
              .IsInfinite());
  REQUIRE(TimeDelta::FromMicroseconds(INT64_MIN + 1)
              .SaturatingAdd(TimeDelta::FromMicroseconds(-1))
              .IsMinusInfinite());
  const auto start = Timestamp::FromMicroseconds(100);
  REQUIRE(start.SaturatingAdd(TimeDelta::FromMicroseconds(-101)) ==
          Timestamp::Zero());
  REQUIRE(start.SaturatingAdd(TimeDelta::MinusInfinite()) == Timestamp::Zero());
  REQUIRE(start.SaturatingAdd(TimeDelta::Infinite()).IsInfinite());
  REQUIRE(Timestamp::Infinite()
              .SaturatingAdd(TimeDelta::FromSeconds(1))
              .IsInfinite());
  REQUIRE(Timestamp::FromMicroseconds(INT64_MAX - 10)
              .SaturatingAdd(TimeDelta::FromMicroseconds(10))
              .IsInfinite());
  // Cover signed differences and both small and large valid epochs without
  // accidentally depending on wall time or an implementation's startup epoch.
  uint64_t random = 1;
  for (int i = 0; i < 100000; ++i) {
    random = random * 6364136223846793005ULL + 1;
    const int64_t value = static_cast<int64_t>(random >> 2);
    const int64_t delta = static_cast<int64_t>(random % 2000001) - 1000000;
    const auto a = Timestamp::FromMicroseconds(value);
    const auto b = a + TimeDelta::FromMicroseconds(delta);
    REQUIRE(b.ToMicroseconds() == value + delta);
    REQUIRE((b - a).ToMicroseconds() == delta);
    REQUIRE((a - b).ToMicroseconds() == -delta);
    REQUIRE((b < a) == (delta < 0));
  }
  // Public scheduling boundaries must accept unbounded delays without wrapping
  // into the ready queue. Cancellation and execution hints share this contract.
  auto loop = NewLoop();
  int ran = 0;
  auto delayed = loop->PostDelayedTask(
      [&] { ++ran; }, TimeDelta::FromMicroseconds(INT64_MAX - 1));
  REQUIRE_OK(loop->RunOnce(TimeDelta::Zero()));
  REQUIRE(ran == 0 && delayed.IsPending());
  delayed.Cancel();
  auto immediate =
      loop->PostDelayedTask([&] { ++ran; }, TimeDelta::MinusInfinite());
  REQUIRE_OK(loop->RunOnce(TimeDelta::Zero()));
  REQUIRE(ran == 1 && !immediate.IsPending());
  auto execution =
      loop->RegisterExecution([] { return TimeDelta::Infinite(); });
  REQUIRE_OK(execution.status());
  REQUIRE_OK(loop->RunOnce(TimeDelta::Zero()));
  REQUIRE(loop->UnregisterExecution(*execution));
  std::cout << "TimeDelta finite arithmetic, quantization, saturation and "
               "scheduling passed\n";
}
