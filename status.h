#ifndef BASE_STATUS_H_
#define BASE_STATUS_H_

#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

namespace base {
enum class StatusCode {
  kOk = 0,
  kCancelled,
  kUnknown,
  kInvalidArgument,
  kDeadlineExceeded,
  kNotFound,
  kAlreadyExists,
  kPermissionDenied,
  kResourceExhausted,
  kFailedPrecondition,
  kAborted,
  kOutOfRange,
  kUnimplemented,
  kInternal,
  kUnavailable,
  kDataLoss,
  kUnauthenticated
};

// A successful status never owns a diagnostic message. Update keeps the first
// error so cleanup failures do not hide the original operation's failure.
class [[nodiscard]] Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string_view message) : code_(code) {
    if (!ok() && !message.empty()) {
      message_ = std::make_unique<std::string>(message);
    }
  }
  Status(const Status& other) : Status(other.code(), other.message()) {}
  Status(Status&&) noexcept = default;
  Status& operator=(Status&&) noexcept = default;
  Status& operator=(const Status& other) {
    if (this != &other) {
      Status copy(other);
      *this = std::move(copy);
    }
    return *this;
  }
  bool ok() const noexcept { return code_ == StatusCode::kOk; }
  StatusCode code() const noexcept { return code_; }
  std::string_view message() const noexcept {
    return message_ ? std::string_view(*message_) : std::string_view{};
  }
  std::string ToString() const;
  void Update(const Status& other) {
    if (ok() && !other.ok()) {
      *this = other;
    }
  }
  void Update(Status&& other) {
    if (ok() && !other.ok()) {
      *this = std::move(other);
    }
  }
  friend bool operator==(const Status& a, const Status& b) {
    return a.code() == b.code() && a.message() == b.message();
  }
  friend std::ostream& operator<<(std::ostream& out, const Status& status) {
    return out << status.ToString();
  }

 private:
  StatusCode code_ = StatusCode::kOk;
  // Keep successful returns small: no string construction or allocation on the
  // event-loop hot path. Error diagnostics are owned and copied on demand.
  std::unique_ptr<std::string> message_;
};

inline Status OkStatus() {
  return {};
}
#define BASE_STATUS_HELPER(Name)                        \
  inline Status Name##Error(std::string_view message) { \
    return Status(StatusCode::k##Name, message);        \
  }                                                     \
  inline bool Is##Name(const Status& status) noexcept { \
    return status.code() == StatusCode::k##Name;        \
  }
BASE_STATUS_HELPER(Cancelled)
BASE_STATUS_HELPER(Unknown)
BASE_STATUS_HELPER(InvalidArgument)
BASE_STATUS_HELPER(DeadlineExceeded)
BASE_STATUS_HELPER(NotFound)
BASE_STATUS_HELPER(AlreadyExists)
BASE_STATUS_HELPER(PermissionDenied)
BASE_STATUS_HELPER(ResourceExhausted)
BASE_STATUS_HELPER(FailedPrecondition)
BASE_STATUS_HELPER(Aborted)
BASE_STATUS_HELPER(OutOfRange)
BASE_STATUS_HELPER(Unimplemented)
BASE_STATUS_HELPER(Internal)
BASE_STATUS_HELPER(Unavailable)
BASE_STATUS_HELPER(DataLoss)
BASE_STATUS_HELPER(Unauthenticated)
#undef BASE_STATUS_HELPER

StatusCode ErrnoToStatusCode(int error) noexcept;
Status ErrnoToStatus(int error, std::string_view operation);
}  // namespace base
#endif
