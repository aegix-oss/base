#ifndef BASE_TESTS_EXECUTOR_TEST_SUPPORT_H_
#define BASE_TESTS_EXECUTOR_TEST_SUPPORT_H_

#include <future>
#include <utility>

#include "base/executor.h"

// Let an entry stop the worker or throw only after its producer's Post returned.
// Join remains with the caller so tests can check driver exception propagation.
template <class Callback>
void RunOnWorker(base::Executor& executor, Callback&& callback) {
  std::promise<void> submitted;
  auto ready = submitted.get_future().share();
  executor.Start();
  executor.Post([ready, callback = std::forward<Callback>(callback)]() mutable {
    ready.get();
    std::invoke(std::move(callback));
  });
  submitted.set_value();
}

#endif  // BASE_TESTS_EXECUTOR_TEST_SUPPORT_H_
