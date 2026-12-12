#include "base/network/socket.h"
#include "base/logging.h"

#ifdef _WIN32
#include "base/iocp_event_loop.h"
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#endif

namespace base {

Status Socket::Bind(const SocketAddress& address) {
  CheckThread();
  if (bound_ || closing_ || closed_) {
    return FailedPreconditionError("cannot bind socket");
  }
  if (address.host().family() != options_.address_family) {
    return InvalidArgumentError("bind address family mismatch");
  }
  auto status = BindNative(address);
  bound_ = status.ok();
  if (bound_) {
    LogLifecycle("bound");
  }
  return status;
}

StatusOr<SocketAddress> Socket::LocalAddress() const {
  CheckThread();
  if (!bound_) {
    return FailedPreconditionError("socket is not bound");
  }
  return local_;
}

Status Socket::WaitClosed(CloseCallback callback) {
  CheckThread();
  if (!callback) {
    return InvalidArgumentError("empty close callback");
  }
  if (close_callback_) {
    return FailedPreconditionError("socket close waiter already registered");
  }
  if (closed_) {
    PostCloseCallback(std::move(callback));
  } else {
    close_callback_ = std::move(callback);
  }
  return {};
}

Socket::Socket(EventLoop& loop, const SocketOptions& options)
    : loop_(loop), owner_(std::this_thread::get_id()), options_(options) {
  LogLifecycle("construct");
}

Socket::~Socket() noexcept {
  BASE_CHECK(owner_ == std::this_thread::get_id());
  BASE_CHECK(closed_ && fd_ == kInvalidSocketFd && !registered_ &&
             !close_callback_);
#ifdef _WIN32
  if (started_winsock_) {
    WSACleanup();
  }
#endif
  LogLifecycle("destroy");
}

void Socket::LogLifecycle(const char* event) const noexcept {
  LOGI("Socket {} {} fd={}", static_cast<const void*>(this), event,
       static_cast<intptr_t>(fd_));
}

Status Socket::PlatformOpen(Type transport, SocketFd adopted) {
  fd_ = adopted;
  const int type = transport == Type::kTcp ? SOCK_STREAM : SOCK_DGRAM;
  const int protocol = transport == Type::kTcp ? IPPROTO_TCP : IPPROTO_UDP;
  if ((options_.address_family != AF_INET &&
       options_.address_family != AF_INET6) ||
      options_.receive_buffer_size <= 0 || options_.send_buffer_size <= 0) {
    return InvalidArgumentError("invalid socket options");
  }
#ifdef _WIN32
  WSADATA data;
  if (const int error = WSAStartup(MAKEWORD(2, 2), &data)) {
    return SocketError(error, "WSAStartup");
  }
  started_winsock_ = true;
  completion_loop_ = options_.native_completion == SocketFeature::kDisabled
                         ? nullptr
                         : dynamic_cast<IocpEventLoop*>(&loop_);
  capabilities_.native_completion = completion_loop_ != nullptr;
  if (!completion_loop_ &&
      options_.native_completion == SocketFeature::kRequired) {
    return UnimplementedError("native completion requires an IOCP loop");
  }
  if (fd_ == kInvalidSocketFd) {
    fd_ = WSASocketW(options_.address_family, type, protocol, nullptr, 0,
                     WSA_FLAG_OVERLAPPED);
  }
  if (fd_ == kInvalidSocketFd) {
    return SocketError(WSAGetLastError(), "WSASocket");
  }
  if (adopted != kInvalidSocketFd && WSAEventSelect(fd_, nullptr, 0)) {
    return SocketError(WSAGetLastError(), "clear inherited socket events");
  }
  if (!SetHandleInformation(reinterpret_cast<HANDLE>(fd_), HANDLE_FLAG_INHERIT,
                            0)) {
    return SocketError(GetLastError(), "SetHandleInformation");
  }
  u_long nonblocking = 1;
  if (ioctlsocket(fd_, FIONBIO, &nonblocking)) {
    return SocketError(WSAGetLastError(), "FIONBIO");
  }
  using NativeLength = int;
  auto last_error = [] { return WSAGetLastError(); };
#else
  if (options_.native_completion == SocketFeature::kRequired) {
    return UnimplementedError("native completion is unavailable");
  }
  if (fd_ == kInvalidSocketFd) {
    fd_ = ::socket(options_.address_family, type, protocol);
  }
  if (fd_ < 0) {
    return SocketError(errno, "socket");
  }
  if (fcntl(fd_, F_SETFL, O_NONBLOCK) || fcntl(fd_, F_SETFD, FD_CLOEXEC)) {
    return SocketError(errno, "fcntl");
  }
  using NativeLength = socklen_t;
  auto last_error = [] { return errno; };
#endif
  auto set = [&](int level, int option, int value) {
    return setsockopt(fd_, level, option, reinterpret_cast<const char*>(&value),
                      sizeof(value));
  };
  if (adopted == kInvalidSocketFd && options_.address_family == AF_INET6 &&
      set(IPPROTO_IPV6, IPV6_V6ONLY, options_.ipv6_only)) {
    return SocketError(last_error(), "IPV6_V6ONLY");
  }
  if (transport == Type::kTcp &&
      (set(IPPROTO_TCP, TCP_NODELAY, options_.tcp_no_delay) ||
       set(SOL_SOCKET, SO_KEEPALIVE, options_.keep_alive))) {
    return SocketError(last_error(), "TCP socket options");
  }
  for (auto [option, value] :
       {std::pair{SO_RCVBUF, options_.receive_buffer_size},
        std::pair{SO_SNDBUF, options_.send_buffer_size}}) {
    if (set(SOL_SOCKET, option, value)) {
      return SocketError(last_error(), "socket buffer size");
    }
  }
  NativeLength length = sizeof(int);
  getsockopt(fd_, SOL_SOCKET, SO_RCVBUF,
             reinterpret_cast<char*>(&capabilities_.receive_buffer_size),
             &length);
  length = sizeof(int);
  getsockopt(fd_, SOL_SOCKET, SO_SNDBUF,
             reinterpret_cast<char*>(&capabilities_.send_buffer_size), &length);
#ifdef _WIN32
  if (completion_loop_) {
    return completion_loop_->AssociateHandle(reinterpret_cast<HANDLE>(fd_));
  }
#endif
  return {};
}

Status Socket::EnableOption(SocketFeature feature,
                            int level,
                            int option,
                            bool& available,
                            bool supported) {
  if (feature == SocketFeature::kDisabled) {
    return {};
  }
  const int value = 1;
  available =
      supported && option >= 0 &&
      setsockopt(fd_, level, option, reinterpret_cast<const char*>(&value),
                 sizeof(value)) == 0;
  if (!available && feature == SocketFeature::kRequired) {
    return UnimplementedError("required socket option unavailable");
  }
  return {};
}

Status Socket::BindNative(const SocketAddress& address) {
#ifdef _WIN32
  using NativeLength = int;
  auto last_error = [] { return WSAGetLastError(); };
#else
  using NativeLength = socklen_t;
  auto last_error = [] { return errno; };
#endif
  auto native = address.ToNative();
  if (::bind(fd_, reinterpret_cast<const sockaddr*>(&native),
             static_cast<NativeLength>(address.native_size()))) {
    return SocketError(last_error(), "bind");
  }
  return RefreshLocalAddress();
}

Status Socket::RefreshLocalAddress() {
  auto address = NativeAddress(false);
  if (!address.ok()) {
    return address.status();
  }
  local_ = *address;
  return {};
}

StatusOr<SocketAddress> Socket::NativeAddress(bool peer) const {
  sockaddr_storage native{};
#ifdef _WIN32
  using NativeLength = int;
  auto last_error = [] { return WSAGetLastError(); };
#else
  using NativeLength = socklen_t;
  auto last_error = [] { return errno; };
#endif
  NativeLength length = sizeof(native);
  const int result =
      peer ? getpeername(fd_, reinterpret_cast<sockaddr*>(&native), &length)
           : getsockname(fd_, reinterpret_cast<sockaddr*>(&native), &length);
  if (result) {
    return SocketError(last_error(), peer ? "getpeername" : "getsockname");
  }
  return SocketAddress::FromNative(reinterpret_cast<sockaddr*>(&native),
                                   length);
}

Status Socket::RegisterReadiness(SocketEventMask events) {
  auto status = loop_.RegisterSocket(fd_, events, this);
  registered_ = status.ok();
  return status;
}

void Socket::CloseNative() {
  if (registered_) {
    BASE_CHECK(loop_.UnregisterSocket(fd_).ok());
    registered_ = false;
  }
  if (fd_ != kInvalidSocketFd) {
    CloseHandle(fd_);
    fd_ = kInvalidSocketFd;
  }
}

void Socket::CompleteClose() {
  BASE_CHECK(!closed_ && fd_ == kInvalidSocketFd && !registered_);
  closed_ = true;
  LogLifecycle("closed");
  if (close_callback_) {
    PostCloseCallback(std::move(close_callback_));
  }
}

void Socket::CloseHandle(SocketFd fd) {
  if (fd == kInvalidSocketFd) {
    return;
  }
#ifdef _WIN32
  BASE_CHECK(closesocket(fd) == 0);
#else
  const int result = ::close(fd);
  BASE_CHECK(result == 0 || errno == EINTR);
#endif
}

void Socket::PostCloseCallback(CloseCallback callback) {
  auto task = loop_.PostTask(
      [callback = std::move(callback), result = close_status_]() mutable {
        callback(std::move(result));
      });
  BASE_CHECK(task.IsValid());
  task.Detach();
}

Status Socket::MakeSocketError(int error, const char* operation) {
#ifdef _WIN32
  StatusCode code = StatusCode::kUnknown;
  switch (error) {
    case ERROR_OPERATION_ABORTED:
      code = StatusCode::kCancelled;
      break;
    case WSAEINVAL:
      code = StatusCode::kInvalidArgument;
      break;
    case WSAEMSGSIZE:
    case ERROR_MORE_DATA:
      code = StatusCode::kOutOfRange;
      break;
    case WSAENOBUFS:
      code = StatusCode::kResourceExhausted;
      break;
    case WSAEWOULDBLOCK:
      code = StatusCode::kUnavailable;
      break;
    case WSAEOPNOTSUPP:
    case WSAENOPROTOOPT:
      code = StatusCode::kUnimplemented;
      break;
    case WSAEACCES:
      code = StatusCode::kPermissionDenied;
      break;
    case WSAEADDRINUSE:
      code = StatusCode::kAlreadyExists;
      break;
  }
  return Status(code, std::string(operation) + ": Winsock error " +
                          std::to_string(error));
#else
  return ErrnoToStatus(error, operation);
#endif
}

}  // namespace base
