#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "base/check.h"
#include "base/statusor.h"
#if defined(_WIN32)
#include <crtdbg.h>
#include <windows.h>
#endif

#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

class Sink : public base::Logger {
 public:
  bool enabled = true;
  std::mutex mutex;
  std::vector<std::string> messages;
  bool IsEnabled(base::LogLevel) const noexcept override { return enabled; }
  void Log(base::LogLevel, std::string_view,
           std::string_view message) noexcept override {
    Save(message);
  }
  void Log(base::LogLevel, std::string_view file, int line,
           std::string_view function,
           std::string_view message) noexcept override {
    CHECK(!file.empty() && line > 0 && !function.empty());
    Save(message);
  }
  void Save(std::string_view message) noexcept {
    std::lock_guard lock(mutex);
    messages.emplace_back(message);
  }
};
int ThrowArgument() { throw 1; }
void Limited(std::atomic<int>& arguments) {
  BASE_LOG_EVERY_N_SEC(Warning, 1, "limited {}", ++arguments);
}
void Once(std::atomic<int>& arguments) {
  BASE_LOG_ONCE(Info, "once {}", ++arguments);
}

int main(int argc, char** argv) {
#if defined(_WIN32)
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
  auto sink = std::make_shared<Sink>();
  if (argc > 1) {
    const std::string mode(argv[1]);
    if (mode == "filtered") {
      sink->enabled = false;
      base::SetLogger(sink);
      BASE_CHECK(false);
    }
    if (mode == "missing") {
      base::SetLogger(nullptr);
      BASE_CHECK(false);
    }
    if (mode == "fatal") {
      base::SetLogger(sink);
      BASE_FATAL("{}", ThrowArgument());
    }
    if (mode == "status") {
      base::StatusOr<int> error;
      (void)*error;
    }
    return 77;  // reaching this means termination failed
  }
  int evaluated = 0;
  base::SetLogger(nullptr);
  LOGE("{}", ++evaluated);
  CHECK(evaluated == 0);
  sink->enabled = false;
  base::SetLogger(sink);
  LOGE("{}", ++evaluated);
  std::atomic<int> arguments{0};
  Limited(arguments);
  Once(arguments);
  CHECK(evaluated == 0 && arguments == 0 && sink->messages.empty());
  sink->enabled = true;
  LOGI("literal {braces}");
  LOGW("value={} hex={:04x}", ++evaluated, 42);
  CHECK(evaluated == 1 && sink->messages[0] == "literal {braces}" &&
        sink->messages[1] == "value=1 hex=002a");
  base::detail::LogFormatted(*sink, base::LogLevel::Error, __FILE__, __LINE__,
                             __func__, "{",
                             base::detail::log_format::make_format_args());
  CHECK(sink->messages.back() == "Log message formatting failed");
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i)
    threads.emplace_back([&] {
      for (int n = 0; n < 1000; ++n) {
        Limited(arguments);
        Once(arguments);
      }
    });
  for (auto& thread : threads) thread.join();
  CHECK(arguments == 2 && sink->messages.size() == 5);
  std::this_thread::sleep_for(std::chrono::milliseconds(1050));
  Limited(arguments);
  Once(arguments);
  CHECK(arguments == 3 && sink->messages.size() == 6);
  int checks = 0;
  BASE_CHECK_EQ(++checks, 1);
  BASE_CHECK(checks == 1);
  base::SetLogger(nullptr);
  std::cout << "logging filtering, formatting and concurrent limits passed\n";
}
