#ifndef BASE_EPOLL_EVENT_LOOP_H_
#define BASE_EPOLL_EVENT_LOOP_H_

#include <sys/epoll.h>

#include <atomic>
#include <cstdint>

#include "base/event_loop.h"

namespace base {

using NativeCompletionEvent = struct epoll_event;
// Borrowed context prefix stored in epoll_event::data.ptr. Adapters may embed
// it first in a larger stable-address node. The callback receives the native
// event on the owner thread; fd is recorded after successful ADD/MOD.
struct NativeCompletion {
  int fd = -1;
  void (*callback)(NativeCompletionEvent*) = nullptr;
};

// Linux/Android backend. eventfd coalesces cross-thread wakeups; deadline waits
// use epoll_pwait2 when available in the steady clock domain, otherwise one
// shared one-shot timerfd. No per-task kernel timer or periodic polling tick.
// Common socket APIs install EPOLLET watches; protocol adapters may instead
// register native descriptors below and own their completion-node lifetimes.
class EpollEventLoop final : public EventLoop {
 public:
  ~EpollEventLoop() override;
  NativeHandle native_handle() const override;
  const char* wait_mechanism() const override;
  bool SupportsEdgeTriggered() const override { return true; }
  // Owner only. DEL does not remove pointers from an already-dequeued batch;
  // keep nodes alive through that batch and drain ET descriptors in callbacks.
  // events is the native epoll mask. Registration borrows the descriptor and
  // completion; it does not close either on removal. Native registrations are
  // separate from EventLoop's socket listener registry.
  base::Status Register(int fd, uint32_t events, NativeCompletion& completion);
  // Replace the native interest mask/context of an existing registration.
  // Replacing a context does not invalidate copies already returned by epoll.
  base::Status Modify(int fd, uint32_t events, NativeCompletion& completion);
  base::Status Unregister(int fd);
  void WakeUp() override;

 private:
  friend base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
      const Clock&);
  friend class UdpSocket;
  // Only UdpSocket changes the native writable mask of its own ET watch.
  base::Status SetUdpWriteInterest(SocketFd fd, bool enabled);
  explicit EpollEventLoop(const Clock& clock);

 private:
  base::Status Initialize() override;
  void Uninitialize() noexcept override;
  // Compute remaining time again after EINTR. Kernel events are dispatched in
  // bounded batches; socket listener invocation remains in the base class.
  base::Status Wait(Timestamp deadline) override;
  // Keep task-only polling out of the native wait stack frame.
  base::Status WaitAndDispatchEvents(Timestamp deadline);
  base::Status UpdateRegistration(int operation,
                                  int fd,
                                  uint32_t events,
                                  NativeCompletion& completion);
  static void OnWake(NativeCompletionEvent* event);
  static void OnTimer(NativeCompletionEvent* event);
  base::Status AddSocketWatch(SocketFd fd,
                              uint64_t id,
                              SocketEventMask events) override;
  base::Status RemoveSocketWatch(SocketFd fd, uint64_t id) override;
  static void OnSocketReady(NativeCompletionEvent* event);
  // Called only after the complete native batch, when successfully removed
  // watches can no longer be referenced by that batch's data.ptr values.
  void ReclaimSocketWatches();

 private:
  struct Notification {
    // Must remain first: native dispatch recovers the enclosing notification
    // from the address of its completion prefix.
    NativeCompletion completion;
    EpollEventLoop* loop = nullptr;
  };
  // Only the first producer in a wake cycle writes eventfd. This coalesces
  // notifications, not tasks; every accepted task remains in scheduler queues.
  std::atomic<bool> wake_pending_{false};
  Notification wake_;
  // Cache of the one-shot arm. Expiration is acknowledged by the next settime.
  Timestamp armed_deadline_ = Timestamp::Infinite();
  bool timer_expired_ = false;
  int port_ = -1;
  bool precise_wait_ = false;
  Notification timer_;
  // Sticky after native registration or handle exposure. Without either, only
  // our wake/timer descriptors exist and a zero-time poll has no user I/O to
  // deliver. Handle exposure disables this shortcut for unmanaged adapters.

 private:
  struct SocketWatch {
    // Same prefix rule as Notification. Public listener ownership stays in
    // EventLoop; this object only maps native readiness to (fd, generation).
    NativeCompletion completion;
    EpollEventLoop* loop = nullptr;
    uint64_t id = 0;
    bool active = true;
    bool reclaimable = false;  // True only after a successful EPOLL_CTL_DEL.
  };
  base::flat_hash_map<SocketFd, std::unique_ptr<SocketWatch>> socket_watches_;
  // Failed DEL nodes remain here until port close; successfully removed nodes
  // survive only until the end of any currently dispatching native batch.
  std::vector<std::unique_ptr<SocketWatch>> retired_socket_watches_;
  bool dispatching_native_ = false;
};

}  // namespace base
#endif  // BASE_EPOLL_EVENT_LOOP_H_
