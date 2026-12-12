#include "base/win32_socket_events.h"

#include <string>

#include "base/logging.h"

namespace base {
namespace internal {

long SocketNetworkEvents(SocketEventMask events) {
  if (!events) {
    return 0;
  }
  long mask = FD_CLOSE;
  if (events & (kSocketEventReadable | kSocketEventError)) {
    mask |= FD_READ | FD_ACCEPT;
  }
  if (events & (kSocketEventWritable | kSocketEventError)) {
    mask |= FD_WRITE | FD_CONNECT;
  }
  return mask;
}

base::StatusOr<SocketEventMask> ReadSocketEvents(SocketFd fd, WSAEVENT event) {
  WSANETWORKEVENTS network{};
  if (WSAEnumNetworkEvents(fd, event, &network) == SOCKET_ERROR) {
    const int error = WSAGetLastError();
    BASE_LOG_EVERY_N_SEC(Error, 5, "WSAEnumNetworkEvents fd={} error={}", fd,
                         error);
    return base::InternalError("WSAEnumNetworkEvents: " +
                               std::to_string(error));
  }
  SocketEventMask events = 0;
  if (network.lNetworkEvents & FD_ACCEPT) {
    events |= kSocketEventReadable;
    if (network.iErrorCode[FD_ACCEPT_BIT]) {
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_CONNECT) {
    events |= kSocketEventWritable;
    if (network.iErrorCode[FD_CONNECT_BIT]) {
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_READ) {
    events |= kSocketEventReadable;
    if (network.iErrorCode[FD_READ_BIT]) {
      BASE_LOG_EVERY_N_SEC(Warning, 5, "FD_READ fd={} error={}", fd,
                           network.iErrorCode[FD_READ_BIT]);
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_WRITE) {
    events |= kSocketEventWritable;
    if (network.iErrorCode[FD_WRITE_BIT]) {
      BASE_LOG_EVERY_N_SEC(Warning, 5, "FD_WRITE fd={} error={}", fd,
                           network.iErrorCode[FD_WRITE_BIT]);
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_CLOSE) {
    if (network.iErrorCode[FD_CLOSE_BIT]) {
      BASE_LOG_EVERY_N_SEC(Warning, 5, "FD_CLOSE fd={} error={}", fd,
                           network.iErrorCode[FD_CLOSE_BIT]);
    }
    events |= kSocketEventReadable | kSocketEventWritable | kSocketEventError;
  }
  return events;
}

}  // namespace internal
}  // namespace base
