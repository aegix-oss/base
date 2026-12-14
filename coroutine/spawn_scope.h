#ifndef BASE_COROUTINE_SPAWN_SCOPE_H_
#define BASE_COROUTINE_SPAWN_SCOPE_H_

#include "base/coroutine/event_loop_adapter.h"
#include "base/coroutine/resume_mode.h"

#include <corral/Nursery.h>
#include <corral/detail/ResumePolicy.h>

#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace base {
class Executor;
namespace coro {
// The sole unstructured boundary: Executor owns this nursery on its loop
// thread. Business child tasks use corral's regular nurseries/combiners.
class SpawnScope {
 public:
  ~SpawnScope();
  SpawnScope(const SpawnScope&) = delete;
  SpawnScope& operator=(const SpawnScope&) = delete;

  template <class Function, class... Args>
  void Spawn(Function&& function, Args&&... args) {
    if (closing_) {
      throw std::logic_error("spawn scope is closing");
    }
    // Nursery owns the callable and its arguments through task completion.
    nursery_.start(
        &SpawnScope::RunRoot<std::decay_t<Function>,
                             std::tuple<std::decay_t<Args>...>>,
        this, std::forward<Function>(function),
        std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...));
  }

  bool empty() const noexcept { return nursery_.empty(); }
  const std::exception_ptr& failure() const noexcept { return failure_; }
  void Close();
  bool closed() const noexcept { return closed_; }

 private:
  friend class ::base::Executor;
  friend class SpawnScopeTestPeer;
  SpawnScope(EventLoop& loop, CoroutineResumeMode mode);

  template <class Function, class Arguments>
  static corral::Task<void> RunRoot(SpawnScope* spawn_scope,
                                    Function function,
                                    Arguments arguments) {
    try {
      co_await std::apply(std::move(function), std::move(arguments));
    } catch (...) {
      // UnsafeNursery otherwise terminates on an unhandled root exception.
      // Delegate reporting to Executor::Join / Run, as for Post.
      spawn_scope->Fail(std::current_exception());
    }
  }
  void Fail(std::exception_ptr error) noexcept;

  EventLoop& loop_;
  // Must outlive the nursery, including the drain in its destructor.
  std::optional<detail::ResumePolicy> resume_policy_;
  corral::UnsafeNursery nursery_;
  std::exception_ptr failure_;
  bool closing_ = false;
  bool closed_ = false;
};
}  // namespace coro
}  // namespace base
#endif
