#ifndef BASE_STATUSOR_H_
#define BASE_STATUSOR_H_

#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "base/check.h"
#include "base/status.h"

namespace base {
// Owns either a value or an error. Default construction is UNKNOWN. An OK
// status supplied without a value becomes INTERNAL. value() throws on error;
// unchecked pointer/dereference access terminates on error in every build.
// A moved-from successful result still contains a valid, moved-from T.
template <class T>
class [[nodiscard]] StatusOr {
  static_assert(std::is_object_v<T> && !std::is_array_v<T>);

 public:
  StatusOr() = default;
  StatusOr(Status error)
      : error_(error.ok() ? InternalError(
                                "StatusOr constructed from OK without a value")
                          : std::move(error)) {}
  template <class U = T>
    requires(!std::is_same_v<std::remove_cvref_t<U>, StatusOr> &&
             !std::is_same_v<std::remove_cvref_t<U>, Status> &&
             std::is_constructible_v<T, U&&>)
  StatusOr(U&& value) : value_(std::in_place, std::forward<U>(value)) {}

  bool ok() const noexcept { return value_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }
  const Status& status() const noexcept {
    static const Status success;
    return ok() ? success : error_;
  }
  T& value() & {
    CheckValue();
    return *value_;
  }
  const T& value() const& {
    CheckValue();
    return *value_;
  }
  T&& value() && {
    CheckValue();
    return std::move(*value_);
  }
  const T&& value() const&& {
    CheckValue();
    return std::move(*value_);
  }
  T& operator*() & {
    BASE_CHECK(ok());
    return *value_;
  }
  const T& operator*() const& {
    BASE_CHECK(ok());
    return *value_;
  }
  T&& operator*() && {
    BASE_CHECK(ok());
    return std::move(*value_);
  }
  const T&& operator*() const&& {
    BASE_CHECK(ok());
    return std::move(*value_);
  }
  T* operator->() { return &**this; }
  const T* operator->() const { return &**this; }

 private:
  void CheckValue() const {
    if (!ok()) {
      throw std::logic_error(error_.ToString());
    }
  }
  // error_ always remains non-OK, even in a value-holding or moved-from
  // result. This also keeps the error invariant if T assignment throws.
  std::optional<T> value_;
  Status error_ = UnknownError({});
};
}  // namespace base
#endif
