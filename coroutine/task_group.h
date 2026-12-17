#ifndef BASE_COROUTINE_TASK_GROUP_H_
#define BASE_COROUTINE_TASK_GROUP_H_

#if BASE_ENABLE_COROUTINES
#include <concepts>
#include <functional>
#include <utility>

#include <corral/corral.h>

namespace base::coro {

// Borrowed on the owning coroutine thread until RunTaskGroup completes.
class TaskGroup final {
 public:
  TaskGroup(const TaskGroup&) = delete;
  TaskGroup& operator=(const TaskGroup&) = delete;

  // The child owns its callable and arguments. Use std::ref for borrowed data.
  template <class Function, class... Args>
    requires requires(corral::Nursery& nursery, Function&& fn, Args&&... args) {
      {
        nursery.start(std::forward<Function>(fn), std::forward<Args>(args)...)
      } -> std::same_as<void>;
    }
  void Spawn(Function&& function, Args&&... args) {
    nursery_->start(std::forward<Function>(function),
                    std::forward<Args>(args)...);
  }

  // Requests cancellation of the whole group, including the body.
  // RunTaskGroup waits for cleanup even after cancellation.
  void Cancel() { nursery_->cancel(); }

 private:
  template <class Function>
  friend corral::Task<void> RunTaskGroup(Function function);

  TaskGroup() = default;
  corral::Nursery* nursery_ = nullptr;
};

// The body may finish before its children. Keep shared state in the caller
// or in the callable's captures, never in the body's coroutine locals.
template <class Function>
corral::Task<void> RunTaskGroup(Function function) {
  // Keep the handle and callable alive until the last child has exited.
  TaskGroup group;
  CORRAL_WITH_NURSERY(nursery) {
    group.nursery_ = &nursery;
    co_await std::invoke(function, group);
    co_return corral::join;
  };
}

}  // namespace base::coro
#endif

#endif  // BASE_COROUTINE_TASK_GROUP_H_
