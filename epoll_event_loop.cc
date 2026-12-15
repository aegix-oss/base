#include "base/epoll_event_loop.h"

#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#if defined(BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
#include <linux/time_types.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <cerrno>
#include <limits>

#include "base/check.h"
#include "base/dispatch_completions.h"
#include "base/logging.h"

namespace base {
namespace {
#if defined(BASE_HAVE_EPOLL_PWAIT2) || defined(BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
int PreciseWait(int port,
                epoll_event* events,
                int count,
                const timespec* timeout) {
#if defined(BASE_HAVE_EPOLL_PWAIT2)
  return epoll_pwait2(port, events, count, timeout, nullptr);
#else
  // Use the UAPI time64 layout explicitly. The syscall number comes from the
  // target headers; old headers and 32-bit targets retain the timerfd fallback.
  __kernel_timespec kernel_timeout{};
  if (timeout) {
    kernel_timeout.tv_sec = timeout->tv_sec;
    kernel_timeout.tv_nsec = timeout->tv_nsec;
  }
  return static_cast<int>(syscall(__NR_epoll_pwait2, port, events, count,
                                  timeout ? &kernel_timeout : nullptr, nullptr,
                                  0));
#endif
}
#endif

base::Status SystemError(const char* operation, int fd = -1) {
  const int error = errno;
  const auto status = base::ErrnoToStatus(error, operation);
  BASE_LOG_EVERY_N_SEC(Error, 5, "EpollEventLoop fd={} errno={} {}", fd, error,
                       status.ToString());
  return status;
}
void DrainWakeCounter(int fd) {
  // A successful read resets the entire non-semaphore eventfd counter, and
  // writers stay coalesced until OnWake clears wake_pending_ below.
  // Unlike a socket, it needs no further read just to observe EAGAIN.
  uint64_t value;
  ssize_t result;
  do {
    result = read(fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
  const int error = errno;
  if (!(result == sizeof(value) || (result < 0 && error == EAGAIN))) {
    BASE_FATAL("EpollEventLoop counter read failed: fd={} errno={}", fd, error);
  }
}
}  // namespace

EpollEventLoop::~EpollEventLoop() {
  CheckClosed();
}

void EpollEventLoop::Uninitialize() noexcept {
  // Tear down watches while the queue still exists. Retired contexts remain
  // owned by members until after port close, including failed-DEL contexts.
  if (timer_.completion.fd >= 0) {
    if (close(timer_.completion.fd) < 0) {
      (void)SystemError("close(timerfd)", timer_.completion.fd);
    }
  }
  if (wake_.completion.fd >= 0) {
    if (close(wake_.completion.fd) < 0) {
      (void)SystemError("close(eventfd)", wake_.completion.fd);
    }
  }
  if (port_ >= 0) {
    if (close(port_) < 0) {
      (void)SystemError("close(epoll)", port_);
    }
  }
  timer_.completion.fd = -1;
  wake_.completion.fd = -1;
  port_ = -1;
  socket_watches_.clear();
  retired_socket_watches_.clear();
}

NativeHandle EpollEventLoop::native_handle() const {
  if (!IsBound()) {
    return -1;
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  return port_;
}

const char* EpollEventLoop::wait_mechanism() const {
  return precise_wait_ ? "epoll_pwait2" : "epoll + one-shot timerfd";
}

base::Status EpollEventLoop::Register(int fd,
                                      uint32_t events,
                                      NativeCompletion& completion) {
  native_io_used_.store(true, std::memory_order_relaxed);
  return UpdateRegistration(EPOLL_CTL_ADD, fd, events, completion);
}

base::Status EpollEventLoop::Modify(int fd,
                                    uint32_t events,
                                    NativeCompletion& completion) {
  return UpdateRegistration(EPOLL_CTL_MOD, fd, events, completion);
}

base::Status EpollEventLoop::Unregister(int fd) {
  BASE_CHECK(IsOnLoopThread());
  if (epoll_ctl(port_, EPOLL_CTL_DEL, fd, nullptr) < 0) {
    return SystemError("epoll DEL", fd);
  }
  return base::OkStatus();
}

void EpollEventLoop::WakeUp() {
  if (!IsBound()) {
    return;
  }
  // Every coalesced wake publishes preceding task/lifecycle changes. OnWake's
  // acquire exchange observes the last producer in this release sequence.
  // A read-only true shortcut cannot publish changes made by that producer.
  if (wake_pending_.exchange(true, std::memory_order_release)) {
    return;
  }
  const uint64_t value = 1;
  ssize_t result;
  do {
    result = write(wake_.completion.fd, &value, sizeof(value));
  } while (result < 0 && errno == EINTR);
  const int error = errno;
  // A saturated eventfd is already readable, so EAGAIN still guarantees an
  // outstanding wake rather than requiring a retry loop that could burn CPU.
  if (!(result == sizeof(value) || (result < 0 && error == EAGAIN))) {
    BASE_FATAL("EpollEventLoop wake write failed: fd={} errno={}",
               wake_.completion.fd, error);
  }
}

EpollEventLoop::EpollEventLoop(const Clock& clock) : EventLoop(clock) {
  native_io_used_.store(false, std::memory_order_relaxed);
}

base::Status EpollEventLoop::Initialize() {
  port_ = epoll_create1(EPOLL_CLOEXEC);
  if (port_ < 0) {
    return SystemError("epoll_create1");
  }
  wake_.loop = this;
  wake_.completion.callback = OnWake;
  wake_.completion.fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wake_.completion.fd < 0) {
    return SystemError("eventfd");
  }
  auto status = UpdateRegistration(EPOLL_CTL_ADD, wake_.completion.fd,
                                   EPOLLIN | EPOLLET, wake_.completion);
  if (!status.ok()) {
    return status;
  }
#if defined(BASE_HAVE_EPOLL_PWAIT2) || defined(BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
  // Compile-time availability does not guarantee runtime kernel support.
  // Clock always uses CLOCK_MONOTONIC, matching this relative timeout path.
  {
    epoll_event event;
    timespec zero{};
    const int result = PreciseWait(port_, &event, 1, &zero);
    if (result >= 0) {
      precise_wait_ = true;
    } else if (errno != ENOSYS && errno != EINTR) {
      return SystemError("epoll_pwait2");
    } else {
      const int error = errno;
      BASE_LOG_ONCE(Info,
                    "EpollEventLoop epoll_pwait2 probe failed: errno={}; using "
                    "epoll with one-shot timerfd",
                    error);
    }
  }
#endif
  if (!precise_wait_) {
    // One descriptor represents the earliest scheduler deadline, regardless of
    // the number of delayed tasks and reusable timers in the shared heap.
    timer_.loop = this;
    timer_.completion.callback = OnTimer;
    timer_.completion.fd =
        timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer_.completion.fd < 0) {
      return SystemError("timerfd_create");
    }
    return UpdateRegistration(EPOLL_CTL_ADD, timer_.completion.fd,
                              EPOLLIN | EPOLLET, timer_.completion);
  }
  return base::OkStatus();
}

base::Status EpollEventLoop::Wait(Timestamp deadline) {
  BASE_DCHECK(IsOnLoopThread());
  if (deadline == Timestamp::Zero() &&
      !native_io_used_.load(std::memory_order_relaxed)) {
    // Scheduler queues and deadlines are checked by RunOnce itself. Leave any
    // coalesced wake pending; the next blocking wait will consume it normally.
    return base::OkStatus();
  }
  return WaitAndDispatchEvents(deadline);
}

base::Status EpollEventLoop::WaitAndDispatchEvents(Timestamp deadline) {
  epoll_event events[64];
  int count;
  for (;;) {
    const bool infinite = deadline.IsInfinite();
    int64_t remaining_us = 0;
    if (!infinite && deadline > Timestamp::Zero()) {
      const auto now = clock().Now();
      if (deadline > now) {
        remaining_us = deadline.ToMicroseconds() - now.ToMicroseconds();
      }
    }
    const bool poll = !infinite && remaining_us == 0;
    // Timestamps are already integral microseconds. Preserve that precision
    // directly, including saturation when time_t is narrower than int64_t.
    timespec timeout{};
    const auto max_seconds =
        std::numeric_limits<decltype(timeout.tv_sec)>::max();
    if (remaining_us / 1000000 > max_seconds) {
      timeout.tv_sec = max_seconds;
      timeout.tv_nsec = 999999999;
    } else {
      timeout.tv_sec = remaining_us / 1000000;
      timeout.tv_nsec = (remaining_us % 1000000) * 1000;
    }
#if defined(BASE_HAVE_EPOLL_PWAIT2) || defined(BASE_HAVE_EPOLL_PWAIT2_SYSCALL)
    if (precise_wait_) {
      count =
          poll ? epoll_wait(port_, events, 64, 0)
               : PreciseWait(port_, events, 64, infinite ? nullptr : &timeout);
    } else
#endif
    {
      // EPOLLET reports this one-shot expiration only once. Defer its reset
      // through zero-time polls and combine it with the next blocking arm.
      if (!poll && (timer_expired_ || deadline != armed_deadline_)) {
        itimerspec arm{};
        if (!infinite && !poll) {
          arm.it_value = timeout;
        }
        if (timerfd_settime(timer_.completion.fd, 0, &arm, nullptr) < 0) {
          return SystemError("timerfd_settime");
        }
        armed_deadline_ = poll ? Timestamp::Infinite() : deadline;
        timer_expired_ = false;
      }
      count = epoll_wait(port_, events, 64, poll ? 0 : -1);
    }
    if (count >= 0) {
      break;
    }
    if (errno != EINTR) {
      return SystemError("epoll wait");
    }
  }
  // A native callback can unregister another descriptor in this same batch.
  // Delay reclamation of built-in watches until all returned pointers are used.
  dispatching_native_ = true;
  auto status = internal::DispatchCompletions<NativeCompletion>(
      events, count,
      [](const NativeCompletionEvent& event) { return event.data.ptr; });
  dispatching_native_ = false;
  ReclaimSocketWatches();
  return status;
}

base::Status EpollEventLoop::UpdateRegistration(int operation,
                                                int fd,
                                                uint32_t events,
                                                NativeCompletion& completion) {
  BASE_CHECK(IsOnLoopThread());
  if (!completion.callback) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "EpollEventLoop rejected empty completion callback: fd={}",
        fd);
    return base::InvalidArgumentError("empty completion");
  }
  epoll_event event{};
  event.events = events;
  event.data.ptr = &completion;
  if (epoll_ctl(port_, operation, fd, &event) < 0) {
    return SystemError(operation == EPOLL_CTL_ADD ? "epoll ADD" : "epoll MOD",
                       fd);
  }
  completion.fd = fd;
  return base::OkStatus();
}

void EpollEventLoop::OnWake(NativeCompletionEvent* event) {
  auto* wake = static_cast<Notification*>(event->data.ptr);
  DrainWakeCounter(wake->completion.fd);
  // A post coalesced before this clear remains visible in scheduler queues.
  // A post after the clear writes a fresh notification for the next wait.
  (void)wake->loop->wake_pending_.exchange(false, std::memory_order_acquire);
}

void EpollEventLoop::OnTimer(NativeCompletionEvent* event) {
  auto* timer = static_cast<Notification*>(event->data.ptr);
  // Timerfd expiration only wakes the loop. The common scheduler checks actual
  // deadlines and cancellation before invoking any delayed task or Timer.
  // The next wait resets the unread counter with timerfd_settime, combining
  // acknowledgement with its next arm/disarm instead of a separate read.
  timer->loop->timer_expired_ = true;
}

base::Status EpollEventLoop::AddSocketWatch(SocketFd fd,
                                            uint64_t id,
                                            SocketEventMask events) {
  auto watch = std::make_unique<SocketWatch>();
  watch->completion.callback = OnSocketReady;
  watch->loop = this;
  watch->id = id;
  uint32_t mask = EPOLLET;
  if (events & kSocketEventReadable) {
    mask |= EPOLLIN;
  }
  if (events & kSocketEventWritable) {
    mask |= EPOLLOUT;
  }
  auto status = Register(fd, mask, watch->completion);
  if (status.ok()) {
    socket_watches_.emplace(fd, std::move(watch));
  }
  return status;
}

#if defined(__linux__) && defined(__x86_64__) && defined(__clang__) && \
    !defined(__ANDROID__) && defined(__cpp_rtti)
base::Status EpollEventLoop::SetUdpWriteInterest(SocketFd fd, bool enabled) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end()) {
    return base::NotFoundError("UDP socket watch not found");
  }
  uint32_t events = EPOLLET | EPOLLIN;
  if (enabled) {
    events |= EPOLLOUT;
  }
  return Modify(fd, events, it->second->completion);
}
#endif

base::Status EpollEventLoop::RemoveSocketWatch(SocketFd fd, uint64_t id) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end() || it->second->id != id) {
    BASE_LOG_EVERY_N_SEC(
        Error, 5, "EpollEventLoop::RemoveSocketWatch missing fd={} id={}", fd,
        id);
    return base::NotFoundError("socket watch not found");
  }
  auto watch = std::move(it->second);
  socket_watches_.erase(it);
  watch->active = false;
  auto status = Unregister(fd);
  watch->reclaimable = status.ok();
  // A failed DEL may leave the kernel holding this pointer until port close.
  if (dispatching_native_ || !status.ok()) {
    retired_socket_watches_.push_back(std::move(watch));
  }
  return status;
}

void EpollEventLoop::OnSocketReady(NativeCompletionEvent* event) {
  auto* watch = static_cast<SocketWatch*>(event->data.ptr);
  if (!watch->active) {
    return;
  }
  SocketEventMask events = 0;
  if (event->events & EPOLLIN) {
    events |= kSocketEventReadable;
  }
  if (event->events & EPOLLOUT) {
    events |= kSocketEventWritable;
  }
  if (event->events & (EPOLLERR | EPOLLHUP)) {
    events |= kSocketEventError;
  }
  watch->loop->NotifySocketEvent(watch->completion.fd, watch->id, events);
}

void EpollEventLoop::ReclaimSocketWatches() {
  retired_socket_watches_.erase(
      std::remove_if(retired_socket_watches_.begin(),
                     retired_socket_watches_.end(),
                     [](const auto& watch) { return watch->reclaimable; }),
      retired_socket_watches_.end());
}
}  // namespace base
