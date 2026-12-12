#ifndef BASE_NETWORK_SOCKET_H_
#define BASE_NETWORK_SOCKET_H_

#include <memory>
#include <thread>
#include <utility>

#include "base/check.h"
#include "base/event_loop.h"
#include "base/move_only_callback.h"
#include "base/network/socket_types.h"

namespace base {

#ifdef _WIN32
class IocpEventLoop;
#endif

// Shared owner-thread socket facilities. Transports supply their own I/O,
// cancellation and drain rules; this class does not add a worker, lock, payload
// buffer, or virtual send/receive interface. Bind/Close share transport-neutral
// entry points; final concrete transports keep their native I/O statically
// bound. The protected destructor prevents owning/deleting a transport as
// Socket.
class Socket : protected SocketEventListener {
 public:
  using CloseCallback = MoveOnlyCallback<Status>;

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  Socket(Socket&&) = delete;
  Socket& operator=(Socket&&) = delete;

  // Bind a local endpoint before connecting/listening/receiving. Derived
  // transports may finish their readiness setup after the native bind.
  virtual Status Bind(const SocketAddress& address);

  // Bound endpoint, including an OS-selected port. Wildcard addresses remain
  // wildcard; querying before a successful bind returns FailedPrecondition.
  StatusOr<SocketAddress> LocalAddress() const;

  // Owner-thread live view, valid until destruction. Runtime feature fallback
  // updates it; use a value copy if an independent snapshot is needed.
  const SocketCapabilities& capabilities() const {
    CheckThread();
    return capabilities_;
  }

  // Register one deferred final notification; does not initiate transport
  // Close. On success the callback may destroy the transport. Only one pending
  // waiter is allowed; registration on an already closed socket is also
  // deferred.
  Status WaitClosed(CloseCallback completion);

  // Stop new work and retire accepted operations. Never blocks; use WaitClosed
  // to establish when destruction is safe. Concrete transport calls
  // devirtualize.
  virtual void Close() = 0;

  // True after native I/O and transport dispatch have retired. The independent
  // final callback may still be queued. Owner-thread access only.
  bool closed() const {
    CheckThread();
    return closed_;
  }

 protected:
  // Capture the owner EventLoop and immutable options; opens no OS handle.
  Socket(EventLoop& loop, const SocketOptions& options);
  // Transports must close/drain before their destructor reaches this base.
  ~Socket() noexcept override;

  // I/O entry points rely on the caller's owner-thread contract. Teardown
  // checks thread ownership explicitly in every build.
  void CheckThread() const {
    BASE_DCHECK_EQ(owner_, std::this_thread::get_id());
  }

  // Initialize an already-owned transport, including an adopted handle. Any
  // failure/exception closes native resources before its destructor runs.
  // The initializer is statically bound; no new I/O virtual interface is used.
  template <class Transport, class Initialize>
  static StatusOr<std::unique_ptr<Transport>> InitializeSocket(
      std::unique_ptr<Transport> socket,
      Initialize&& initialize) {
    try {
      auto status = initialize(*socket);
      if (status.ok()) {
        return socket;
      }
      socket->CloseNative();
      socket->closed_ = true;
      return status;
    } catch (...) {
      socket->CloseNative();
      socket->closed_ = true;
      throw;
    }
  }

  // Cold lifecycle diagnostics only; never called for individual I/O packets.
  // Logging failure must not prevent native resource cleanup.
  void LogLifecycle(const char* event) const noexcept;

  // Common bound/open prerequisite. A stream transport additionally
  // checks its connected/listening state in its own operation admission.
  Status ValidateOpen() const {
    if (closing_ || closed_) {
      return FailedPreconditionError("socket is closing");
    }
    if (!bound_) {
      return FailedPreconditionError("socket must be bound first");
    }
    return {};
  }

  // Selects OS socket type/protocol together, avoiding invalid combinations.
  enum class Type { kTcp, kUdp };

  // Shared native I/O outcome. A transport interprets bytes according to its
  // own framing/partial-progress rules; pending means the kernel still owns
  // operation storage. This value introduces no allocation or virtual dispatch.
  struct IoResult {
    enum Kind { kComplete, kBlocked, kPending } kind = kComplete;

    int error = 0;
    size_t bytes = 0;
  };

  // Open a nonblocking noninherited handle, apply common buffer/IPv6 options,
  // and associate IOCP when selected. A failed open still requires CloseNative.
  // adopted transfers ownership even when setup fails; CloseNative then retires
  // it. The same initialization applies to accepted TCP sockets.
  Status PlatformOpen(Type transport, SocketFd adopted = kInvalidSocketFd);
  // Enable an optional integer-valued socket facility. Required reports lack
  // of support; Auto records false and keeps the normal path. The transport
  // can also gate a facility on an extension-function prerequisite.
  Status EnableOption(SocketFeature feature,
                      int level,
                      int option,
                      bool& available,
                      bool supported = true);
  // Bind and discover the local endpoint. The transport marks bound_ only
  // after its readiness/completion setup has also succeeded.
  Status BindNative(const SocketAddress& address);
  // Refresh getsockname after a bind, implicit connect bind or accept.
  Status RefreshLocalAddress();
  // Common native local/peer endpoint decoding for both address families.
  StatusOr<SocketAddress> NativeAddress(bool peer) const;
  // Attach this existing listener to the owner EventLoop's readiness backend.
  Status RegisterReadiness(SocketEventMask events);
  // Unregister readiness and close the OS handle. Completion records may still
  // be pending: only the transport can establish that retirement is complete.
  void CloseNative();
  // Transport calls once its queues/native operations/dispatch have drained.
  // Moves the callback into an independent EventLoop task, with no later access
  // to this object from that task. Does not pump or block.
  void CompleteClose();
  // Close one detached native handle (for failed/cancelled accept). No retry
  // after POSIX EINTR, since the descriptor may already have been released.
  static void CloseHandle(SocketFd fd);

  // The overwhelmingly common success case stays inline in platform I/O code.
  // Error formatting remains out of line and preserves the native error input.
  static Status SocketError(int error, const char* operation) {
    return error ? MakeSocketError(error, operation) : Status{};
  }

 private:
  // Shared deferred notification path for WaitClosed and CompleteClose.
  void PostCloseCallback(CloseCallback callback);
  // Convert an already-captured nonzero native error to a descriptive Status;
  // successful I/O bypasses formatting via SocketError's inline fast path.
  static Status MakeSocketError(int error, const char* operation);

 protected:
  EventLoop& loop_;
  const std::thread::id owner_;
  const SocketOptions options_;
  SocketCapabilities capabilities_;
  SocketFd fd_ = kInvalidSocketFd;
  SocketAddress local_;
  CloseCallback close_callback_;
  Status close_status_;
  bool bound_ = false;
  bool registered_ = false;
  bool closing_ = false;
  bool closed_ = false;
#ifdef _WIN32
  IocpEventLoop* completion_loop_ = nullptr;
#endif

 private:
#ifdef _WIN32
  bool started_winsock_ = false;
#endif
};

}  // namespace base

#endif  // BASE_NETWORK_SOCKET_H_
