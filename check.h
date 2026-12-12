#ifndef BASE_CHECK_H_
#define BASE_CHECK_H_

#include <cstdlib>
#include <memory>
#include <ostream>
#include <sstream>
#include <string_view>
#include <type_traits>
#include <utility>

#include "base/logging.h"

namespace base::detail {
// Independent of log filtering; no sink or a failed diagnostic must never
// turn a failed invariant into continued execution.
[[noreturn]] void CheckFailed(const char* expression,
                              const char* file,
                              int line,
                              const char* function,
                              std::string_view message = {}) noexcept;

// Borrow values only for the synchronous failure path. Formatting stays out of
// line and must never allow a failed check to continue executing.
struct CheckValue {
  const void* address;
  void (*print)(std::ostream&, const void*);
};

// Created only after failure. Destruction also terminates during unwinding if a
// streamed argument throws before operator<< is entered.
class CheckFailure {
 public:
  CheckFailure(const char* expression,
               const char* file,
               int line,
               const char* function);
  [[noreturn]] ~CheckFailure() noexcept;
  CheckFailure(const CheckFailure&) = delete;
  CheckFailure& operator=(const CheckFailure&) = delete;

  template <class T>
  CheckFailure& operator<<(T&& value) noexcept {
    if (!format_failed_) {
      try {
        message_ << std::forward<T>(value);
        format_failed_ = !message_;
      } catch (...) {
        format_failed_ = true;
      }
    }
    return *this;
  }
  CheckFailure& operator<<(std::ostream& (*manip)(std::ostream&)) noexcept {
    return operator<< <decltype(manip)>(std::move(manip));
  }
  CheckFailure& operator<<(std::ios& (*manip)(std::ios&)) noexcept {
    return operator<< <decltype(manip)>(std::move(manip));
  }
  CheckFailure& operator<<(std::ios_base& (*manip)(std::ios_base&)) noexcept {
    return operator<< <decltype(manip)>(std::move(manip));
  }
  void AppendValues(CheckValue left, CheckValue right) noexcept;

 private:
  const char* expression_;
  const char* file_;
  int line_;
  const char* function_;
  std::ostringstream message_;
  bool format_failed_ = false;
};

std::unique_ptr<CheckFailure> MakeCheckFailure(const char* expression,
                                               const char* file,
                                               int line,
                                               const char* function) noexcept;
void PrintCheckCharacter(std::ostream& stream, int value);

template <bool PointerComparison = false, class T>
CheckValue BorrowCheckValue(const T& value) {
  return {const_cast<const void*>(
              static_cast<const volatile void*>(std::addressof(value))),
          [](std::ostream& stream, const void* address) {
            const auto& operand = *static_cast<const T*>(address);
            if constexpr (PointerComparison && std::is_pointer_v<T> &&
                          !std::is_function_v<std::remove_pointer_t<T>>) {
              // Pointer comparisons must print addresses, never read buffers.
              stream << const_cast<const void*>(
                  static_cast<const volatile void*>(operand));
            } else if constexpr (std::is_same_v<T, std::nullptr_t>) {
              stream << "nullptr";
            } else if constexpr (std::is_same_v<T, char> ||
                                 std::is_same_v<T, signed char> ||
                                 std::is_same_v<T, unsigned char>) {
              PrintCheckCharacter(stream, static_cast<int>(operand));
            } else if constexpr (requires { stream << operand; }) {
              stream << operand;
            } else if constexpr (std::is_enum_v<T>) {
              stream << +static_cast<std::underlying_type_t<T>>(operand);
            } else {
              stream << "<unprintable>";
            }
          }};
}

// Scalars are passed by value, so bit-fields and static integral constants do
// not require reference binding/storage. Objects retain their value category
// without copying. All temporaries live through the complete macro statement.
template <class T>
  requires std::is_scalar_v<T>
constexpr T CheckOperand(T value) noexcept {
  return value;
}

template <class T>
  requires(!std::is_scalar_v<std::decay_t<T>>)
constexpr T&& CheckOperand(T&& value) noexcept {
  return std::forward<T>(value);
}

template <class Left, class Right, class Compare>
inline std::unique_ptr<CheckFailure> CheckComparison(Left&& left,
                                                     Right&& right,
                                                     Compare compare,
                                                     const char* expression,
                                                     const char* file,
                                                     int line,
                                                     const char* function) {
  if (!compare(std::forward<Left>(left), std::forward<Right>(right)))
      [[unlikely]] {
    constexpr bool pointers = (std::is_pointer_v<std::decay_t<Left>> ||
                               std::is_null_pointer_v<std::decay_t<Left>>) &&
                              (std::is_pointer_v<std::decay_t<Right>> ||
                               std::is_null_pointer_v<std::decay_t<Right>>);
    auto failure = MakeCheckFailure(expression, file, line, function);
    failure->AppendValues(BorrowCheckValue<pointers>(left),
                          BorrowCheckValue<pointers>(right));
    return failure;
  }
  return nullptr;
}
}  // namespace base::detail

#define BASE_CHECK(condition)                                             \
  while (auto base_internal_check_failure_ =                              \
             (condition) ? nullptr                                        \
                         : ::base::detail::MakeCheckFailure(              \
                               #condition, __FILE__, __LINE__, __func__)) \
  *base_internal_check_failure_

// Arguments are each evaluated once, with no specified left/right order.
// Successful comparisons do not format values or allocate diagnostic storage.
#define BASE_DETAIL_CHECK_OP(a, b, op)                                        \
  while (auto base_internal_check_failure_ = ::base::detail::CheckComparison( \
             ::base::detail::CheckOperand((a)),                               \
             ::base::detail::CheckOperand((b)),                               \
             [](auto&& left, auto&& right) -> decltype(auto) {                \
               return std::forward<decltype(left)>(left)                      \
                   op std::forward<decltype(right)>(right);                   \
             },                                                               \
             #a " " #op " " #b, __FILE__, __LINE__, __func__))                \
  *base_internal_check_failure_

// CHECK and its comparisons remain active in every build.
#define BASE_CHECK_EQ(a, b) BASE_DETAIL_CHECK_OP(a, b, ==)
#define BASE_CHECK_NE(a, b) BASE_DETAIL_CHECK_OP(a, b, !=)
#define BASE_CHECK_LT(a, b) BASE_DETAIL_CHECK_OP(a, b, <)
#define BASE_CHECK_LE(a, b) BASE_DETAIL_CHECK_OP(a, b, <=)
#define BASE_CHECK_GT(a, b) BASE_DETAIL_CHECK_OP(a, b, >)
#define BASE_CHECK_GE(a, b) BASE_DETAIL_CHECK_OP(a, b, >=)

#ifndef NDEBUG

#define BASE_DCHECK(condition) BASE_CHECK(condition)
#define BASE_DCHECK_EQ(a, b) BASE_CHECK_EQ(a, b)
#define BASE_DCHECK_NE(a, b) BASE_CHECK_NE(a, b)
#define BASE_DCHECK_LT(a, b) BASE_CHECK_LT(a, b)
#define BASE_DCHECK_LE(a, b) BASE_CHECK_LE(a, b)
#define BASE_DCHECK_GT(a, b) BASE_CHECK_GT(a, b)
#define BASE_DCHECK_GE(a, b) BASE_CHECK_GE(a, b)

#else
#define BASE_DCHECK(condition)                  \
  while (false && static_cast<bool>(condition)) \
  *::base::detail::MakeCheckFailure(#condition, __FILE__, __LINE__, __func__)

// Debug comparisons remain type-checked but do not evaluate either operand.
#define BASE_DCHECK_EQ(a, b) BASE_DCHECK((a) == (b))
#define BASE_DCHECK_NE(a, b) BASE_DCHECK((a) != (b))
#define BASE_DCHECK_LT(a, b) BASE_DCHECK((a) < (b))
#define BASE_DCHECK_LE(a, b) BASE_DCHECK((a) <= (b))
#define BASE_DCHECK_GT(a, b) BASE_DCHECK((a) > (b))
#define BASE_DCHECK_GE(a, b) BASE_DCHECK((a) >= (b))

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
