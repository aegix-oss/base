#include "base/network/tcp_socket.h"

#include <sys/socket.h>
#include <cerrno>

namespace base {

// No outstanding native operation storage is needed by readiness backends.
struct TcpSocket::Platform {};

void TcpSocket::PlatformDeleter::operator()(Platform* platform) const noexcept {
  delete platform;
}

Status TcpSocket::PlatformInitialize() {
#ifdef SO_NOSIGPIPE
  const int enabled = 1;
  if (setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) {
    return SocketError(errno, "SO_NOSIGPIPE");
  }
#endif
  return {};
}

TcpSocket::IoResult TcpSocket::TryConnect(const SocketAddress& peer) {
  auto address = peer.ToNative();
  const int result = ::connect(fd_, reinterpret_cast<sockaddr*>(&address),
                               static_cast<socklen_t>(peer.native_size()));
  if (!result) {
    return {};
  }
  const int error = errno;
  // EINTR does not establish failure of a nonblocking connection attempt;
  // inspect SO_ERROR on subsequent writable readiness, without connect retries.
  return {error == EINPROGRESS || error == EALREADY || error == EINTR
              ? IoResult::kBlocked
              : IoResult::kComplete,
          error};
}

TcpSocket::IoResult TcpSocket::FinishConnect() {
  int error = 0;
  socklen_t length = sizeof(error);
  if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &length)) {
    error = errno;
  }
  if (error) {
    return {IoResult::kComplete, error};
  }
  // A watch installed just before connect can contain an older writable/HUP
  // edge. SO_ERROR==0 alone is not proof that this attempt has connected yet.
  sockaddr_storage peer;
  length = sizeof(peer);
  if (getpeername(fd_, reinterpret_cast<sockaddr*>(&peer), &length)) {
    error = errno;
    return {error == ENOTCONN ? IoResult::kBlocked : IoResult::kComplete,
            error};
  }
  return {};
}

TcpSocket::IoResult TcpSocket::TryAccept() {
  SocketFd accepted;
  do {
    accepted = ::accept(fd_, nullptr, nullptr);
  } while (accepted < 0 && errno == EINTR);
  if (accepted >= 0) {
    accepted_ = accepted;
    return {};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK ? IoResult::kBlocked
                                                  : IoResult::kComplete,
          error};
}

TcpSocket::IoResult TcpSocket::TrySend(ConstBuffer bytes) {
  ssize_t count;
  do {
    count = ::send(fd_, bytes.data(), bytes.size(),
#ifdef MSG_NOSIGNAL
                   MSG_NOSIGNAL |
#endif
                       MSG_DONTWAIT);
  } while (count < 0 && errno == EINTR);
  if (count >= 0) {
    return {IoResult::kComplete, 0, static_cast<size_t>(count)};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK ? IoResult::kBlocked
                                                  : IoResult::kComplete,
          error};
}

TcpSocket::IoResult TcpSocket::TryReceive() {
  ssize_t count;
  do {
    count = ::recv(fd_, receive_buffer_.data(), receive_buffer_.size(),
                   MSG_DONTWAIT);
  } while (count < 0 && errno == EINTR);
  if (count >= 0) {
    return {IoResult::kComplete, 0, static_cast<size_t>(count)};
  }
  const int error = errno;
  return {error == EAGAIN || error == EWOULDBLOCK ? IoResult::kBlocked
                                                  : IoResult::kComplete,
          error};
}

int TcpSocket::PlatformShutdownWrite() {
  return ::shutdown(fd_, SHUT_WR) ? errno : 0;
}

}  // namespace base
