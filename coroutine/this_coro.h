#ifndef BASE_COROUTINE_THIS_CORO_H_
#define BASE_COROUTINE_THIS_CORO_H_

#if BASE_ENABLE_COROUTINES

#include <coroutine>

namespace base {

class Executor;

namespace this_coro {

// Queries the Executor driving the calling thread without scheduling work.
// The returned reference is borrowed; throws logic_error outside an Executor
// run.
class ExecutorAwaiter {
 public:
  bool await_ready() const noexcept { return true; }
  bool await_suspend(std::coroutine_handle<>) const noexcept { return false; }
  Executor& await_resume() const;
};

inline constexpr ExecutorAwaiter executor{};

}  // namespace this_coro
}  // namespace base

#endif
#endif
