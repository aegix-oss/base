#ifndef BASE_COROUTINE_TCP_AWAITER_H_
#define BASE_COROUTINE_TCP_AWAITER_H_

#include "base/coroutine/socket_awaiter.h"
#include "base/network/tcp_socket.h"

namespace base {
namespace coro {

// All awaiters borrow their socket through completion/cancellation retirement.
// Constructors do not start I/O; only unregistered awaiters may be moved.
class TcpConnectAwaiter : public SocketAwaiter<Status> {
 public:
  TcpConnectAwaiter(TcpSocket& socket, const SocketAddress& peer)
      : socket_(socket), peer_(peer) {}

  TcpConnectAwaiter(TcpConnectAwaiter&&) noexcept = default;

  // Register one deferred connect completion. Native cancellation closes the
  // connection attempt; a connection that already succeeded remains observable.
  bool await_suspend(corral::Handle continuation);
  bool await_cancel(corral::Handle) noexcept;

  bool await_must_resume() const noexcept { return !IsCancelled(result_); }

 private:
  TcpSocket& socket_;
  SocketAddress peer_;
};

class TcpAcceptAwaiter : public SocketAwaiter<TcpSocket::AcceptResult> {
 public:
  explicit TcpAcceptAwaiter(TcpSocket& socket) : socket_(socket) {}

  TcpAcceptAwaiter(TcpAcceptAwaiter&&) noexcept = default;

  // Transfer the accepted socket to await_resume. Cancelling this wait leaves
  // the listener usable; any native accepted handle is retired before return.
  bool await_suspend(corral::Handle continuation);
  bool await_cancel(corral::Handle) noexcept;

  bool await_must_resume() const noexcept {
    return result_.ok() || !IsCancelled(result_.status());
  }

 private:
  TcpSocket& socket_;
};

class TcpSendAwaiter : public SocketAwaiter<SocketTransferResult> {
 public:
  TcpSendAwaiter(TcpSocket& socket, ConstBuffer bytes)
      : socket_(socket), bytes_(bytes) {}

  TcpSendAwaiter(TcpSendAwaiter&&) noexcept = default;

  // Await the entire range. Cancellation waits for any native write and reports
  // a transferred prefix so callers do not accidentally duplicate stream bytes.
  bool await_suspend(corral::Handle continuation);
  bool await_cancel(corral::Handle) noexcept;

  bool await_must_resume() const noexcept {
    return result_.bytes != 0 || !IsCancelled(result_.status);
  }

 private:
  TcpSocket& socket_;
  ConstBuffer bytes_;
  TcpSocket::SendOperation* operation_ = nullptr;
};

class TcpReceiveAwaiter : public SocketAwaiter<TcpSocket::ReceiveResult> {
 public:
  explicit TcpReceiveAwaiter(TcpSocket& socket) : socket_(socket) {}

  TcpReceiveAwaiter(TcpReceiveAwaiter&&) noexcept = default;

  // One borrowed chunk; an empty successful view is EOF. A completed read wins
  // cancellation so that already consumed stream bytes are not silently lost.
  bool await_suspend(corral::Handle continuation);
  bool await_cancel(corral::Handle) noexcept;

  bool await_must_resume() const noexcept {
    return result_.ok() || !IsCancelled(result_.status());
  }

 private:
  TcpSocket& socket_;
};

}  // namespace coro
}  // namespace base

#endif  // BASE_COROUTINE_TCP_AWAITER_H_
