#ifndef BASE_TESTS_RESUME_TEST_SUPPORT_H_
#define BASE_TESTS_RESUME_TEST_SUPPORT_H_

#include "base/executor.h"
#include "base/tests/test_support.h"

namespace base::coro {
// Test-only access. Never exposes the policy pointer or a bind operation.
class SpawnScopeTestPeer {
 public:
  using Mode = CoroutineResumeMode;
  static SpawnScope& Scope(Executor& executor) {
    REQUIRE(executor.IsCurrent());
    REQUIRE(executor.spawn_scope_);
    return *executor.spawn_scope_;
  }

  static bool Bound(SpawnScope& scope) {
    return scope.resume_policy_.has_value();
  }

  static bool Pending(SpawnScope& scope) {
    return Bound(scope) && scope.resume_policy_->pending();
  }

  static void CheckProgress(SpawnScope& scope) {
#ifndef NDEBUG
    if (Bound(scope)) {
      auto& p = *scope.resume_policy_;
      REQUIRE(p.offered_ >= p.accepted_ + p.queued_);
      REQUIRE(p.accepted_ > 0 && p.accepted_ == p.consumed_);
      REQUIRE(p.queued_ > 0 && p.longest_ >= 2);
    }
#endif
    REQUIRE(!Pending(scope));
  }

  static std::unique_ptr<SpawnScope> Make(EventLoop& loop, Mode mode) {
    return std::unique_ptr<SpawnScope>(new SpawnScope(loop, mode));
  }

  static corral::UnsafeNursery& Nursery(SpawnScope& scope) {
    return scope.nursery_;
  }

  static void Fail(SpawnScope& scope) {
    scope.Fail(std::make_exception_ptr(std::runtime_error("retiring")));
  }

#ifdef _WIN32
  static void UseWfmo(Executor& executor) {
    REQUIRE(!executor.started_);
    auto result = CreateEventLoop(EventLoopType::kWfmo);
    REQUIRE(result.ok());
    executor.loop_ = std::move(*result);
  }
#endif
};
}  // namespace base::coro
#endif
