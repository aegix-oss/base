#ifndef BASE_COROUTINE_COROUTINE_H_
#define BASE_COROUTINE_COROUTINE_H_

#if BASE_ENABLE_COROUTINES
#include <corral/corral.h>

#include "base/coroutine/task_group.h"

namespace base {
namespace coro {

// Public names for the original corral types/functions: no wrappers, extra
// frames, ownership changes or scheduler. Cancellation/exception semantics are
// unchanged. Executor drives the EventLoop; corral::run/Executor/UnsafeNursery
// are deliberately not exported as application entry points.
using corral::allOf;
using corral::anyOf;
using corral::Awaitable;
using corral::cancel;
using corral::Event;
using corral::Handle;
using corral::join;
using corral::Nursery;
using corral::Task;
using corral::TaskStarted;
using corral::try_;

// Applications may write `namespace coro = base::coro;` in their own .cc files.
// No global alias is installed by this header.

}  // namespace coro
}  // namespace base
#endif

#endif  // BASE_COROUTINE_COROUTINE_H_
