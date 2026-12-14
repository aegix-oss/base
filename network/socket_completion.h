#ifndef BASE_NETWORK_SOCKET_COMPLETION_H_
#define BASE_NETWORK_SOCKET_COMPLETION_H_

// Internal Windows native-completion storage, shared by stream and datagram
// transports. Kept out of public socket headers and POSIX builds.
#include "base/check.h"
#include "base/iocp_event_loop.h"

namespace base {
namespace internal {

inline int SocketCompletionError(ULONG_PTR status) {
  if (!status) {
    return 0;
  }
  using Convert = ULONG(WINAPI*)(LONG);
  static auto convert = reinterpret_cast<Convert>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
  BASE_CHECK(convert);
  return static_cast<int>(convert(static_cast<LONG>(status)));
}

// Context supplies Completed, Close and AfterCompletion. Static binding avoids
// another virtual call per packet, while retaining the native dispatch guard.
template <class Context>
struct SocketCompletion {
  NativeCompletion completion;
  Context* context = nullptr;

  enum Kind { kReceive, kSend, kConnect, kAccept } kind = kReceive;

  bool pending = false;

  void Initialize(Context& owner, Kind operation_kind) {
    context = &owner;
    kind = operation_kind;
    completion.callback = Dispatch;
  }

  void Cancel(SocketFd fd) {
    if (pending && fd != kInvalidSocketFd) {
      // Cancellation is only a request. Even ERROR_NOT_FOUND can mean that a
      // completion has already been queued; the operation remains owned by I/O.
      CancelIoEx(reinterpret_cast<HANDLE>(fd), &completion.overlapped);
    }
  }

  static void Dispatch(NativeCompletionEvent* event) {
    auto* operation = reinterpret_cast<SocketCompletion*>(event->lpOverlapped);
    auto& owner = *operation->context;
    BASE_DCHECK(operation->pending);
    operation->pending = false;
    ++owner.dispatching;
    try {
      owner.Completed(operation->kind, SocketCompletionError(event->Internal),
                      event->dwNumberOfBytesTransferred);
    } catch (...) {
      --owner.dispatching;
      owner.Close();
      throw;
    }
    --owner.dispatching;
    owner.AfterCompletion();
  }
};

}  // namespace internal
}  // namespace base

#endif  // BASE_NETWORK_SOCKET_COMPLETION_H_
