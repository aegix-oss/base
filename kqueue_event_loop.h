#ifndef BASE_KQUEUE_EVENT_LOOP_H_
#define BASE_KQUEUE_EVENT_LOOP_H_

#include <sys/event.h>
#include <atomic>
#include <cstdint>
#include "base/event_loop.h"

namespace base {

using NativeCompletionEvent = struct kevent;
// Borrowed context prefix stored in kevent::udata. The handle identifies the
// registered fd (or an internal synthetic event); callback runs on the owner.
// Embed first in a stable-address adapter node when more context is needed.
struct NativeCompletion {
  uintptr_t handle = 0;
  void (*callback)(NativeCompletionEvent*) = nullptr;
};

// macOS backend. EVFILT_USER coalesces producer wakeups. Steady-clock deadlines
// use the kevent timespec timeout; suspend-aware deadlines use one continuous
// EVFILT_TIMER. Read/write readiness uses separate EV_CLEAR filters but shares
// the common EventLoop listener and generation checks.
class KqueueEventLoop final : public EventLoop {
 public:
  ~KqueueEventLoop() override;
  NativeHandle native_handle() const override;
  const char* wait_mechanism() const override;
  bool SupportsEdgeTriggered() const override { return true; }
  // Owner only. Nodes must outlive callbacks in already-dequeued batches.
  // Registers one native (fd, filter) pair, adding EV_ADD to caller flags.
  // The caller owns the fd and completion; removal does not close either.
  // Read/write filters may share a context, whose lifetime covers both filters.
  absl::Status Register(int fd,
                        int16_t filter,
                        uint16_t flags,
                        NativeCompletion& completion);
  // Removes only this filter, not other filters installed for the same fd.
  absl::Status Unregister(int fd, int16_t filter);
  void WakeUp() override;

 private:
  friend absl::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
      const Clock&);
  explicit KqueueEventLoop(const Clock& clock);

 private:
  absl::Status Initialize();
  // Recompute relative time after EINTR; dispatch native callbacks before
  // returning to EventLoop's shared socket/timer processing phases.
  absl::Status Wait(Timestamp deadline) override;
  static void OnWake(NativeCompletionEvent* event);
  static void OnTimer(NativeCompletionEvent* event);
  absl::Status AddSocketWatch(SocketFd fd,
                              uint64_t id,
                              SocketEventMask events) override;
  absl::Status RemoveSocketWatch(SocketFd fd, uint64_t id) override;
  static void OnSocketReady(NativeCompletionEvent* event);
  void ReclaimSocketWatches();

 private:
  struct Notification {
    // Prefix must be first so udata can recover the enclosing notification.
    NativeCompletion completion;
    KqueueEventLoop* loop = nullptr;
  };

 private:
  std::atomic<bool> wake_pending_{false};
  Notification wake_;
  // Cache only the continuous one-shot timer arm, not steady timespec waits.
  Timestamp armed_deadline_ = Timestamp::Infinite();
  int port_ = -1;
  Notification timer_;

 private:
  struct SocketWatch {
    // Both native filters point at this first-member completion prefix.
    NativeCompletion completion;
    KqueueEventLoop* loop = nullptr;
    uint64_t id = 0;
    // Record which filters were actually installed, including partial setup.
    bool readable = false;
    bool writable = false;
    bool active = true;
    bool reclaimable = false;
  };
  absl::flat_hash_map<SocketFd, std::unique_ptr<SocketWatch>> socket_watches_;
  // Successful removals wait for the native batch to finish; failed removals
  // keep their udata alive until the kqueue is closed.
  std::vector<std::unique_ptr<SocketWatch>> retired_socket_watches_;
  bool dispatching_native_ = false;
};
}  // namespace base
#endif  // BASE_KQUEUE_EVENT_LOOP_H_
