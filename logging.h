#pragma once
#if defined(BASE_USE_FMT)
#include <fmt/format.h>
#else
#include <format>
#endif
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>

namespace base {

// Severity supplied to the injected sink; filtering policy belongs to the sink.
enum class LogLevel { Trace, Debug, Info, Warning, Error };
// Application-provided log sink. All methods may be called concurrently, must
// not throw and must not block the IO loop for long. String views are borrowed
// only for the call: asynchronous sinks must copy them before returning.
class Logger {
 public:
  virtual ~Logger() = default;

  // Cheap filter checked before a log macro evaluates its message expression.
  virtual bool IsEnabled(LogLevel level) const noexcept = 0;

  // Records a message associated with a logical component such as "asio".
  virtual void Log(LogLevel level, std::string_view component,
                   std::string_view message) noexcept = 0;

  // Records source location supplied by the caller; LOG* macros use this form.
  virtual void Log(LogLevel level, std::string_view file, int line,
                   std::string_view func,
                   std::string_view message) noexcept = 0;
};

// Installs shared sink ownership, or disables logging when passed nullptr.
// Call only before work starts, or after all tasks, native cleanup and log
// calls have drained. Do not race registration with reads or another
// registration. No default console/file sink is created; sink flushing is
// application-owned.
void SetLogger(std::shared_ptr<Logger> logger);

namespace detail {
class LogRateLimiter {
 public:
  bool ShouldLog(std::chrono::seconds interval) noexcept;

 private:
  std::atomic<int64_t> next_{std::numeric_limits<int64_t>::min()};
};
// The selected backend is part of Base's public compile configuration so that
// consumers and the compiled logging implementation use the same argument ABI.
#if defined(BASE_USE_FMT)
namespace log_format = fmt;
#else
namespace log_format = std;
#endif
// Internal macro helper: obtains an owning snapshot for a single log call.
// Concurrent reads are safe while SetLogger obeys its quiescent-state contract.
std::shared_ptr<Logger> GetLogger() noexcept;

// Plain-message fast path: preserves text verbatim and allocates no buffer.
void LogMessage(Logger& logger, LogLevel level, std::string_view file, int line,
                std::string_view func, std::string_view message) noexcept;

// Formats synchronously; borrowed arguments need only survive this call.
// Formatting failures produce a fixed diagnostic through the same sink/level
// and never escape into application control flow or resource destructors.
void LogFormatted(Logger& logger, LogLevel level, std::string_view file,
                  int line, std::string_view func, std::string_view format,
                  log_format::format_args args) noexcept;

// Compile-time format/type checking with type-erased formatting in logging.cc.
template <class... Args>
  requires(sizeof...(Args) > 0)
void LogMessage(Logger& logger, LogLevel level, std::string_view file, int line,
                std::string_view func,
                log_format::format_string<Args...> format,
                Args&&... args) noexcept {
#if defined(BASE_USE_FMT)
  const fmt::string_view text = format;
  LogFormatted(logger, level, file, line, func,
               std::string_view(text.data(), text.size()),
               fmt::make_format_args(args...));
#else
  LogFormatted(logger, level, file, line, func, format.get(),
               std::make_format_args(args...));
#endif
}
}  // namespace detail

}  // namespace base

// LOG*(message) forwards plain text unchanged, including braces.
// LOG*("value={} hex={:04x}", value, hex) uses C++20 formatting, including
// positional arguments and escaped {{ / }}. Format strings with arguments
// must be compile-time constants. Custom types specialize std::formatter, or
// fmt::formatter when Base is built with BASE_USE_FMT.
// Both forms evaluate arguments exactly once, only with an enabled sink.
// Argument-expression exceptions remain the caller's responsibility.
// Including this header exposes the short macros. Conflicting
// definitions are rejected instead of silently replacing application macros.
#if defined(LOGT) || defined(LOGD) || defined(LOGI) || defined(LOGW) || \
    defined(LOGE)
#error "BASE log macro names are already defined"
#endif

#define BASE_DETAIL_LOG(LEVEL, ...)                                         \
  do {                                                                      \
    auto base_detail_log_target_ = ::base::detail::GetLogger();             \
    if (base_detail_log_target_ &&                                          \
        base_detail_log_target_->IsEnabled(LEVEL)) {                        \
      ::base::detail::LogMessage(*base_detail_log_target_, LEVEL, __FILE__, \
                                 __LINE__, __func__, __VA_ARGS__);          \
    }                                                                       \
  } while (false)

// Fine-grained trace diagnostics (caller must consider hot-path cost).
#define LOGT(...) BASE_DETAIL_LOG(::base::LogLevel::Trace, __VA_ARGS__)
// Debug-level diagnostic detail, subject to the sink's filter.
#define LOGD(...) BASE_DETAIL_LOG(::base::LogLevel::Debug, __VA_ARGS__)
// Infrequent lifecycle or operational milestones, not per-packet telemetry.
#define LOGI(...) BASE_DETAIL_LOG(::base::LogLevel::Info, __VA_ARGS__)
// Recoverable abnormal conditions or degraded operation.
#define LOGW(...) BASE_DETAIL_LOG(::base::LogLevel::Warning, __VA_ARGS__)
// Failed operations or violated lifecycle requirements.
#define LOGE(...) BASE_DETAIL_LOG(::base::LogLevel::Error, __VA_ARGS__)

// State belongs to the call site, not the formatted message or socket. Disabled
// logs neither consume the limit nor evaluate message arguments.
#define BASE_LOG_EVERY_N_SEC(LEVEL, SECONDS, ...)                           \
  do {                                                                      \
    auto base_detail_log_target_ = ::base::detail::GetLogger();             \
    if (base_detail_log_target_ &&                                          \
        base_detail_log_target_->IsEnabled(::base::LogLevel::LEVEL)) {      \
      static ::base::detail::LogRateLimiter base_detail_log_rate_;          \
      if (base_detail_log_rate_.ShouldLog(std::chrono::seconds(SECONDS))) { \
        ::base::detail::LogMessage(*base_detail_log_target_,                \
                                   ::base::LogLevel::LEVEL, __FILE__,       \
                                   __LINE__, __func__, __VA_ARGS__);        \
      }                                                                     \
    }                                                                       \
  } while (false)

#define BASE_LOG_ONCE(LEVEL, ...)                                           \
  do {                                                                      \
    auto base_detail_log_target_ = ::base::detail::GetLogger();             \
    if (base_detail_log_target_ &&                                          \
        base_detail_log_target_->IsEnabled(::base::LogLevel::LEVEL)) {      \
      static std::atomic_flag base_detail_log_once_;                        \
      if (!base_detail_log_once_.test_and_set(std::memory_order_relaxed)) { \
        ::base::detail::LogMessage(*base_detail_log_target_,                \
                                   ::base::LogLevel::LEVEL, __FILE__,       \
                                   __LINE__, __func__, __VA_ARGS__);        \
      }                                                                     \
    }                                                                       \
  } while (false)
