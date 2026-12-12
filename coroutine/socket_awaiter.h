#ifndef BASE_COROUTINE_SOCKET_AWAITER_H_
#define BASE_COROUTINE_SOCKET_AWAITER_H_

#include <corral/defs.h>

#include <type_traits>
#include <utility>

#include "base/check.h"
#include "base/status.h"

namespace base {
namespace coro {

// Owner-thread completion storage shared by transport awaiters. No allocation,
// reference counting, virtual dispatch or separate registered flag: a nonempty
// continuation means a completion still owns this awaiter's lifetime.
template <class Result>
class SocketAwaiter {
 public:
  SocketAwaiter(const SocketAwaiter&) = delete;

  // Registration belongs in the transport's await_suspend, even for ready I/O.
  bool await_ready() const noexcept { return false; }

  // Transfers the result; views inside it retain the transport's lifetime
  // rules.
  Result await_resume() { return std::move(result_); }

  // Data operations may be skipped before registration. Close overrides this:
  // cancellation must not skip the close-and-drain operation.
  std::true_type await_early_cancel() noexcept { return {}; }

 protected:
  SocketAwaiter() = default;

  // Only unregistered awaiters may move; callbacks capture the awaiter address.
  SocketAwaiter(SocketAwaiter&& other) noexcept {
    BASE_CHECK(!other.continuation_);
  }

  ~SocketAwaiter() { BASE_CHECK(!continuation_); }

  // Set only after successful admission, which guarantees deferred completion.
  void Register(corral::Handle continuation) noexcept {
    BASE_CHECK(!continuation_ && continuation);
    continuation_ = continuation;
  }

  // Clear before resuming: the coroutine may immediately destroy this object.
  // Never touch this awaiter after continuation.resume().
  void Complete(Result&& result) {
    result_ = std::move(result);
    auto continuation = std::exchange(continuation_, {});
    BASE_CHECK(continuation);
    continuation.resume();
  }

  // Use only after cancellation confirms that no native callback remains.
  void Cancelled() noexcept { continuation_ = {}; }

  Result result_;

 private:
  corral::Handle continuation_{};
};

// SocketType supplies Close and inherits Socket::WaitClosed. Static calls let
// UDP and TCP share drain semantics; the concrete final type devirtualizes
// Close.
template <class SocketType>
class SocketCloseAwaiter : public SocketAwaiter<Status> {
 public:
  // Borrow only; the caller owns the socket through final completion.
  explicit SocketCloseAwaiter(SocketType& socket) : socket_(socket) {}

  SocketCloseAwaiter(SocketCloseAwaiter&&) noexcept = default;

  // Register before initiating close. Rejection does not certify safe deletion.
  bool await_suspend(corral::Handle continuation) {
    result_ = socket_.WaitClosed(
        [this](Status result) { Complete(std::move(result)); });
    if (!result_.ok()) {
      return false;
    }
    Register(continuation);
    socket_.Close();
    return true;
  }

  // Cancellation cannot abandon OS operations or borrowed payload storage.
  bool await_early_cancel() noexcept { return false; }

  bool await_cancel(corral::Handle) noexcept { return false; }

  // Report close errors; successful drain allows cancellation to propagate.
  bool await_must_resume() const noexcept { return !result_.ok(); }

 private:
  SocketType& socket_;
};

}  // namespace coro
}  // namespace base

#endif  // BASE_COROUTINE_SOCKET_AWAITER_H_
