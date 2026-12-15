#include <winsock2.h>

#include <mswsock.h>

#include <utility>

#include "base/network/socket_completion.h"
#include "base/network/tcp_socket.h"

namespace base {

struct TcpSocket::Platform {
  using Operation = internal::SocketCompletion<Platform>;
  TcpSocket* socket = nullptr;
  LPFN_CONNECTEX connect_ex = nullptr;
  LPFN_ACCEPTEX accept_ex = nullptr;
  Operation connect;
  Operation accept;
  Operation send;
  Operation receive;
  size_t dispatching = 0;
  sockaddr_storage connect_peer{};
  SocketFd accepted = kInvalidSocketFd;
  // AcceptEx writes two native addresses, each with 16 extension bytes. A zero
  // initial-data length completes the accept without waiting for a first byte.
  alignas(sockaddr_storage)
      std::array<std::byte,
                 2 * (sizeof(sockaddr_storage) + 16)> accept_addresses;
  WSABUF send_buffer{};
  WSABUF receive_buffer{};
  DWORD receive_flags = 0;

  ~Platform() { TcpSocket::CloseHandle(accepted); }

  void Completed(Operation::Kind kind, int error, size_t bytes) {
    switch (kind) {
      case Operation::kConnect:
        if (!error && !socket->closing_ &&
            setsockopt(socket->fd_, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT,
                       nullptr, 0)) {
          error = WSAGetLastError();
        }
        socket->ConnectCompleted(error);
        break;
      case Operation::kAccept: {
        auto fd = std::exchange(accepted, kInvalidSocketFd);
        if (!error && !socket->closing_ && !socket->accept_cancelled_ &&
            setsockopt(fd, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                       reinterpret_cast<const char*>(&socket->fd_),
                       sizeof(SOCKET))) {
          error = WSAGetLastError();
        }
        socket->AcceptCompleted(error, fd);
        break;
      }
      case Operation::kSend:
        socket->SendCompleted(error, bytes);
        break;
      case Operation::kReceive:
        socket->ReceiveCompleted(error, bytes);
        break;
    }
  }

  void Close() { socket->Close(); }

  void AfterCompletion() {
    if (socket->receive_ready_ && !socket->closing_ && !dispatching &&
        !socket->pumping_ && !socket->pump_task_.IsPending()) {
      // Pump may release the socket. Do not access the platform afterwards.
      socket->Pump();
    } else if (socket->closing_ || socket->receive_ready_) {
      socket->Notify();
    }
  }
};

void TcpSocket::PlatformDeleter::operator()(Platform* platform) const noexcept {
  delete platform;
}

Status TcpSocket::PlatformInitialize() {
  platform_ = std::unique_ptr<Platform, PlatformDeleter>(new Platform);
  auto& n = *platform_;
  n.socket = this;
  n.connect.Initialize(n, Platform::Operation::kConnect);
  n.accept.Initialize(n, Platform::Operation::kAccept);
  n.send.Initialize(n, Platform::Operation::kSend);
  n.receive.Initialize(n, Platform::Operation::kReceive);
  if (completion_loop_) {
    DWORD returned = 0;
    GUID connect_id = WSAID_CONNECTEX;
    GUID accept_id = WSAID_ACCEPTEX;
    WSAIoctl(fd_, SIO_GET_EXTENSION_FUNCTION_POINTER, &connect_id,
             sizeof(connect_id), &n.connect_ex, sizeof(n.connect_ex), &returned,
             nullptr, nullptr);
    WSAIoctl(fd_, SIO_GET_EXTENSION_FUNCTION_POINTER, &accept_id,
             sizeof(accept_id), &n.accept_ex, sizeof(n.accept_ex), &returned,
             nullptr, nullptr);
    if (!n.connect_ex || !n.accept_ex) {
      if (options_.native_completion == SocketFeature::kRequired) {
        return UnimplementedError(
            "TCP native connect/accept extensions unavailable");
      }
      // No I/O has been submitted: choose readiness for the entire socket.
      completion_loop_ = nullptr;
      capabilities_.native_completion = false;
    } else {
      // Native TCP operations use IOCP exclusively. No waiter needs the
      // implicit event on the socket handle. Failure leaves IOCP unchanged.
      SetFileCompletionNotificationModes(reinterpret_cast<HANDLE>(fd_),
                                         FILE_SKIP_SET_EVENT_ON_HANDLE);
    }
  }
  return {};
}

TcpSocket::IoResult TcpSocket::TryConnect(const SocketAddress& peer) {
  auto& n = *platform_;
  n.connect_peer = peer.ToNative();
  if (completion_loop_) {
    n.connect.completion.overlapped = {};
    DWORD bytes = 0;
    const BOOL result =
        n.connect_ex(fd_, reinterpret_cast<sockaddr*>(&n.connect_peer),
                     static_cast<int>(peer.native_size()), nullptr, 0, &bytes,
                     &n.connect.completion.overlapped);
    const int error = result ? 0 : WSAGetLastError();
    if (result || error == WSA_IO_PENDING) {
      n.connect.pending = true;
      return {IoResult::kPending};
    }
    return {IoResult::kComplete, error};
  }
  if (!::connect(fd_, reinterpret_cast<sockaddr*>(&n.connect_peer),
                 static_cast<int>(peer.native_size()))) {
    return {};
  }
  const int error = WSAGetLastError();
  return {
      error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY
          ? IoResult::kBlocked
          : IoResult::kComplete,
      error};
}

TcpSocket::IoResult TcpSocket::FinishConnect() {
  int error = 0;
  int length = sizeof(error);
  if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                 &length)) {
    error = WSAGetLastError();
  }
  if (error) {
    return {IoResult::kComplete, error};
  }
  sockaddr_storage peer;
  length = sizeof(peer);
  if (getpeername(fd_, reinterpret_cast<sockaddr*>(&peer), &length)) {
    return {IoResult::kComplete, WSAGetLastError()};
  }
  return {};
}

TcpSocket::IoResult TcpSocket::TryAccept() {
  auto& n = *platform_;
  if (completion_loop_) {
    BASE_DCHECK(n.accepted == kInvalidSocketFd && !n.accept.pending);
    n.accepted = WSASocketW(options_.address_family, SOCK_STREAM, IPPROTO_TCP,
                            nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (n.accepted == kInvalidSocketFd) {
      return {IoResult::kComplete, WSAGetLastError()};
    }
    n.accept.completion.overlapped = {};
    DWORD bytes = 0;
    const BOOL result = n.accept_ex(fd_, n.accepted, n.accept_addresses.data(),
                                    0, sizeof(sockaddr_storage) + 16,
                                    sizeof(sockaddr_storage) + 16, &bytes,
                                    &n.accept.completion.overlapped);
    const int error = result ? 0 : WSAGetLastError();
    if (result || error == WSA_IO_PENDING) {
      n.accept.pending = true;
      return {IoResult::kPending};
    }
    CloseHandle(std::exchange(n.accepted, kInvalidSocketFd));
    return {IoResult::kComplete, error};
  }
  accepted_ = ::accept(fd_, nullptr, nullptr);
  if (accepted_ != kInvalidSocketFd) {
    return {};
  }
  const int error = WSAGetLastError();
  return {error == WSAEWOULDBLOCK ? IoResult::kBlocked : IoResult::kComplete,
          error};
}

TcpSocket::IoResult TcpSocket::TrySend(ConstBuffer bytes) {
  auto& n = *platform_;
  BASE_DCHECK(!n.send.pending);
  n.send_buffer = {
      static_cast<ULONG>(bytes.size()),
      reinterpret_cast<char*>(const_cast<std::byte*>(bytes.data()))};
  n.send.completion.overlapped = {};
  DWORD sent = 0;
  const int result = WSASend(
      fd_, &n.send_buffer, 1, completion_loop_ ? nullptr : &sent, 0,
      completion_loop_ ? &n.send.completion.overlapped : nullptr, nullptr);
  const int error = result ? WSAGetLastError() : 0;
  if (completion_loop_ && (!result || error == WSA_IO_PENDING)) {
    n.send.pending = true;
    return {IoResult::kPending};
  }
  return {error == WSAEWOULDBLOCK ? IoResult::kBlocked : IoResult::kComplete,
          error, sent};
}

TcpSocket::IoResult TcpSocket::TryReceive() {
  auto& n = *platform_;
  BASE_DCHECK(!n.receive.pending);
  n.receive_buffer = {static_cast<ULONG>(receive_buffer_.size()),
                      reinterpret_cast<char*>(receive_buffer_.data())};
  n.receive_flags = 0;
  n.receive.completion.overlapped = {};
  DWORD received = 0;
  const int result = WSARecv(
      fd_, &n.receive_buffer, 1, completion_loop_ ? nullptr : &received,
      &n.receive_flags,
      completion_loop_ ? &n.receive.completion.overlapped : nullptr, nullptr);
  const int error = result ? WSAGetLastError() : 0;
  if (completion_loop_ && (!result || error == WSA_IO_PENDING)) {
    n.receive.pending = true;
    return {IoResult::kPending};
  }
  return {error == WSAEWOULDBLOCK ? IoResult::kBlocked : IoResult::kComplete,
          error, received};
}

int TcpSocket::PlatformShutdownWrite() {
  return ::shutdown(fd_, SD_SEND) ? WSAGetLastError() : 0;
}

void TcpSocket::PlatformCancelAccept() {
  if (platform_) {
    platform_->accept.Cancel(fd_);
  }
}

void TcpSocket::PlatformCancelSend() {
  if (platform_) {
    platform_->send.Cancel(fd_);
  }
}

void TcpSocket::PlatformCancelReceive() {
  if (platform_) {
    platform_->receive.Cancel(fd_);
  }
}

bool TcpSocket::NativePending() const {
  return platform_ && (platform_->dispatching || ConnectPending() ||
                       AcceptPending() || SendPending() || ReceivePending());
}

bool TcpSocket::ConnectPending() const {
  return platform_ && platform_->connect.pending;
}

bool TcpSocket::AcceptPending() const {
  return platform_ && platform_->accept.pending;
}

bool TcpSocket::SendPending() const {
  return platform_ && platform_->send.pending;
}

bool TcpSocket::ReceivePending() const {
  return platform_ && platform_->receive.pending;
}

}  // namespace base
