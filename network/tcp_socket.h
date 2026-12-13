#ifndef BASE_NETWORK_TCP_SOCKET_H_
#define BASE_NETWORK_TCP_SOCKET_H_

#include <array>
#include <memory>

#include "base/immediate_task.h"
#include "base/network/socket.h"
#include "base/network/socket_queue.h"
#include "base/network/socket_subscription.h"
#include "base/network/socket_types.h"

namespace base {
class Executor;

namespace coro {
class TcpConnectAwaiter;
class TcpAcceptAwaiter;
class TcpSendAwaiter;
class TcpReceiveAwaiter;
template <class SocketType>
class SocketCloseAwaiter;
}  // namespace coro

// Owner-thread TCP stream or listener. Call Close and await WaitClosed before
// destruction, including exception/cancellation exits. Callback and coroutine
// operations share admission, queues, backpressure and native I/O; no mode bit.
class TcpSocket final : public Socket {
 public:
  using ConnectCallback = MoveOnlyCallback<Status>;
  using AcceptResult = StatusOr<std::unique_ptr<TcpSocket>>;
  using AcceptCallback = MoveOnlyCallback<AcceptResult>;
  using SendCallback = MoveOnlyCallback<SocketTransferResult>;
  using ReceiveCallback = MoveOnlyCallback<ConstBuffer>;
  using ReceiveErrorCallback = MoveOnlyCallback<Status>;
  using ReceiveResult = StatusOr<ConstBuffer>;
  using ReceiveCompletion = MoveOnlyCallback<ReceiveResult>;

  // Creates a nonblocking stream on the current Executor. It is neither bound,
  // connected nor listening. TCP_NODELAY defaults on; UDP-only options are
  // unused.
  static StatusOr<std::unique_ptr<TcpSocket>> Open(
      Executor& executor,
      const SocketOptions& options = {});

  ~TcpSocket() noexcept override;

  // Last successfully connected peer. The value remains available after Close.
  StatusOr<SocketAddress> PeerAddress() const;

  // Start one connection attempt; optional Bind chooses the local endpoint.
  // Return value is admission only; completion is always deferred. A rejected
  // attempt invokes no callback. Native failure/cancellation closes this
  // socket.
  Status Connect(const SocketAddress& peer, ConnectCallback completion);

  // Switch a bound, unconnected socket to a listener. backlog must be positive.
  Status Listen(int backlog = 128);

  // Accept one connection. One outstanding accept per listener; may rearm from
  // its callback. Ownership transfers to the callback and the accepted socket
  // must follow the same Close/WaitClosed contract as Open-created sockets.
  Status Accept(AcceptCallback completion);

  // Queue an entire byte range. It may require multiple writes and is not one
  // network packet. Payload remains borrowed through deferred completion.
  // Error/cancellation reports the confirmed prefix; never resend that prefix.
  // Native cancellation is not rollback: bytes may already be on the wire even
  // if the OS has not reported them. Use protocol acknowledgements for retry.
  Status Send(ConstBuffer bytes, SendCallback completion);

  // Receive one chunk into the fixed 65535-byte socket buffer. One Send may
  // span reads, and one read may contain multiple Sends. Message framing
  // belongs to the application protocol. An empty successful view means EOF.
  // View expires on next accepted receive or Close.
  // One-shot and subscription receivers are mutually exclusive while active.
  Status Receive(ReceiveCompletion completion);

  // Deliver chunks until StopReceive, EOF, error or Close. View expires when
  // the callback returns. EOF is delivered once as an empty view; errors
  // separately.
  Status StartReceive(ReceiveCallback receive, ReceiveErrorCallback error);

  // Disable a subscription; pending native reads retire before another receiver
  // can be admitted. Self-stop keeps the executing callable alive until return.
  void StopReceive();

  // Send FIN after all accepted sends/completions retire. The read half remains
  // usable. Returns FailedPrecondition while sends remain; never blocks/drains.
  Status ShutdownWrite();

  // Reject work, cancel native I/O and complete accepted operations. Retains
  // storage until native callbacks and user dispatch have fully retired.
  void Close() override;

#if BASE_ENABLE_COROUTINES
  // Factories only: initiation occurs in await_suspend, with identical callback
  // semantics. Connect cancellation closes the connection attempt; cancellation
  // of a partially sent range preserves its byte count.
  coro::TcpConnectAwaiter async_connect(const SocketAddress& peer);
  // Await one owned connection; cancelling the wait keeps the listener usable.
  coro::TcpAcceptAwaiter async_accept();
  // Borrow bytes through completion/cancellation; returns the confirmed prefix.
  coro::TcpSendAwaiter async_send(ConstBuffer bytes);
  // Await one borrowed chunk or EOF. Already consumed data wins cancellation.
  coro::TcpReceiveAwaiter async_receive();
  // Close cannot be abandoned by cancellation; use in corral::try_.finally.
  coro::SocketCloseAwaiter<TcpSocket> async_close();
#endif

 private:
  friend class TcpSocketTestPeer;
  friend class coro::TcpConnectAwaiter;
  friend class coro::TcpAcceptAwaiter;
  friend class coro::TcpSendAwaiter;
  friend class coro::TcpReceiveAwaiter;
  struct Platform;

  struct PlatformDeleter {
    // Delete stable native operation storage after all completions retire.
    void operator()(Platform*) const noexcept;
  };
  struct SendOperation;

  // Capture owner/options; Initialize performs native setup separately so all
  // failure paths can close an owned (possibly adopted) descriptor safely.
  TcpSocket(EventLoop& loop, const SocketOptions& options);
  // Takes native ownership immediately, including setup-failure paths.
  static AcceptResult Adopt(EventLoop& loop,
                            const SocketOptions& options,
                            SocketFd fd);
  // Open/configure the handle and platform records. Adopted streams also load
  // both endpoints and register readiness. Caller owns cleanup on failure.
  Status Initialize(SocketFd adopted = kInvalidSocketFd);
  // Reject closing/unconnected streams; an EOF on the read half still permits
  // writes. Callers separately enforce operation-specific read/write limits.
  Status ValidateConnected() const;
  // Admit one borrowed byte range into bounded queues. token, when supplied,
  // stays valid until deferred completion and supports coroutine cancellation.
  Status Submit(ConstBuffer, SendCallback&&, SendOperation** token);
  // Close an incomplete connection attempt; a completed result wins the race.
  bool CancelConnect();
  // Cancel one accept, preserving the listener. True means no completion still
  // refers to the awaiter; otherwise await native retirement/ready delivery.
  bool CancelAccept();
  // Remove an unsent queue node or cancel its native write. Confirmed prefix
  // bytes survive; completion, not the cancellation request, releases payload.
  bool CancelSend(SendOperation* operation);
  // Cancel only the one-shot reader. Already consumed bytes remain deliverable.
  bool CancelReceive();
  // Coalesce deferred owner-thread progress; never invoke a callback inline.
  void Notify();
  // Drive finite progress, prevent nested dispatch, and close on user
  // exceptions.
  void Pump();
  // Check readiness connect completion, then deliver its detached callback
  // once.
  void DriveConnect();
  // Probe backlog, adopt a confirmed handle, then transfer connection
  // ownership.
  void DriveAccept();
  // Advance partial writes with a per-dispatch budget and 64 KiB write chunks;
  // would-block arms readiness and native pending retains the current node.
  void DriveSend();
  // Deliver ready reads within receive_budget. EOF stops reads, not writes;
  // non-cancellation read errors close the stream without a busy retry loop.
  void DriveReceive();
  // Start one read or expose cached EOF. True means a deferred result is ready;
  // false means blocked/pending and receive storage must remain untouched.
  bool PrepareReceive();
  // Invoke a detached one-shot reader or a stable subscription. Views borrow
  // receive_buffer_; subscription EOF is delivered exactly once.
  void DeliverReceive();
  // Record connect outcome, refresh implicit bind, and schedule deferred
  // delivery.
  void ConnectCompleted(int error);
  // Record an accepted handle or dispose it if cancellation/close won the race.
  void AcceptCompleted(int error, SocketFd accepted);
  // Record a native write prefix and schedule continued queue progress.
  void SendCompleted(int error, size_t bytes);
  // Record native bytes/EOF/error without overwriting a live receive view.
  void ReceiveCompleted(int error, size_t bytes);
  // Accumulate only confirmed bytes; a zero-progress successful write is an
  // error.
  void CompleteSend(int error, size_t bytes);
  // Drain an entry snapshot, release backpressure and recycle before user code.
  void DispatchSends();
  // Mark closed only when handles, operations, callbacks and Pump have retired.
  void FinishClose();
  // Owner-loop readiness entry: clear blocked flags then run bounded progress.
  void OnSocketEvent(EventLoop*, SocketFd, SocketEventMask) override;

  // A subscription or one-shot consumer currently owns the receive direction.
  bool WantsReceive() const { return bool(receive_) || bool(receive_once_); }

  // Allocate stable platform operation records and discover extension
  // functions.
  Status PlatformInitialize();
  // Start nonblocking connect; kPending transfers record ownership to native
  // I/O.
  IoResult TryConnect(const SocketAddress& peer);
  // Read SO_ERROR after connect readiness; never starts a second connect
  // attempt.
  IoResult FinishConnect();
  // Try one accept; successful native handle remains owned by accepted_ until
  // Adopt.
  IoResult TryAccept();
  // Issue one bounded byte range; partial success is normal for a stream.
  IoResult TrySend(ConstBuffer bytes);
  // Read into the socket buffer; zero successful bytes denotes orderly EOF.
  IoResult TryReceive();
  // Send FIN without closing the read half; returns a captured native error.
  int PlatformShutdownWrite();
  // Decode getpeername for adopted streams, preserving address-family details.
  Status RefreshPeerAddress();
#ifdef _WIN32
  // Request cancellation only; AcceptEx owns its records until completion.
  void PlatformCancelAccept();
  // Request write cancellation without discarding confirmed prefix bytes.
  void PlatformCancelSend();
  // Request read cancellation; don't reuse its buffer before completion
  // retires.
  void PlatformCancelReceive();
  // Includes all four native operations and native callback dispatch depth.
  bool NativePending() const;
  // Whether ConnectEx still owns its stable operation/address records.
  bool ConnectPending() const;
  // Whether AcceptEx still owns its socket/address records.
  bool AcceptPending() const;
  // Whether WSASend still owns a borrowed payload range.
  bool SendPending() const;
  // Whether WSARecv still owns the fixed receive buffer.
  bool ReceivePending() const;
#else
  // Readiness operations have no kernel-owned completion records to cancel.
  void PlatformCancelAccept() {}

  // An unsent POSIX write is retired by the owner-thread queue logic.
  void PlatformCancelSend() {}

  // A POSIX read wait can be removed immediately unless data is already ready.
  void PlatformCancelReceive() {}

  // Compile-time false lets ordinary Release remove native-completion branches.
  bool NativePending() const { return false; }

  // Readiness connect completion is tracked by connecting_/connect_blocked_.
  bool ConnectPending() const { return false; }

  // Readiness accept completion is tracked by accept_ready_/accept_blocked_.
  bool AcceptPending() const { return false; }

  // Readiness writes retain queue nodes, not native completion ownership.
  bool SendPending() const { return false; }

  // Readiness reads retain waiters, not native completion ownership.
  bool ReceivePending() const { return false; }
#endif

  std::unique_ptr<Platform, PlatformDeleter> platform_;
  // Endpoint and deferred connection/accept delivery, including native handles
  // not yet transferred into a fully initialized TcpSocket.
  SocketAddress peer_;
  ConnectCallback connect_;
  AcceptCallback accept_;
  Status connect_status_;
  Status accept_status_;
  SocketFd accepted_ = kInvalidSocketFd;
  // Intrusive, stable-address nodes: no payload copy or per-write shared_ptr.
  // Counts include native operations and completions awaiting user delivery.
  internal::SocketOperationQueue<SendOperation> sends_;
  internal::SocketOperationQueue<SendOperation> completed_;
  internal::SocketOperationCache<SendOperation> spare_sends_;
  size_t pending_sends_ = 0;
  size_t pending_bytes_ = 0;
  // Sole payload storage for reads. One-shot views remain valid until the next
  // admitted read; subscriptions borrow it only during callback invocation.
  std::array<std::byte, 65535> receive_buffer_;
  internal::SocketSubscription<ConstBuffer> receive_;
  ReceiveCompletion receive_once_;
  Status receive_status_;
  size_t receive_bytes_ = 0;
  // All flags belong to the EventLoop owner; none are cross-thread atomics.
  bool connected_ = false;
  bool connecting_ = false;
  bool connect_ready_ = false;
  bool connect_blocked_ = false;
  bool listening_ = false;
  bool accept_ready_ = false;
  bool accept_blocked_ = false;
  bool accept_cancelled_ = false;
  bool send_blocked_ = false;
  bool write_closed_ = false;
  bool receive_ready_ = false;
  bool receive_blocked_ = false;
  bool stopping_receive_ = false;
  bool read_eof_ = false;
  bool pumping_ = false;  // Owner-thread guard beside hot receive flags.
  ScopedImmediateTask
      pump_task_;  // At most one queued progress task for this transport.
};

}  // namespace base

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/tcp_awaiter.h"
#endif

#endif  // BASE_NETWORK_TCP_SOCKET_H_
