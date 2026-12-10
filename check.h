#ifndef BASE_CHECK_H_
#define BASE_CHECK_H_

#include <cstdlib>
#include <string_view>

#include "base/logging.h"

namespace base::detail {
// Independent of log filtering; no sink or a failed diagnostic must never
// turn a failed invariant into continued execution.
[[noreturn]] void CheckFailed(const char* expression,
                              const char* file,
                              int line,
                              const char* function,
                              std::string_view message = {}) noexcept;
}  // namespace base::detail

#define BASE_CHECK(condition)                                                \
  do {                                                                       \
    if (!(condition))                                                        \
      ::base::detail::CheckFailed(#condition, __FILE__, __LINE__, __func__); \
  } while (false)
#define BASE_CHECK_EQ(a, b) BASE_CHECK((a) == (b))
#define BASE_CHECK_NE(a, b) BASE_CHECK((a) != (b))
#define BASE_CHECK_LT(a, b) BASE_CHECK((a) < (b))
#define BASE_CHECK_LE(a, b) BASE_CHECK((a) <= (b))
#define BASE_CHECK_GE(a, b) BASE_CHECK((a) >= (b))
#ifndef NDEBUG
#define BASE_DCHECK(condition) BASE_CHECK(condition)
#else
#define BASE_DCHECK(condition)                  \
  do {                                          \
    (void)sizeof(static_cast<bool>(condition)); \
  } while (false)
#endif
// Evaluate a potentially throwing diagnostic inside the guard so termination
// cannot be bypassed by allocation/formatting/argument-expression failure.
#define BASE_FATAL(...)                                                       \
  do {                                                                        \
    try {                                                                     \
      LOGE(__VA_ARGS__);                                                      \
    } catch (...) {                                                           \
    }                                                                         \
    ::base::detail::CheckFailed("fatal error", __FILE__, __LINE__, __func__); \
  } while (false)
#endif
