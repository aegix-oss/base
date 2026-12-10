#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <type_traits>

#include "base/statusor.h"

#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

struct FailingCopy {
  FailingCopy() = default;
  FailingCopy(const FailingCopy&) { throw 1; }
  FailingCopy& operator=(const FailingCopy&) { throw 1; }
  FailingCopy(FailingCopy&&) noexcept = default;
  FailingCopy& operator=(FailingCopy&&) noexcept = default;
};
struct Parent {
  virtual ~Parent() = default;
};
struct Child : Parent {};

int main() {
  using namespace base;
  Status status;
  CHECK(status.ok() && status.message().empty());
  status.Update(NotFoundError("first"));
  status.Update(InternalError("second"));
  CHECK(IsNotFound(status) && status.message() == "first");
  CHECK(status.ToString() == "NOT_FOUND: first");
  CHECK(Status(StatusCode::kOk, "ignored").message().empty());
  CHECK(ErrnoToStatus(0, "ignored").ok());
  CHECK(IsInvalidArgument(ErrnoToStatus(EINVAL, "open")));
  CHECK(IsNotFound(ErrnoToStatus(ENOENT, "open")));
  CHECK(IsResourceExhausted(ErrnoToStatus(ENOMEM, "allocate")));
  CHECK(IsUnavailable(ErrnoToStatus(EAGAIN, "read")));
  CHECK(IsPermissionDenied(ErrnoToStatus(EACCES, "open")));
  CHECK(IsUnknown(ErrnoToStatus(123456789, "unknown")));

  StatusOr<int> unset;
  CHECK(!unset.ok() && IsUnknown(unset.status()));
  StatusOr<int> invalid = OkStatus();
  CHECK(!invalid.ok() && IsInternal(invalid.status()));
  StatusOr<int> value = 42;
  CHECK(value.ok() && value.status().ok() && *value == 42);
  value = StatusOr<int>(NotFoundError("missing"));
  CHECK(!value.ok());
  try {
    (void)value.value();
    CHECK(false);
  } catch (const std::logic_error&) {
  }
  value = StatusOr<int>(43);
  CHECK(value.value() == 43);
  auto copy = value;
  CHECK(copy.value() == 43);
  StatusOr<std::unique_ptr<int>> owned = std::make_unique<int>(7);
  static_assert(!std::is_copy_constructible_v<decltype(owned)>);
  static_assert(!std::is_copy_assignable_v<decltype(owned)>);
  static_assert(std::is_move_constructible_v<decltype(owned)>);
  auto moved = std::move(owned);
  CHECK(**moved == 7 && owned.ok() && !*owned);
  auto pointer = std::move(moved).value();
  CHECK(*pointer == 7);
  StatusOr<std::unique_ptr<Parent>> polymorphic = std::make_unique<Child>();
  CHECK(polymorphic.ok());
  StatusOr<FailingCopy> failed = InternalError("kept");
  StatusOr<FailingCopy> source = FailingCopy{};
  try {
    failed = source;
    CHECK(false);
  } catch (int) {
  }
  CHECK(!failed.ok() && !failed.status().ok());
  std::cout << "status invariants and move-only values passed\n";
}
