#ifndef BASE_COROUTINE_YIELD_H_
#define BASE_COROUTINE_YIELD_H_
#include <exception>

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

#include "base/check.h"
#include "base/event_loop.h"
#include "base/task.h"

namespace base {
namespace coro {
// Suspend, cancel and destroy on the owner thread. The suspension-time thread
// assertion is debug-only; release callers must obey the same contract.
class Yield {
 public:
  explicit Yield(EventLoop& loop) : loop_(loop) {}
  Yield(Yield&&) noexcept = default;
  Yield(const Yield&) = delete;

  bool await_ready() const noexcept { return false; }
  void await_suspend(corral::Handle continuation) {
    BASE_DCHECK(loop_.IsOnLoopThread());
    // Use the EventLoop turn boundary, not corral's immediately drained queue.
    task_ =
        loop_.processor_.PostYield([continuation] { continuation.resume(); });
    if (!task_) {
      throw std::logic_error("EventLoop rejected yield");
    }
  }
  void await_resume() noexcept { task_.Complete(); }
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
