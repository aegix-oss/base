#ifndef BASE_COROUTINE_YIELD_H_
#define BASE_COROUTINE_YIELD_H_

#if defined(_WIN32)
// Windows defines a legacy function-like Yield() macro. Include it once and
// remove that macro before exposing Executor::Yield, regardless of the user's
// header order (later windows.h includes are guarded by the SDK).
#include <windows.h>
#ifdef Yield
#undef Yield
#endif
#endif

#include <corral/Task.h>

#include <stdexcept>

#include "base/event_loop.h"

namespace base {
namespace coro {
class Yield {
 public:
  explicit Yield(EventLoop& loop) : loop_(loop) {}
  Yield(Yield&&) noexcept = default;
  Yield(const Yield&) = delete;

  bool await_ready() const noexcept { return false; }
  void await_suspend(corral::Handle continuation) {
    if (!loop_.IsOnLoopThread()) {
      throw std::logic_error("coroutine yield requires its EventLoop thread");
    }
    // Use the EventLoop turn boundary, not corral's immediately drained queue.
    task_ = loop_.PostTask([continuation] { continuation.resume(); });
    if (!task_.IsValid()) {
      throw std::logic_error("EventLoop rejected yield");
    }
  }
  void await_resume() const noexcept {}
  std::true_type await_cancel(corral::Handle) noexcept {
    task_.Cancel();
    return {};
  }

 private:
  EventLoop& loop_;
  ScopedTask task_;
};
}  // namespace coro
}  // namespace base
#endif
