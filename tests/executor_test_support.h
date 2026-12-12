#ifndef BASE_TESTS_EXECUTOR_TEST_SUPPORT_H_
#define BASE_TESTS_EXECUTOR_TEST_SUPPORT_H_

#include <future>
#include <utility>

#include "base/executor.h"
#include "base/tests/test_support.h"

// Invalid Executor submissions are outside the release contract. Exercise
// their diagnostic behavior only in debug; never run the invalid operation
// with NDEBUG (in particular, an invalid Invoke must not block the test).
template <class Callback>
void DebugSubmissionRejected(Callback&& callback) {
#ifndef NDEBUG
  bool rejected = false;
  try {
    callback();
  } catch (const std::logic_error&) {
    rejected = true;
  }
  REQUIRE(rejected);
#else
  (void)callback;
#endif
}

// Let an entry stop the worker or throw only after its producer's Post
// returned. Join remains with the caller so tests can check driver exception
// propagation.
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
