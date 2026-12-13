#include "base/kqueue_event_loop.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

#include "base/check.h"
#include "base/dispatch_completions.h"
#include "base/logging.h"
#include "base/time_delta_posix.h"

namespace base {
namespace {
base::Status SystemError(const char* operation, int fd = -1) {
  const int error = errno;
  const auto status = base::ErrnoToStatus(error, operation);
  BASE_LOG_EVERY_N_SEC(Error, 5, "KqueueEventLoop fd={} errno={} {}", fd, error,
                       status.ToString());
  return status;
}
}  // namespace

KqueueEventLoop::~KqueueEventLoop() {
  CheckClosed();
}

void KqueueEventLoop::Uninitialize() noexcept {
  // Member-owned retired watches outlive port close, so failed EV_DELETE calls
  // cannot leave the kernel referencing already-freed udata during teardown.
  if (port_ >= 0) {
    if (close(port_) < 0) {
      (void)SystemError("close(kqueue)", port_);
    }
  }
  port_ = -1;
  socket_watches_.clear();
  retired_socket_watches_.clear();
}

NativeHandle KqueueEventLoop::native_handle() const {
  if (!IsBound()) {
    return -1;
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  return port_;
}

const char* KqueueEventLoop::wait_mechanism() const {
  return "kqueue timespec wait";
}

base::Status KqueueEventLoop::Register(int fd,
                                       int16_t filter,
                                       uint16_t flags,
                                       NativeCompletion& completion) {
  BASE_CHECK(IsOnLoopThread());
  native_io_used_.store(true, std::memory_order_relaxed);
  if (!completion.callback) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "KqueueEventLoop rejected empty completion callback: fd={}",
        fd);
    return base::InvalidArgumentError("empty completion");
  }
  struct kevent change;
  EV_SET(&change, fd, filter, flags | EV_ADD, 0, 0, &completion);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent ADD", fd);
  }
  completion.handle = fd;
  return base::OkStatus();
}

base::Status KqueueEventLoop::Unregister(int fd, int16_t filter) {
  BASE_CHECK(IsOnLoopThread());
  struct kevent change;
  EV_SET(&change, fd, filter, EV_DELETE, 0, 0, nullptr);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent DELETE", fd);
  }
  return base::OkStatus();
}

void KqueueEventLoop::WakeUp() {
  if (!IsBound()) {
    return;
  }
  // One pending EVFILT_USER notification is enough to make the owner inspect
  // all published tasks. Do not issue a kevent change for every producer post.
  // Every coalesced wake publishes preceding task/lifecycle changes. OnWake's
  // acquire exchange observes the last producer in this release sequence.
  // A read-only true shortcut cannot publish changes made by that producer.
  if (wake_pending_.exchange(true, std::memory_order_release)) {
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
  if (!(result == 0)) {
    BASE_FATAL("KqueueEventLoop wake failed: errno={}", error);
  }
}

KqueueEventLoop::KqueueEventLoop(const Clock& clock) : EventLoop(clock) {
  native_io_used_.store(false, std::memory_order_relaxed);
}

base::Status KqueueEventLoop::Initialize() {
  port_ = kqueue();
  if (port_ < 0) {
    return SystemError("kqueue");
  }
  if (fcntl(port_, F_SETFD, FD_CLOEXEC) < 0) {
    return SystemError("fcntl");
  }
  wake_.loop = this;
  // A stable object address provides a per-loop synthetic wake identifier
  // without consuming a separate fd.
  wake_.completion.handle = reinterpret_cast<uintptr_t>(&wake_);
  wake_.completion.callback = OnWake;
  struct kevent change;
  EV_SET(&change, wake_.completion.handle, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
         &wake_.completion);
  if (kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) {
    return SystemError("kevent ADD");
  }
  return base::OkStatus();
}

base::Status KqueueEventLoop::Wait(Timestamp deadline) {
  BASE_DCHECK(IsOnLoopThread());
  if (deadline == Timestamp::Zero() &&
      !native_io_used_.load(std::memory_order_relaxed)) {
    return base::OkStatus();
  }
  return WaitAndDispatchEvents(deadline);
}

base::Status KqueueEventLoop::WaitAndDispatchEvents(Timestamp deadline) {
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
    // Clock always uses the steady domain, matching a relative kevent wait.
    count =
        kevent(port_, nullptr, 0, events, 64, infinite ? nullptr : &timeout);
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
  (void)wake->loop->wake_pending_.exchange(false, std::memory_order_acquire);
}

base::Status KqueueEventLoop::AddSocketWatch(SocketFd fd,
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
  return base::OkStatus();
}

base::Status KqueueEventLoop::RemoveSocketWatch(SocketFd fd, uint64_t id) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end() || it->second->id != id) {
    BASE_LOG_EVERY_N_SEC(
        Error, 5, "KqueueEventLoop::RemoveSocketWatch missing fd={} id={}", fd,
        id);
    return base::NotFoundError("socket watch not found");
  }
  auto watch = std::move(it->second);
  socket_watches_.erase(it);
  watch->active = false;
  base::Status status;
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
