#ifndef BASE_CLOCK_H_
#define BASE_CLOCK_H_

#include <cstdint>

#include "timestamp.h"

namespace base {

class Clock {
 public:
  static Clock* Get();
  Timestamp Now() const;
  Timestamp ApproximateNow() const { return Now(); }
  constexpr bool UsesSteadyClock() const { return true; }
};

// Initialization only: synchronize before creating loops or retaining timestamps.
// Now() always uses the steady clock, with this process-wide offset applied.
void SyncClock(int64_t time_base_microseconds);

}  // namespace base
#endif  // BASE_CLOCK_H_
