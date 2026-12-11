#ifndef BASE_COROUTINE_EVENT_LOOP_ADAPTER_H_
#define BASE_COROUTINE_EVENT_LOOP_ADAPTER_H_

#include <corral/Executor.h>

#include "base/event_loop.h"

namespace corral {
// UnsafeNursery only needs the loop's identity. base::Executor owns the drive
// loop; corral::run() must not introduce a second/nested EventLoop consumer.
template <>
struct EventLoopTraits<base::EventLoop> {
  static EventLoopID eventLoopID(base::EventLoop& loop) noexcept {
    return EventLoopID(&loop);
  }
};
}  // namespace corral
#endif
