#include "base/check.h"

#include <cstdio>
#include <string>

#include "base/logging.h"

namespace base::detail {
CheckFailure::CheckFailure(const char* expression,
                           const char* file,
                           int line,
                           const char* function)
    : expression_(expression), file_(file), line_(line), function_(function) {}

CheckFailure::~CheckFailure() noexcept {
  if (!format_failed_) {
    try {
      CheckFailed(expression_, file_, line_, function_, message_.str());
    } catch (...) {
    }
  }
  CheckFailed(expression_, file_, line_, function_,
              "(diagnostic formatting failed)");
}

std::unique_ptr<CheckFailure> MakeCheckFailure(const char* expression,
                                               const char* file,
                                               int line,
                                               const char* function) noexcept {
  try {
    return std::make_unique<CheckFailure>(expression, file, line, function);
  } catch (...) {
    CheckFailed(expression, file, line, function, "(diagnostic unavailable)");
  }
}

void CheckFailure::AppendValues(CheckValue left, CheckValue right) noexcept {
  try {
    message_ << '(';
    left.print(message_, left.address);
    message_ << " vs. ";
    right.print(message_, right.address);
    message_ << ") ";
    format_failed_ = !message_;
  } catch (...) {
    format_failed_ = true;
  }
}

void PrintCheckCharacter(std::ostream& stream, int value) {
  if (value >= 32 && value <= 126) {
    stream << '\'' << static_cast<char>(value) << "' ";
  }
  stream << '(' << value << ')';
}

[[noreturn]] void CheckFailed(const char* expression,
                              const char* file,
                              int line,
                              const char* function,
                              std::string_view message) noexcept {
  bool delivered = false;
  try {
    auto logger = GetLogger();
    if (logger && logger->IsEnabled(LogLevel::Error)) {
      std::string diagnostic = "Check failed: ";
      diagnostic += expression;
      if (!message.empty()) {
        diagnostic += ' ';
        diagnostic.append(message);
      }
      LogMessage(*logger, LogLevel::Error, file, line, function, diagnostic);
      delivered = true;
    }
  } catch (...) {
  }
  if (!delivered) {
    // No C++ formatting/allocation is required for the last-resort diagnostic.
    std::fprintf(stderr, "%s:%d: %s: Check failed: %s", file, line, function,
                 expression);
    if (!message.empty()) {
      std::fputc(' ', stderr);
      std::fwrite(message.data(), 1, message.size(), stderr);
    }
    std::fputc('\n', stderr);
    std::fflush(stderr);
  }
  std::abort();
}
}  // namespace base::detail
