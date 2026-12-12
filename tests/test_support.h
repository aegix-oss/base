#ifndef BASE_TESTS_TEST_SUPPORT_H_
#define BASE_TESTS_TEST_SUPPORT_H_
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <thread>
#include <utility>

#include "base/event_loop.h"
#include "base/examples/console_logger.h"

// Each test executable installs its sink before worker threads or loops start.
inline const bool test_logger_installed = [] {
  base::examples::InstallConsoleLogger();
  return true;
}();

#if defined(_WIN32)
#if defined(BASE_TEST_WFMO)
#include "base/wfmo_event_loop.h"
using TestEventLoop = base::WfmoEventLoop;
#else
#include "base/iocp_event_loop.h"
using TestEventLoop = base::IocpEventLoop;
#endif
#elif defined(__APPLE__)
#include "base/kqueue_event_loop.h"
using TestEventLoop = base::KqueueEventLoop;
#else
#include "base/epoll_event_loop.h"
using TestEventLoop = base::EpollEventLoop;
#endif

inline void SleepFor(base::TimeDelta delay) {
  std::this_thread::sleep_for(
      std::chrono::microseconds(delay.ToMicroseconds()));
}

inline TestEventLoop& NativeLoop(base::EventLoop& loop) {
  return static_cast<TestEventLoop&>(loop);
}

#define REQUIRE(expression)                                                    \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::cerr << __FILE__ << ':' << __LINE__ << ": " << #expression << '\n'; \
      std::abort();                                                            \
    }                                                                          \
  } while (false)
#define REQUIRE_OK(expression)        \
  do {                                \
    const auto status = (expression); \
    if (!status.ok()) {               \
      std::cerr << status << '\n';    \
      REQUIRE(status.ok());           \
    }                                 \
  } while (false)

// Existing owner-thread tests close explicitly through this deleter. Lifecycle
// tests use the raw factory to exercise binding/closing on different threads.
struct TestLoopDeleter {
  void operator()(base::EventLoop* loop) const {
    REQUIRE_OK(loop->Close());
    delete loop;
  }
};

using TestLoopPtr = std::unique_ptr<base::EventLoop, TestLoopDeleter>;

inline TestLoopPtr NewLoop() {
#if defined(BASE_TEST_WFMO)
  auto result = base::CreateEventLoop(base::EventLoopType::kWfmo);
#else
  auto result = base::CreateEventLoop();
#endif
  REQUIRE(result.ok());
  REQUIRE_OK((*result)->Bind());
  return TestLoopPtr(result->release());
}

// Direct scheduler policy tests still run entirely on their constructing thread.
class TestTaskScheduler : public base::internal::TaskScheduler {
 public:
  explicit TestTaskScheduler(const base::Clock& clock) : TaskScheduler(clock) {
    Bind();
  }

  ~TestTaskScheduler() { Close(); }
};

template <typename Predicate>
void RunUntil(base::EventLoop& loop, Predicate done) {
  const auto limit = loop.clock().Now() + base::TimeDelta::FromSeconds(5);
  while (!done() && loop.clock().Now() < limit) {
    REQUIRE_OK(loop.RunOnce(base::TimeDelta::FromMilliseconds(10)));
  }
  REQUIRE(done());
}
#endif
