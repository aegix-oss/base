#ifndef BASE_COROUTINE_UDP_AWAITER_H_
#define BASE_COROUTINE_UDP_AWAITER_H_

#include "base/coroutine/socket_awaiter.h"
#include "base/network/udp_packet.h"
#include "base/statusor.h"

namespace base {

class UdpSocket;

namespace coro {

// Corral adapters for UdpSocket's existing operations, without an independent
// I/O context, timer, worker or shared ownership. Use through async_* APIs.
// All awaiter hooks run on the socket's owner thread. Awaiters can move only
// before await_suspend; a suspended awaiter must stay alive until completion or
// confirmed cancellation. Closing the socket must precede its destruction.
//
// One receive wait. A result owns metadata views only; the socket owns bytes.
class UdpReceiveAwaiter : public SocketAwaiter<StatusOr<ReceiveBatch>> {
 public:
  // Borrow socket; construction does not register a receive or start I/O.
  explicit UdpReceiveAwaiter(UdpSocket& socket) : socket_(socket) {}

  // Each wait has exactly one continuation and cannot be duplicated.
  UdpReceiveAwaiter(const UdpReceiveAwaiter&) = delete;
  // Transfer an awaiter that has not yet been suspended.
  UdpReceiveAwaiter(UdpReceiveAwaiter&& other) noexcept;
  // Register the continuation and initiate receive. Return false on admission
  // failure; otherwise the socket resumes it later, including immediate I/O.
  bool await_suspend(corral::Handle continuation);
  // Return true if cancellation is already complete; false when native I/O or a
  // ready result must retire asynchronously before corral can destroy the wait.
  bool await_cancel(corral::Handle) noexcept;
  // Preserve a consumed datagram/error if it won the cancellation race. A
  // confirmed Cancelled result may be discarded to propagate cancellation.
  bool await_must_resume() const noexcept;

 private:
  UdpSocket& socket_;
};

// One datagram: the result is inline, matching Send(packet, callback). There is
// no per-packet result vector allocation. Cancellation waits for native I/O.
class UdpSendAwaiter : public SocketAwaiter<DatagramSendResult> {
 public:
  // Copy one Datagram descriptor. Its buffers array is still borrowed until
  // suspension, and its payload remains borrowed through final completion.
  UdpSendAwaiter(UdpSocket& socket, const Datagram& packet)
      : socket_(socket), packet_(packet) {}

  UdpSendAwaiter(const UdpSendAwaiter&) = delete;
  // Move before registration only; a live completion captures this address.
  UdpSendAwaiter(UdpSendAwaiter&& other) noexcept;
  // Initiate a single send, preserving deferred completion and payload
  // borrowing.
  bool await_suspend(corral::Handle continuation);
  // Completion confirms cancellation before the caller can release the payload.
  bool await_cancel(corral::Handle) noexcept;
  // Deliver success or non-cancellation errors even if cancellation raced I/O.
  bool await_must_resume() const noexcept;

 private:
  UdpSocket& socket_;
  Datagram packet_;
  void* operation_ = nullptr;
};

// Ordered batch results, including successes before partial cancellation.
// Uses the same SocketAwaiter completion/lifetime rules as the single sender.
class UdpSendBatchAwaiter : public SocketAwaiter<SendBatchResult> {
 public:
  // Borrow a batch's descriptors until await_suspend copies them into the send
  // operation. This constructor also starts no I/O.
  UdpSendBatchAwaiter(UdpSocket& socket, std::span<const Datagram> packets)
      : socket_(socket), packets_(packets) {}

  // An accepted send/completion cannot be duplicated.
  UdpSendBatchAwaiter(const UdpSendBatchAwaiter&) = delete;
  // Move before suspension only; descriptors remain borrowed until admission.
  UdpSendBatchAwaiter(UdpSendBatchAwaiter&& other) noexcept;
  // Copy descriptors into the queue and register the continuation. Returns
  // false on admission failure and never resumes inline on accepted work.
  bool await_suspend(corral::Handle continuation);
  // Request cancellation; asynchronous confirmation keeps borrowed payload and
  // this awaiter alive until the native operation has retired.
  bool await_cancel(corral::Handle) noexcept;
  // A successful or failed non-cancelled entry must reach the caller so it can
  // distinguish sent packets from cancelled ones before retrying anything.
  bool await_must_resume() const noexcept;

 private:
  UdpSocket& socket_;
  std::span<const Datagram> packets_;
  void* operation_ = nullptr;
};

// A close-and-drain operation. Place it in corral finally with the socket owner
// outside the try block. Cancelling this wait must never free in-flight I/O.
using UdpCloseAwaiter = SocketCloseAwaiter<UdpSocket>;

}  // namespace coro
}  // namespace base

#endif  // BASE_COROUTINE_UDP_AWAITER_H_
