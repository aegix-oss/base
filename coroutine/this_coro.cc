#include "base/coroutine/this_coro.h"

#include <stdexcept>

#include "base/executor.h"

namespace base {
namespace this_coro {

Executor& ExecutorAwaiter::await_resume() const {
  auto* current = Executor::Current();
  if (!current) {
    throw std::logic_error("No Executor is running on the current thread");
  }
  return *current;
}

}  // namespace this_coro
}  // namespace base
