#include "base/coroutine/spawn_scope.h"

#include "base/check.h"

namespace base {
namespace coro {

SpawnScope::SpawnScope(EventLoop& loop, CoroutineResumeMode mode)
    : loop_(loop), nursery_(loop) {
  BASE_CHECK(loop_.IsOnLoopThread());
  if (mode == CoroutineResumeMode::kBaseChained) {
    auto* executor = nursery_.executor();
    auto& policy =
        resume_policy_.emplace(::corral::detail::BasePromise::driveChained);
    if (!executor || !executor->bindResumePolicy(policy)) {
      throw std::logic_error("corral resume policy binding failed");
    }
  }
}

SpawnScope::~SpawnScope() {
  BASE_DCHECK(loop_.IsOnLoopThread());
  BASE_DCHECK(nursery_.empty());
  BASE_DCHECK(!resume_policy_ || !resume_policy_->pending());
}

void SpawnScope::Fail(std::exception_ptr error) noexcept {
  // Preserve the current slot, but queue all later cleanup steps.
  if (resume_policy_) {
    resume_policy_->retire();
  }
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
