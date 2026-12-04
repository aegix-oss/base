#include "base/win32_socket_events.h"

#include <string>
#include "absl/log/absl_log.h"

namespace base {
namespace internal {

long SocketNetworkEvents(SocketEventMask events) {
  if (!events) {
    return 0;
  }
  long mask = FD_CLOSE;
  if (events & (kSocketEventReadable | kSocketEventError)) {
    mask |= FD_READ;
  }
  if (events & (kSocketEventWritable | kSocketEventError)) {
    mask |= FD_WRITE;
  }
  return mask;
}

absl::StatusOr<SocketEventMask> ReadSocketEvents(SocketFd fd, WSAEVENT event) {
  WSANETWORKEVENTS network{};
  if (WSAEnumNetworkEvents(fd, event, &network) == SOCKET_ERROR) {
    const int error = WSAGetLastError();
    ABSL_LOG_EVERY_N_SEC(ERROR, 5)
        << "WSAEnumNetworkEvents fd=" << fd << " error=" << error;
    return absl::InternalError("WSAEnumNetworkEvents: " +
                               std::to_string(error));
  }
  SocketEventMask events = 0;
  if (network.lNetworkEvents & FD_READ) {
    events |= kSocketEventReadable;
    if (network.iErrorCode[FD_READ_BIT]) {
      ABSL_LOG_EVERY_N_SEC(WARNING, 5)
          << "FD_READ fd=" << fd
          << " error=" << network.iErrorCode[FD_READ_BIT];
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_WRITE) {
    events |= kSocketEventWritable;
    if (network.iErrorCode[FD_WRITE_BIT]) {
      ABSL_LOG_EVERY_N_SEC(WARNING, 5)
          << "FD_WRITE fd=" << fd
          << " error=" << network.iErrorCode[FD_WRITE_BIT];
      events |= kSocketEventError;
    }
  }
  if (network.lNetworkEvents & FD_CLOSE) {
    if (network.iErrorCode[FD_CLOSE_BIT]) {
      ABSL_LOG_EVERY_N_SEC(WARNING, 5)
          << "FD_CLOSE fd=" << fd
          << " error=" << network.iErrorCode[FD_CLOSE_BIT];
    }
    events |= kSocketEventError;
  }
  return events;
}

}  // namespace internal
}  // namespace base
