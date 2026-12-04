#include "base/kqueue_event_loop.h"
#include "base/time_delta_posix.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

#include "absl/log/absl_check.h"
#include "absl/log/absl_log.h"
#include "base/dispatch_completions.h"

namespace base {
namespace {
absl::Status SystemError(const char* operation, int fd = -1) {
  const int error = errno;
  const auto status = absl::ErrnoToStatus(error, operation);
  ABSL_LOG_EVERY_N_SEC(ERROR, 5)
      << "KqueueEventLoop fd=" << fd << " errno=" << error << ' ' << status;
  return status;
}
}  // namespace

KqueueEventLoop::~KqueueEventLoop() {
  // Member-owned retired watches outlive port close, so failed EV_DELETE calls
  // cannot leave the kernel referencing already-freed udata during teardown.
  StopAcceptingTasks();
  CloseSockets();
  if (port_ >= 0) {
    if (close(port_) < 0) {
      (void)SystemError("close(kqueue)", port_);
    }
  }
}

NativeHandle KqueueEventLoop::native_handle() const {
  return port_;
}

const char* KqueueEventLoop::wait_mechanism() const {
  return clock().UsesSteadyClock() ? "kqueue timespec wait"
                                   : "kqueue + continuous one-shot timer";
}

absl::Status KqueueEventLoop::Register(int fd,
                                       int16_t filter,
                                       uint16_t flags,
                                       NativeCompletion& completion) {
  ABSL_CHECK(IsOnLoopThread());
  if (!completion.callback) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "KqueueEventLoop rejected empty completion callback: fd=" << fd;
    return absl::InvalidArgumentError("empty completion");
  }
  struct kevent change;
  EV_SET(&change, fd, filter, flags | EV_ADD, 0, 0, &completion);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent ADD", fd);
  }
  completion.handle = fd;
  return absl::OkStatus();
}

absl::Status KqueueEventLoop::Unregister(int fd, int16_t filter) {
  ABSL_CHECK(IsOnLoopThread());
  struct kevent change;
  EV_SET(&change, fd, filter, EV_DELETE, 0, 0, nullptr);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent DELETE", fd);
  }
  return absl::OkStatus();
}

void KqueueEventLoop::WakeUp() {
  // One pending EVFILT_USER notification is enough to make the owner inspect
  // all published tasks. Do not issue a kevent change for every producer post.
  if (wake_pending_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  struct kevent change;
  // A NOTE_TRIGGER update also replaces udata on Darwin.
  EV_SET(&change, wake_.completion.handle, EVFILT_USER, 0, NOTE_TRIGGER, 0,
         &wake_.completion);
  int result;
  do {
    result = kevent(port_, &change, 1, nullptr, 0, nullptr);
  } while (result < 0 && errno == EINTR);
  const int error = errno;
  ABSL_CHECK(result == 0) << "KqueueEventLoop wake failed: errno=" << error;
}

KqueueEventLoop::KqueueEventLoop(const Clock& clock) : EventLoop(clock) {}

absl::Status KqueueEventLoop::Initialize() {
  port_ = kqueue();
  if (port_ < 0) {
    return SystemError("kqueue");
  }
  if (fcntl(port_, F_SETFD, FD_CLOEXEC) < 0) {
    return SystemError("fcntl");
  }
  wake_.loop = this;
  // Stable object addresses provide per-loop synthetic identifiers without
  // consuming a separate fd for the wake or the one-shot timer.
  wake_.completion.handle = reinterpret_cast<uintptr_t>(&wake_);
  wake_.completion.callback = OnWake;
  timer_.loop = this;
  timer_.completion.handle = reinterpret_cast<uintptr_t>(&timer_);
  timer_.completion.callback = OnTimer;
  struct kevent change;
  EV_SET(&change, wake_.completion.handle, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
         &wake_.completion);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent ADD");
  }
  return absl::OkStatus();
}

absl::Status KqueueEventLoop::Wait(Timestamp deadline) {
  ABSL_CHECK(IsOnLoopThread());
  struct kevent events[64];
  const bool infinite = deadline.IsInfinite();
  const bool poll = deadline == Timestamp::Zero();
  int count;
  for (;;) {
    // Infinity is a wait mode, not a finite timestamp to subtract. Polling and
    // indefinite waits also do not need a clock read or timeout conversion.
    const auto remaining =
        infinite ? TimeDelta::Infinite()
        : poll   ? TimeDelta::Zero()
                 : std::max(deadline - clock().Now(), TimeDelta::Zero());
    timespec timeout{};
    if (!infinite && !poll) {
      timeout = base::ToTimespec(remaining);
    }
    // Match waiting to Clock's suspend semantics. A plain relative kevent wait
    // is used for the steady clock; the default continuous clock uses a timer
    // carrying NOTE_MACH_CONTINUOUS_TIME instead of polling for elapsed sleep.
    if (!clock().UsesSteadyClock() && remaining > base::TimeDelta::Zero()) {
      if (deadline != armed_deadline_) {
        // Update only when the nearest deadline changes. Infinity removes an
        // old arm; finite deadlines replace it with a single one-shot event.
        struct kevent change;
        if (infinite) {
          EV_SET(&change, timer_.completion.handle, EVFILT_TIMER, EV_DELETE, 0,
                 0, nullptr);
        } else {
          EV_SET(&change, timer_.completion.handle, EVFILT_TIMER,
                 EV_ADD | EV_ONESHOT,
                 NOTE_USECONDS | NOTE_MACH_CONTINUOUS_TIME | NOTE_CRITICAL,
                 remaining.ToMicroseconds(), &timer_.completion);
        }
        if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
          return SystemError("kevent timer");
        }
        armed_deadline_ = deadline;
      }
      count = kevent(port_, nullptr, 0, events, 64, nullptr);
    } else {
      count =
          kevent(port_, nullptr, 0, events, 64, infinite ? nullptr : &timeout);
    }
    if (count >= 0) {
      break;
    }
    if (errno != EINTR) {
      return SystemError("kevent wait");
    }
  }
  // kevent can return both filters for one watch in a single batch. Removing a
  // watch from one callback must not free udata still referenced by the other.
  dispatching_native_ = true;
  auto status = internal::DispatchCompletions<NativeCompletion>(
      events, count,
      [](const NativeCompletionEvent& event) { return event.udata; });
  dispatching_native_ = false;
  ReclaimSocketWatches();
  return status;
}

void KqueueEventLoop::OnWake(NativeCompletionEvent* event) {
  auto* wake = static_cast<Notification*>(event->udata);
  wake->loop->wake_pending_.store(false, std::memory_order_release);
}

void KqueueEventLoop::OnTimer(NativeCompletionEvent* event) {
  // Expiration is a wake signal only; common scheduler generation/deadline
  // checks decide which callbacks are still eligible to run.
  auto* timer = static_cast<Notification*>(event->udata);
  timer->loop->armed_deadline_ = Timestamp::Infinite();
}

absl::Status KqueueEventLoop::AddSocketWatch(SocketFd fd,
                                             uint64_t id,
                                             SocketEventMask events) {
  auto watch = std::make_unique<SocketWatch>();
  watch->completion.callback = OnSocketReady;
  watch->loop = this;
  watch->id = id;
  // EOF/errors arrive with a read or write filter, not a separate filter.
  if (events & (kSocketEventReadable | kSocketEventError)) {
    auto status = Register(fd, EVFILT_READ, EV_CLEAR, watch->completion);
    if (!status.ok()) {
      return status;
    }
    watch->readable = true;
  }
  if (events & kSocketEventWritable) {
    auto status = Register(fd, EVFILT_WRITE, EV_CLEAR, watch->completion);
    if (!status.ok()) {
      watch->active = false;
      // Roll back a successful read filter if write setup failed. Keep its
      // context until port close when rollback cannot detach the kernel entry.
      if (watch->readable && !Unregister(fd, EVFILT_READ).ok()) {
        retired_socket_watches_.push_back(std::move(watch));
      }
      return status;
    }
    watch->writable = true;
  }
  socket_watches_.emplace(fd, std::move(watch));
  return absl::OkStatus();
}

absl::Status KqueueEventLoop::RemoveSocketWatch(SocketFd fd, uint64_t id) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end() || it->second->id != id) {
    ABSL_LOG_EVERY_N_SEC(ERROR, 5)
        << "KqueueEventLoop::RemoveSocketWatch missing fd=" << fd
        << " id=" << id;
    return absl::NotFoundError("socket watch not found");
  }
  auto watch = std::move(it->second);
  socket_watches_.erase(it);
  watch->active = false;
  absl::Status status;
  if (watch->readable) {
    status.Update(Unregister(fd, EVFILT_READ));
  }
  if (watch->writable) {
    status.Update(Unregister(fd, EVFILT_WRITE));
  }
  watch->reclaimable = status.ok();
  // Every installed filter must be detached before reclamation is possible.
  if (dispatching_native_ || !status.ok()) {
    retired_socket_watches_.push_back(std::move(watch));
  }
  return status;
}

void KqueueEventLoop::OnSocketReady(NativeCompletionEvent* event) {
  auto* watch = static_cast<SocketWatch*>(event->udata);
  if (!watch->active) {
    return;
  }
  SocketEventMask events = 0;
  if (event->filter == EVFILT_READ) {
    events |= kSocketEventReadable;
  }
  if (event->filter == EVFILT_WRITE) {
    events |= kSocketEventWritable;
  }
  if (event->flags & (EV_ERROR | EV_EOF)) {
    events |= kSocketEventError;
  }
  watch->loop->NotifySocketEvent(
      static_cast<SocketFd>(watch->completion.handle), watch->id, events);
}

void KqueueEventLoop::ReclaimSocketWatches() {
  retired_socket_watches_.erase(
      std::remove_if(retired_socket_watches_.begin(),
                     retired_socket_watches_.end(),
                     [](const auto& watch) { return watch->reclaimable; }),
      retired_socket_watches_.end());
}
}  // namespace base
