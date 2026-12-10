#ifndef BASE_WIN32_SOCKET_EVENTS_H_
#define BASE_WIN32_SOCKET_EVENTS_H_

#include <winsock2.h>

#include "base/event_loop.h"

namespace base {
namespace internal {

// Shared WSA readiness translation for the IOCP bridge and direct WFMO waits.
long SocketNetworkEvents(SocketEventMask events);
// Atomically consume the recorded events and reset their event object. This
// does not read payload or re-enable FD_READ/FD_WRITE; recv/send do that.
base::StatusOr<SocketEventMask> ReadSocketEvents(SocketFd fd, WSAEVENT event);

}  // namespace internal
}  // namespace base
#endif  // BASE_WIN32_SOCKET_EVENTS_H_
