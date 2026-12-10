#ifndef BASE_TIME_DELTA_H_
#define BASE_TIME_DELTA_H_

#include <cassert>
#include <cstdint>
#include <limits>
#include <ostream>
#include <string>

namespace base {

// Signed microseconds. Finite arithmetic requires a representable finite
// result, just like native integer arithmetic. Validate external values at
// ingestion; use SaturatingAdd when an unbounded value can reach an operation.
class TimeDelta {
 public:
  constexpr TimeDelta() = default;
  static constexpr TimeDelta Zero() { return TimeDelta(0); }
  static constexpr TimeDelta Infinite() { return TimeDelta(INT64_MAX); }
  static constexpr TimeDelta MinusInfinite() { return TimeDelta(INT64_MIN); }
  static constexpr TimeDelta FromMicroseconds(int64_t us) {
    return TimeDelta(us);
  }
  static constexpr TimeDelta FromMilliseconds(int64_t ms) {
    return Scale(ms, 1000);
  }
  static constexpr TimeDelta FromSeconds(int64_t seconds) {
    return Scale(seconds, 1000000);
  }
  static constexpr TimeDelta FromMinutes(int64_t minutes) {
    return Scale(minutes, 60000000);
  }
  static constexpr TimeDelta FromHours(int64_t hours) {
    return Scale(hours, 3600000000LL);
  }
  // Round toward the future once, at the precision boundary, including for
  // negative inputs. No nanosecond-to-microsecond conversion is needed in
  // loops.
  static constexpr TimeDelta FromNanoseconds(int64_t ns) {
    return TimeDelta(ns / 1000 + (ns % 1000 > 0 ? 1 : 0));
  }
  constexpr int64_t ToMicroseconds() const { return microseconds_; }
  constexpr int64_t ToMilliseconds() const { return microseconds_ / 1000; }
  constexpr int64_t ToSeconds() const { return microseconds_ / 1000000; }
  constexpr bool IsZero() const { return microseconds_ == 0; }
  constexpr bool IsInfinite() const { return microseconds_ == INT64_MAX; }
  constexpr bool IsMinusInfinite() const { return microseconds_ == INT64_MIN; }
  constexpr bool IsFinite() const {
    return !IsInfinite() && !IsMinusInfinite();
  }
  std::string ToString() const {
    if (IsInfinite()) return "inf";
    if (IsMinusInfinite()) return "-inf";
    return std::to_string(microseconds_) + "us";
  }

  constexpr TimeDelta SaturatingAdd(TimeDelta other) const {
    if (other.IsInfinite() || IsInfinite()) {
      return Infinite();
    }
    if (other.IsMinusInfinite() || IsMinusInfinite()) {
      return MinusInfinite();
    }
    if (other.microseconds_ > 0 &&
        microseconds_ >= INT64_MAX - other.microseconds_) {
      return Infinite();
    }
    if (other.microseconds_ < 0 &&
        microseconds_ <= INT64_MIN - other.microseconds_) {
      return MinusInfinite();
    }
    return TimeDelta(microseconds_ + other.microseconds_);
  }

  friend constexpr bool operator==(TimeDelta a, TimeDelta b) {
    return a.microseconds_ == b.microseconds_;
  }
  friend constexpr bool operator!=(TimeDelta a, TimeDelta b) {
    return !(a == b);
  }
  friend constexpr bool operator<(TimeDelta a, TimeDelta b) {
    return a.microseconds_ < b.microseconds_;
  }
  friend constexpr bool operator>(TimeDelta a, TimeDelta b) { return b < a; }
  friend constexpr bool operator<=(TimeDelta a, TimeDelta b) {
    return !(b < a);
  }
  friend constexpr bool operator>=(TimeDelta a, TimeDelta b) {
    return !(a < b);
  }
  friend constexpr TimeDelta operator+(TimeDelta a, TimeDelta b) {
    assert(a.IsFinite() && b.IsFinite());
    assert(
        (b.microseconds_ >= 0 &&
         a.microseconds_ < INT64_MAX - b.microseconds_) ||
        (b.microseconds_ < 0 && a.microseconds_ > INT64_MIN - b.microseconds_));
    return TimeDelta(a.microseconds_ + b.microseconds_);
  }
  friend constexpr TimeDelta operator-(TimeDelta value) {
    assert(value.IsFinite());
    return TimeDelta(-value.microseconds_);
  }
  friend constexpr TimeDelta operator-(TimeDelta a, TimeDelta b) {
    return a + (-b);
  }
  friend constexpr TimeDelta operator/(TimeDelta value, int64_t divisor) {
    assert(value.IsFinite() && divisor != 0);
    return TimeDelta(value.microseconds_ / divisor);
  }
  friend std::ostream& operator<<(std::ostream& out, TimeDelta value) {
    if (value.IsInfinite()) {
      return out << "inf";
    }
    if (value.IsMinusInfinite()) {
      return out << "-inf";
    }
    return out << value.microseconds_ << "us";
  }

 private:
  explicit constexpr TimeDelta(int64_t us) : microseconds_(us) {}
  static constexpr TimeDelta Scale(int64_t value, int64_t factor) {
    if (value > INT64_MAX / factor) {
      return Infinite();
    }
    if (value < INT64_MIN / factor) {
      return MinusInfinite();
    }
    return TimeDelta(value * factor);
  }
  int64_t microseconds_ = 0;
};

static_assert(sizeof(TimeDelta) == sizeof(int64_t), "TimeDelta is one integer");

}  // namespace base
#endif  // BASE_TIME_DELTA_H_
