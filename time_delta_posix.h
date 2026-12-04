#ifndef BASE_TIME_DELTA_POSIX_H_
#define BASE_TIME_DELTA_POSIX_H_

#include <sys/time.h>
#include <time.h>
#include <limits>

#include "time_delta.h"

namespace base {

// System wait boundaries clamp negative delays to zero and large values to
// the target ABI's seconds range (including 32-bit time_t on embedded Linux).
inline timeval ToTimeval(TimeDelta delay) {
  timeval value{};
  const int64_t us = delay.ToMicroseconds();
  if (us <= 0) {
    return value;
  }
  constexpr auto maximum = std::numeric_limits<decltype(value.tv_sec)>::max();
  if (us / 1000000 > maximum) {
    value.tv_sec = maximum;
    value.tv_usec = 999999;
    return value;
  }
  value.tv_sec = static_cast<decltype(value.tv_sec)>(us / 1000000);
  value.tv_usec = static_cast<decltype(value.tv_usec)>(us % 1000000);
  return value;
}

inline timespec ToTimespec(TimeDelta delay) {
  const auto micro = ToTimeval(delay);
  timespec value{};
  value.tv_sec = micro.tv_sec;
  value.tv_nsec = static_cast<decltype(value.tv_nsec)>(micro.tv_usec * 1000);
  return value;
}

}  // namespace base
#endif  // BASE_TIME_DELTA_POSIX_H_
