#include "base/coroutine/spawn_scope.h"

#include "base/check.h"

namespace base {
namespace coro {
SpawnScope::SpawnScope(EventLoop& loop) : loop_(loop), nursery_(loop) {}

SpawnScope::~SpawnScope() {
  BASE_CHECK(loop_.IsOnLoopThread());
  BASE_CHECK(nursery_.empty());
}

void SpawnScope::Fail(std::exception_ptr error) noexcept {
  if (!failure_) {
    failure_ = std::move(error);
  }
  loop_.WakeUp();
}

void SpawnScope::Close() {
  BASE_CHECK(loop_.IsOnLoopThread());
  if (closing_) {
    return;
  }
  closing_ = true;
  // This callback may run before asyncClose returns. Never destroy the scope
  // from it: close can be initiated while corral is unwinding a task step.
  nursery_.asyncClose([this]() noexcept { closed_ = true; });
}
}  // namespace coro
}  // namespace base
