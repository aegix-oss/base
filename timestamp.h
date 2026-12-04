#ifndef BASE_TIMESTAMP_H_
#define BASE_TIMESTAMP_H_

#include <cstdint>
#include <limits>

#include "base/time_delta.h"

namespace base {

// A monotonic microsecond count, never a Unix timestamp.
class Timestamp {
 public:
  constexpr Timestamp() = default;
  static constexpr Timestamp Zero() { return Timestamp(0); }
  static constexpr Timestamp Infinite() { return Timestamp(INT64_MAX); }
  static constexpr Timestamp FromMicroseconds(int64_t value) {
    return Timestamp(value);
  }
  constexpr int64_t ToMicroseconds() const { return microseconds_; }
  constexpr bool IsInitialized() const { return microseconds_ > 0; }
  constexpr bool IsInfinite() const { return microseconds_ == INT64_MAX; }

  friend constexpr bool operator==(Timestamp a, Timestamp b) {
    return a.microseconds_ == b.microseconds_;
  }
  friend constexpr bool operator!=(Timestamp a, Timestamp b) {
    return !(a == b);
  }
  friend constexpr bool operator<(Timestamp a, Timestamp b) {
    return a.microseconds_ < b.microseconds_;
  }
  friend constexpr bool operator>(Timestamp a, Timestamp b) { return b < a; }
  friend constexpr bool operator<=(Timestamp a, Timestamp b) {
    return !(b < a);
  }
  friend constexpr bool operator>=(Timestamp a, Timestamp b) {
    return !(a < b);
  }
  // Unbounded public delays use this explicit checked operation. The normal
  // operators below deliberately have the same finite-integer contract as
  // QUICHE time arithmetic, without release-mode branches or conversions.
  constexpr Timestamp SaturatingAdd(TimeDelta delta) const {
    if (delta.IsInfinite()) {
      return Infinite();
    }
    if (delta.IsMinusInfinite()) {
      return Zero();
    }
    if (IsInfinite()) {
      return *this;
    }
    const int64_t us = delta.ToMicroseconds();
    if (us > 0 && microseconds_ >= INT64_MAX - us) {
      return Infinite();
    }
    if (us < 0 && microseconds_ <= -us) {
      return Zero();
    }
    const int64_t value = microseconds_ + us;
    return value <= 0 ? Zero() : FromMicroseconds(value);
  }
  friend constexpr Timestamp operator+(Timestamp time, TimeDelta delta) {
    assert(!time.IsInfinite() && delta.IsFinite());
    const int64_t us = delta.ToMicroseconds();
    assert((us >= 0 && time.microseconds_ < INT64_MAX - us) ||
           (us < 0 && time.microseconds_ > INT64_MIN - us));
    return FromMicroseconds(time.microseconds_ + us);
  }
  friend constexpr Timestamp operator-(Timestamp time, TimeDelta delta) {
    return time + (-delta);
  }
  friend constexpr TimeDelta operator-(Timestamp a, Timestamp b) {
    assert(!a.IsInfinite() && !b.IsInfinite());
    assert(
        (b.microseconds_ >= 0 &&
         a.microseconds_ > INT64_MIN + b.microseconds_) ||
        (b.microseconds_ < 0 && a.microseconds_ < INT64_MAX + b.microseconds_));
    return TimeDelta::FromMicroseconds(a.microseconds_ - b.microseconds_);
  }

 private:
  explicit constexpr Timestamp(int64_t value) : microseconds_(value) {}
  int64_t microseconds_ = 0;
};

}  // namespace base
#endif  // BASE_TIMESTAMP_H_
