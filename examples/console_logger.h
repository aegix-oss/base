#ifndef BASE_EXAMPLES_CONSOLE_LOGGER_H_
#define BASE_EXAMPLES_CONSOLE_LOGGER_H_
#include <cstdio>

#include "base/logging.h"

namespace base::examples {
// Optional host-owned sink for examples/tests; the library has no default sink.
class ConsoleLogger final : public Logger {
 public:
  bool IsEnabled(LogLevel level) const noexcept override {
    return level == LogLevel::Warning || level == LogLevel::Error;
  }
  void Log(LogLevel,
           std::string_view component,
           std::string_view message) noexcept override {
    std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(component.size()),
                 component.data(), static_cast<int>(message.size()),
                 message.data());
  }
  void Log(LogLevel level,
           std::string_view file,
           int,
           std::string_view,
           std::string_view message) noexcept override {
    Log(level, file, message);
  }
};
inline void InstallConsoleLogger() {
  SetLogger(std::make_shared<ConsoleLogger>());
}
}  // namespace base::examples
#endif
