#include "base/check.h"

#include "base/logging.h"

namespace base::detail {
[[noreturn]] void CheckFailed(const char* expression,
                              const char* file,
                              int line,
                              const char* function,
                              std::string_view message) noexcept {
  try {
    auto logger = GetLogger();
    if (logger && logger->IsEnabled(LogLevel::Error)) {
      LogMessage(*logger, LogLevel::Error, file, line, function,
                 "Check failed: {} {}", expression, message);
    }
  } catch (...) {
  }
  std::abort();
}
}  // namespace base::detail
