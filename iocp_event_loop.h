#ifndef BASE_IOCP_EVENT_LOOP_H_
#define BASE_IOCP_EVENT_LOOP_H_

#include <windows.h>
#include <winsock2.h>

#include <atomic>
#include <cstdint>

#include "base/event_loop.h"

namespace base {

using NativeCompletionEvent = OVERLAPPED_ENTRY;
// Native context prefix: OVERLAPPED must be first so lpOverlapped also locates
// callback. A caller owns one stable-address node per outstanding operation.
// Layout checks against vendored MsQuic live in tests/interop; prefix agreement
// alone does not provide a complete MsQuic runtime execution adapter.
struct NativeCompletion {
  OVERLAPPED overlapped{};
  void (*callback)(NativeCompletionEvent*) = nullptr;
  // Storage for a Debug MsQuic consumer; compatibility is checked separately.
  unsigned char is_queued = 0;
};

// Windows backend with one owner-thread IOCP consumer. Native overlapped I/O,
// synthetic wakeups and socket-readiness notifications share the same port.
// WSAEventSelect bridges readiness-style readers/writers without posting a
// receive or consuming their payload. Socket events and the timer signal the
// port directly through wait completion packets; no helper thread forwards
// them. All user and protocol callbacks execute on the owner.
class IocpEventLoop final : public EventLoop {
 protected:
  explicit IocpEventLoop(const Clock& clock);

 public:
  ~IocpEventLoop() override;
  NativeHandle native_handle() const override;
  const char* wait_mechanism() const override;
  bool SupportsEdgeTriggered() const override { return true; }
  // Owner only. Associate a handle with this port for caller-issued overlapped
  // operations. Handles and completion nodes remain caller-owned. Do not mix
  // native overlapped consumption and RegisterSocket readiness on the same
  // socket; there is no API here to detach an associated handle from an IOCP.
  base::Status AssociateHandle(HANDLE handle);
  // The owner dispatches this independent completion port in an execution
  // hook. Detach it before closing the borrowed handle.
  base::Status AttachCompletionPort(HANDLE port);
  void DetachCompletionPort(HANDLE port);
  // Owner-only synchronous rollback pump for adapters borrowing this IOCP.
  // Dispatches one native batch, including other owners' completion callbacks;
  // callers must tolerate reentrancy and retain all callback state. Does not
  // run ordinary tasks, execution hooks, or the full RunOnce loop.
  base::Status DispatchCompletionsForShutdown(uint32_t timeout_ms);
  // Thread-safe; never resubmit or free a node before its completion returns.
  // Enqueue a synthetic completion, not an overlapped read/write. bytes becomes
  // dwNumberOfBytesTransferred. Unlike WakeUp, successful submissions are not
  // coalesced. Caller synchronization must prevent concurrent node reuse.
  base::Status Submit(NativeCompletion& completion, uint32_t bytes = 0);
  void WakeUp() override;

 private:
  friend base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
      EventLoopType,
      const Clock&);

 private:
  base::Status Initialize() override;
  void Uninitialize() noexcept override;
  // After socket activity, try one ready completion before preparing a finite
  // wait. Otherwise arm the shared high-resolution timer and consume a batch.
  // Socket enumeration errors are returned with dispatch errors.
  base::Status Wait(Timestamp deadline) override;
  static void OnWake(NativeCompletionEvent* event);
  // Owner callback. Only consuming this packet permits another association;
  // logical task cancellation alone does not reclaim a queued notification.
  static void OnTimer(NativeCompletionEvent* event);
  base::Status AddSocketWatch(SocketFd fd,
                              uint64_t id,
                              SocketEventMask events) override;
  base::Status RemoveSocketWatch(SocketFd fd, uint64_t id) override;
  static void OnSocketReady(NativeCompletionEvent* event);
  struct SocketWatch;
  // Try to retract the native association/packet. A packet already taken into
  // the current native batch must keep its context alive until dispatch ends.
  static base::Status StopSocketWait(SocketWatch& watch);
  void ReclaimSocketWatches();

 private:
  struct Notification {
    // First-member prefix makes lpOverlapped recover the enclosing object.
    NativeCompletion completion;
    IocpEventLoop* loop = nullptr;
  };
  std::atomic<bool> wake_pending_{false};
  Notification wake_;
  // Owner-only arm cache and one-shot association. A cancelled/replaced timer
  // can leave its notification queued; the stable context lives through port
  // shutdown, and a pending association is never reused before consumption.
  Timestamp armed_deadline_ = Timestamp::Infinite();
  HANDLE port_ = nullptr;
  HANDLE external_port_ = nullptr;
  HANDLE timer_ = nullptr;
  HANDLE timer_packet_ = nullptr;
  bool timer_packet_pending_ = false;
  Notification timer_notification_;

 private:
  struct SocketWatch {
    ~SocketWatch();
    // Must remain first; the queued IOCP packet borrows this OVERLAPPED prefix.
    NativeCompletion completion;
    IocpEventLoop* loop = nullptr;
    SocketFd fd = kInvalidSocketFd;
    uint64_t id = 0;
    WSAEVENT event = WSA_INVALID_EVENT;
    HANDLE wait = nullptr;
    // Owner only. True covers both a waiting association and its queued packet.
    bool queued = false;
    bool active = false;
  };
  base::flat_hash_map<SocketFd, std::unique_ptr<SocketWatch>> socket_watches_;
  // After stopping a wait, a dequeued completion still owns a borrowed pointer.
  // Retain its watch until that packet is consumed or the port is closed.
  std::vector<std::unique_ptr<SocketWatch>> retired_socket_watches_;
  base::Status socket_status_;
  // Owner only. Real readiness in the preceding native batch permits one
  // nonblocking dequeue. Clear on each Wait so an idle socket cannot make
  // timer-driven workloads repeatedly query an empty completion port.
  bool poll_after_socket_event_ = false;
};
}  // namespace base
#endif  // BASE_IOCP_EVENT_LOOP_H_
