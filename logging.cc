#include "base/logging.h"
namespace base {

bool detail::LogRateLimiter::ShouldLog(std::chrono::seconds interval) noexcept {
  using namespace std::chrono;
  const auto now =
      duration_cast<nanoseconds>(steady_clock::now().time_since_epoch())
          .count();
  auto next = next_.load(std::memory_order_relaxed);
  if (now < next) return false;
  constexpr int64_t max = std::numeric_limits<int64_t>::max();
  const int64_t seconds = interval.count();
  const int64_t delta = seconds <= 0                 ? 1
                        : seconds > max / 1000000000 ? max
                                                     : seconds * 1000000000;
  const int64_t deadline = now > max - delta ? max : now + delta;
  return next_.compare_exchange_strong(next, deadline,
                                       std::memory_order_relaxed);
}

namespace {
std::shared_ptr<Logger> registered_logger;
}

void SetLogger(std::shared_ptr<Logger> logger) {
  registered_logger = std::move(logger);
}

std::shared_ptr<Logger> detail::GetLogger() noexcept {
  return registered_logger;
}

void detail::LogMessage(Logger& logger, LogLevel level, std::string_view file,
                        int line, std::string_view func,
                        std::string_view message) noexcept {
  logger.Log(level, file, line, func, message);
}

void detail::LogFormatted(Logger& logger, LogLevel level, std::string_view file,
                          int line, std::string_view func,
                          std::string_view format,
                          log_format::format_args args) noexcept {
  try {
    const auto message = log_format::vformat(format, args);
    logger.Log(level, file, line, func, message);
  } catch (...) {
    // Logging must not prevent native cleanup or terminate a destructor.
    logger.Log(level, file, line, func, "Log message formatting failed");
  }
}

}  // namespace base
