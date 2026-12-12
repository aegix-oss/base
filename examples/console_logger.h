#ifndef BASE_EXAMPLES_CONSOLE_LOGGER_H_
#define BASE_EXAMPLES_CONSOLE_LOGGER_H_
#include <cstdio>

#include "base/logging.h"

namespace base::examples {
// Optional host-owned sink for examples/tests; the library has no default sink.
class ConsoleLogger final : public Logger {
 public:
  explicit ConsoleLogger(LogLevel minimum = LogLevel::Warning)
      : minimum_(minimum) {}

  bool IsEnabled(LogLevel level) const noexcept override {
    return level >= minimum_;
  }
  void Log(LogLevel level,
           std::string_view component,
           std::string_view message) noexcept override {
    constexpr const char* names[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR"};
    std::fprintf(stderr, "[%s] %.*s: %.*s\n", names[static_cast<int>(level)],
                 static_cast<int>(component.size()), component.data(),
                 static_cast<int>(message.size()), message.data());
  }
  void Log(LogLevel level,
           std::string_view file,
           int,
           std::string_view,
           std::string_view message) noexcept override {
    Log(level, file, message);
  }

 private:
  const LogLevel minimum_;
};

inline void InstallConsoleLogger(LogLevel minimum = LogLevel::Warning) {
  SetLogger(std::make_shared<ConsoleLogger>(minimum));
}
}  // namespace base::examples
#endif
