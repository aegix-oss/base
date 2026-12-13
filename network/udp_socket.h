#ifndef BASE_NETWORK_UDP_SOCKET_H_
#define BASE_NETWORK_UDP_SOCKET_H_

#include <array>
#include <memory>
#include "base/immediate_task.h"
#include "base/network/socket.h"
#include "base/network/socket_queue.h"
#include "base/network/socket_subscription.h"
#include "base/network/udp_packet.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/udp_awaiter.h"
#endif

namespace base {
class Executor;

// Nonblocking UDP socket driven by an existing Executor's EventLoop.
//
// Threading: every operation, query and destruction runs on the Executor owner
// thread. Use Executor::Post/Invoke/Spawn to enter that thread; this class does
// not add a lock, polling thread, or a second executor.
//
// Operations: callback sends and coroutine sends may coexist. Exactly one
// receive subscription or coroutine receive wait may be active at a time.
// User callbacks/continuations are deferred even if native I/O finishes inline.
//
// Memory: each socket owns one stable 65535-byte receive_buffer_. Storage owns
// descriptors and metadata only; ReceivedDatagram::payload views that buffer.
// Send descriptors are copied, but send payload is borrowed through completion.
//
// Lifetime: call Close + WaitClosed, or await async_close, BEFORE destruction.
// The Executor must outlive that drain. Coroutine owners must use finally for
// exception/cancellation cleanup. The destructor never blocks or pumps events.
// Socket supplies LocalAddress/capabilities/WaitClosed/closed and common native
// handle facilities. UDP I/O remains statically dispatched on this final type.
class UdpSocket final : public Socket {
 public:
  using SendCallback = MoveOnlyCallback<DatagramSendResult>;
  using SendBatchCallback = MoveOnlyCallback<SendBatchResult>;
  using ReceiveCallback = MoveOnlyCallback<ReceiveBatch>;
  using ReceiveErrorCallback = MoveOnlyCallback<Status>;

  // Create a platform socket and detect requested capabilities. Does not bind
  // or start receiving. Must be called on executor's current owner thread.
  // Invalid options / unavailable Required features return a Status without
  // leaving a partially opened socket for the caller to close.
  static StatusOr<std::unique_ptr<UdpSocket>> Open(
      Executor& executor,
      const SocketOptions& options = {});

  // Release already-retired platform storage. Destroying an open/pending socket
  // or destroying it on another thread is a contract violation (BASE_CHECK).
  ~UdpSocket() noexcept override;

  // Addresses of payload storage and native OVERLAPPED operations must not
  // move.
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;
  UdpSocket(UdpSocket&&) = delete;
  UdpSocket& operator=(UdpSocket&&) = delete;

  // Bind once before any send/receive. Port zero asks the OS for a local port;
  // an unspecified IP binds all local addresses of the selected family.
  Status Bind(const SocketAddress& address) override;
  // Nonblocking immediate single send, matching a UDP packet writer. Does not
  // queue work or retain descriptors/payload after return. OK reports bytes
  // accepted by the OS, not delivery to the peer. Unavailable/ResourceExhausted
  // permits a later retry or the callback overload; never resend after OK.
  // Pending queued sends take priority and cause this call to return
  // Unavailable.
  DatagramSendResult Send(const Datagram& packet);
  // Queue one datagram. Returned Status reports admission only: on success the
  // nonempty callback runs exactly once with the send/cancellation result; on
  // rejection it is not called. The payload must remain valid and immutable
  // until that callback, even when Close is requested in the meantime.
  // Packet/buffer descriptors are copied; up to four buffer descriptors and the
  // single result use inline storage. Up to 16 completed small send nodes are
  // cached on this owner thread; large batches are released after completion.
  Status Send(const Datagram& packet, SendCallback completion);
  // Queue an ordered batch and return per-packet results in the input order.
  // Native batching/offload may confirm only a prefix; that prefix is never
  // resent. An empty batch completes asynchronously with an empty result.
  // Queue limits reject the whole submission with ResourceExhausted. The
  // Datagram/buffer-descriptor arrays are copied; their payload bytes are not.
  Status SendBatch(std::span<const Datagram> packets,
                   SendBatchCallback completion);
  // Subscribe to incoming batches. Both callbacks must be nonempty. Each batch
  // views socket-owned memory and expires when receive returns; copy bytes
  // that must outlive it. StartReceive/async_receive_batch cannot compete.
  // A receive error is reported without a busy retry loop; stop/restart the
  // subscription from a later owner-thread task if recovery is appropriate.
  // A throwing receive/send callback requests Close; WaitClosed reports
  // Internal after draining, rather than stranding pending OS operations.
  Status StartReceive(ReceiveCallback receive, ReceiveErrorCallback error);
  // Stop the callback subscription, discarding unconsumed callback data.
  // Does not cancel a coroutine receive. Native cancellation can be
  // asynchronous; a replacement receiver is rejected until that operation has
  // retired.
  void StopReceive();
  // Idempotently reject new I/O, discard the receive subscription, close the
  // native socket and cancel remaining sends/receive waits. Returns before
  // native completion packets and callbacks have necessarily drained.
  void Close() override;

#if BASE_ENABLE_COROUTINES
  // Coroutine Send; returns an inline DatagramSendResult. Constructing the
  // awaiter starts nothing. Co_await registers the operation, and cancellation
  // waits for native retirement before borrowed bytes can be released.
  coro::UdpSendAwaiter async_send(const Datagram& packet) {
    return coro::UdpSendAwaiter(*this, packet);
  }

  // Coroutine SendBatch with identical ordering/backpressure/borrowing rules.
  // Descriptors must live through await_suspend; payload through completion.
  coro::UdpSendBatchAwaiter async_send_batch(
      std::span<const Datagram> packets) {
    return coro::UdpSendBatchAwaiter(*this, packets);
  }

  // Await one batch as StatusOr<ReceiveBatch>. A successful view remains valid
  // until the next accepted receive or Close; no receive is preposted while the
  // coroutine owns this view. Never retains the socket or its Executor.
  coro::UdpReceiveAwaiter async_receive_batch() {
    return coro::UdpReceiveAwaiter(*this);
  }

  // Initiate Close and await safe retirement. Cancellation cannot skip or
  // abandon this drain. Use in corral::try_(...).finally(...) so exception and
  // cancellation exits obey the same lifetime contract as normal completion.
  coro::UdpCloseAwaiter async_close() { return coro::UdpCloseAwaiter(*this); }
#endif

 private:
  friend class UdpSocketTestPeer;
  // Capture the owner/options without opening a handle; Open separately
  // performs native setup under the common InitializeSocket cleanup guard.
  explicit UdpSocket(EventLoop& loop, const SocketOptions& options);
  // Platform-specific syscall/OVERLAPPED storage. Directly owned; neither a
  // polymorphic backend nor an independently surviving socket context.
  struct Platform;

  struct PlatformDeleter {
    // Defined beside the complete Platform type in the selected platform .cc.
    void operator()(Platform*) const noexcept;
  };
  // One accepted single send or batch, copied descriptors and completion state.
  struct SendOperation;

  // Metadata owns no payload. GRO/URO can partition receive_buffer_ into at
  // most 64 datagram views; ordinary recvmsg/WSARecvMsg supplies one
  // descriptor.
  struct Storage {
    std::array<ReceivedDatagram, 64> packets;
    size_t count = 0;

    // Borrow the populated prefix without allocation or reference counting.
    ReceiveBatch View() const { return ReceiveBatch({packets.data(), count}); }

    // Retire descriptors before the receive buffer is reused.
    void Clear() {
      // StoreReceive overwrites every exposed field. Old entries own no payload
      // or heap resources; clearing them again adds per-packet memory traffic.
      count = 0;
    }
  };

  using ReceiveCompletion = MoveOnlyCallback<StatusOr<ReceiveBatch>>;
#if BASE_ENABLE_COROUTINES
  friend class coro::UdpReceiveAwaiter;
  friend class coro::UdpSendAwaiter;
  friend class coro::UdpSendBatchAwaiter;
#endif
  // Obtain a retired node or allocate one; shared by single and batch
  // admission.
  std::unique_ptr<SendOperation> AcquireSend();
  // Check both queue bounds after packet validation has computed payload bytes.
  Status ValidateSendCapacity(size_t bytes) const;
  // Shared admission path: copy descriptors, reserve queue limits, initiate I/O
  // and optionally return a cancellation token. Completion is always deferred.
  Status Submit(std::span<const Datagram>,
                SendBatchCallback&&,
                SendOperation** operation = nullptr);
  // Single-send path: inline descriptors/results and bounded retired-node
  // reuse. Neither this path nor the batch path copies payload bytes.
  Status SubmitSingle(const Datagram&,
                      SendBatchCallback&&,
                      SendOperation** operation,
                      SendCallback&&);
  // Validate one packet's address/shape and add its payload length to bytes.
  Status ValidatePacket(const Datagram&, size_t& bytes) const;
  // Link an accepted operation and try native I/O, deferring user completion.
  void EnqueueSend(std::unique_ptr<SendOperation>,
                   SendOperation** operation,
                   bool completed = false);
  // Mark an accepted batch cancelled; callback confirms retirement later.
  bool CancelSend(SendOperation* operation);
  // Register one coroutine receiver, sharing the callback receive machinery.
  Status ReceiveOnce(ReceiveCompletion completion);
  // Cancel that receiver; true means no asynchronous confirmation remains.
  bool CancelReceive();
  // Coalesce owner-thread progress with EventLoop::PostTask, including close.
  void Notify();
  // Run one bounded dispatch and keep close from completing inside callbacks.
  void Pump();
  // Advance the send queue, preserving partial prefixes and blocked sends.
  void DriveSend();
  // Deliver/arm receive operations within the configured dispatch budget.
  void DriveReceive(size_t& send_budget);
  // Issue one receive; true means a result is ready for deferred delivery.
  bool PrepareReceive();
  // Detach a one-shot waiter or invoke the subscription in place. Self-stop and
  // close defer callable destruction until invocation has returned.
  void DeliverReceive();
  // Record a native receive result; never reuse its operation node inline.
  void ReceiveCompleted(int error, size_t bytes);
  // Record native send retirement, or retry an unsupported Auto offload.
  void SendCompleted(int error, size_t bytes);
  // Map a confirmed native prefix/group to individual logical packet results.
  void CompleteSend(SendOperation&, size_t count, int error, size_t bytes);
  // Deliver completed batches within the current Pump budget. A callback may
  // submit another send, but its completion runs only after that callback
  // returns. The shared budget also covers sends completed during receive.
  void DispatchSends(size_t& send_budget);
  // Mark closed only after native I/O and socket-dependent dispatch retire,
  // then move the final callback into independent storage that may destroy the
  // socket.
  void FinishClose();
  // Wait for readiness or backoff after a native would-block result.
  void BlockSend(int error);
  // Back off resource-exhausted native sends instead of self-notifying in a
  // loop.
  void RetrySend();
  // Readiness backend entry; write readiness releases a blocked send.
  void OnSocketEvent(EventLoop*, SocketFd, SocketEventMask) override;
  // Whether a subscription or one-shot wait currently wants receive data.
  bool WantsReceive() const;
  // Validate/decode a native address and construct bounded views into the fixed
  // receive array, optionally splitting a GRO/URO message into logical packets.
  Status StoreReceive(size_t bytes,
                      const sockaddr* peer,
                      size_t peer_length,
                      PacketInfo info,
                      bool truncated,
                      bool control_truncated,
                      size_t segment_size = 0,
                      std::optional<size_t> original_size = std::nullopt,
                      ConstBuffer payload = {});
  // Allocate stable platform storage, open a nonblocking handle and probe
  // options.
  Status PlatformOpen();
  // Try recvmsg/WSARecvMsg into receive_buffer_; never waits synchronously.
  IoResult TryReceive();
  // Try one send; nonzero segment_size requests GSO/USO on a grouped message.
  IoResult TrySend(const Datagram&,
                   size_t segment_size = 0,
                   bool allow_pending = true);
#ifndef _WIN32
  // Scatter/gather and ancillary-data fallback; plain single-buffer sends use
  // sendto without constructing the larger message/control stack frame.
  IoResult TrySendMessage(const Datagram&, size_t segment_size);
#endif
  // Try a compatible grouped/mmsg prefix. count reports logical packets covered
  // by this attempt; unsupported Auto features fall back without resending
  // data.
  IoResult TrySendBatch(std::span<const Datagram>, size_t& count);
  // Request native receive/send cancellation; completion may still be pending.
#ifdef _WIN32
  void PlatformCancelReceive();

  // Request send cancellation; don't recycle records until completion confirms
  // it.
  void PlatformCancelSend();

  // Include all native operations and active native dispatch.
  bool NativePending() const;
  // Whether the kernel still owns a receive/send operation and its buffers.
  bool ReceivePending() const;
  // True while the OS owns send descriptors/payload and its completion record.
  bool SendPending() const;
#else
  // POSIX uses readiness, never outstanding native completion records. Keep
  // these constants visible in the queue/receive translation unit so ordinary
  // Release builds eliminate the calls and branches without requiring LTO.
  void PlatformCancelReceive() {}

  // POSIX sends use owner-thread queue cancellation, with no pending
  // OVERLAPPED.
  void PlatformCancelSend() {}

  // No kernel-owned completion record or dispatch guard exists on this backend.
  bool NativePending() const { return false; }

  // Readiness waits don't transfer receive storage ownership to the kernel.
  bool ReceivePending() const { return false; }

  // Readiness waits don't transfer send storage ownership to the kernel.
  bool SendPending() const { return false; }
#endif
  // Parse bounded ancillary fields and fill Storage; report malformed/truncated
  // coalesced messages instead of exposing unreliable packet boundaries.
  Status DecodeReceive(int error, size_t bytes);
  // Resource exhaustion that needs timed backoff rather than write readiness.
  static bool TransientSendError(int error);
  // Errors eligible for automatic segmentation downgrade and unsent retry.
  static bool UnsupportedSegmentation(int error);

 private:
  std::unique_ptr<Platform, PlatformDeleter> platform_;
  std::array<std::byte, 65535> receive_buffer_;
  Storage storage_;
  internal::SocketSubscription<ReceiveBatch> receive_;
  ReceiveCompletion receive_once_;
  internal::SocketOperationQueue<SendOperation> sends_;
  internal::SocketOperationQueue<SendOperation> completed_;
  // Owner-thread cache of retired small sends, reused before user completion.
  internal::SocketOperationCache<SendOperation> spare_sends_;
  size_t pending_batches_ = 0;
  size_t pending_bytes_ = 0;
  size_t dispatch_depth_ = 0;
  bool receive_ready_ = false;
  // After EAGAIN, only actual read readiness permits another receive syscall.
  bool receive_blocked_ = false;
  bool stopping_receive_ = false;
  Status receive_status_;
  bool send_blocked_ = false;
  bool pumping_ = false;  // Owner-thread guard beside hot receive flags.
  ScopedImmediateTask
      pump_task_;  // At most one queued progress task for this transport.
  ScopedDelayedTask retry_;
  unsigned retry_ms_ = 1;
};

}  // namespace base

#endif  // BASE_NETWORK_UDP_SOCKET_H_
