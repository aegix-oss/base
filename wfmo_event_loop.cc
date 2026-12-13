#include "base/wfmo_event_loop.h"

#include <algorithm>
#include <string>

#include "base/check.h"
#include "base/logging.h"
#include "base/win32_socket_events.h"

namespace base {
namespace {
base::Status WindowsError(const char* operation, DWORD error = GetLastError()) {
  const auto status = base::InternalError(std::string(operation) + ": " +
                                          std::to_string(error));
  BASE_LOG_EVERY_N_SEC(Error, 5, "WfmoEventLoop {}", status.ToString());
  return status;
}
}  // namespace

WfmoEventLoop::WfmoEventLoop(const Clock& clock) : EventLoop(clock) {}

WfmoEventLoop::~WfmoEventLoop() {
  CheckClosed();
}

void WfmoEventLoop::Uninitialize() noexcept {
  if (timer_) {
    if (!CancelWaitableTimer(timer_)) {
      (void)WindowsError("CancelWaitableTimer(destructor)");
    }
    if (!CloseHandle(timer_)) {
      (void)WindowsError("CloseHandle(timer)");
    }
  }
  if (wake_) {
    if (!CloseHandle(wake_)) {
      (void)WindowsError("CloseHandle(wake)");
    }
  }
  timer_ = nullptr;
  wake_ = nullptr;
  socket_watches_.clear();
}

NativeHandle WfmoEventLoop::native_handle() const {
  return nullptr;  // A wait set is not an IOCP or a single borrowed queue.
}

const char* WfmoEventLoop::wait_mechanism() const {
  return "WFMO + high-resolution waitable timer";
}

void WfmoEventLoop::WakeUp() {
  if (!IsBound()) {
    return;
  }
  // Every coalesced wake publishes preceding task/lifecycle changes. OnWake's
  // acquire exchange observes the last producer in this release sequence.
  // A read-only true shortcut cannot publish changes made by that producer.
  if (wake_pending_.exchange(true, std::memory_order_release)) {
    return;
  }
  if (!SetEvent(wake_)) {
    const DWORD error = GetLastError();
    BASE_FATAL("WfmoEventLoop::WakeUp SetEvent failed: {}", error);
  }
}

base::Status WfmoEventLoop::Initialize() {
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!wake_) {
    return WindowsError("CreateEventW");
  }
  // Auto-reset, high resolution, no system-wide timer-resolution request.
  // Match IOCP's explicit failure on systems lacking this capability.
  timer_ =
      CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
  if (!timer_) {
    return WindowsError("CreateWaitableTimerExW(high resolution)");
  }
  return base::OkStatus();
}

base::Status WfmoEventLoop::Wait(Timestamp deadline) {
  BASE_DCHECK(IsOnLoopThread());
  RebuildWaitHandles();
  const bool poll_socket = socket_ready_streak_ == 2;
  const bool finite = deadline != Timestamp::Zero() && !deadline.IsInfinite();
  const bool nonblocking = deadline == Timestamp::Zero();
  int64_t remaining_us =
      finite ? deadline.ToMicroseconds() - clock().Now().ToMicroseconds() : 0;
  if (nonblocking || (poll_socket && finite && remaining_us > 0 &&
                      deadline != armed_deadline_)) {
    // Continuous readiness needs no timer setup. One empty probe ends this
    // fast path, so idle sockets cannot add a poll to every timer-driven turn.
    // An unchanged arm needs no setup: the main wait already checks readiness.
    // Due timers are handled by the common scheduler. Include a pending wake
    // so ordinary work does not leave an extra empty turn for the next wait.
    // A later producer publication still interrupts the full blocking wait.
    DWORD poll_count = wait_count_ - 2;
    if (wake_pending_.load(std::memory_order_acquire)) {
      ++poll_count;
    }
    DWORD result = WAIT_TIMEOUT;
    if (poll_count == 1) {
      result = WaitForSingleObjectEx(handles_[0], 0, FALSE);
      if (result == WAIT_FAILED) {
        socket_ready_streak_ = 0;
        return WindowsError("WaitForSingleObjectEx(poll)");
      }
    } else if (poll_count > 1) {
      result = WaitForMultipleObjectsEx(poll_count, handles_.data(), FALSE, 0,
                                        FALSE);
    }
    if (result != WAIT_TIMEOUT) {
      return DispatchWaitResult(result);
    }
    socket_ready_streak_ = 0;
    if (nonblocking) {
      return base::OkStatus();
    }
    remaining_us = deadline.ToMicroseconds() - clock().Now().ToMicroseconds();
  }
  // Ordinary work causes a nonblocking poll, not a change to the next timer.
  // Keep its arm until the next blocking wait can reconcile the real deadline.
  if (deadline.IsInfinite() || (finite && remaining_us <= 0)) {
    if (!armed_deadline_.IsInfinite()) {
      if (!CancelWaitableTimer(timer_)) {
        return WindowsError("CancelWaitableTimer");
      }
      armed_deadline_ = Timestamp::Infinite();
    }
  } else if (finite && deadline != armed_deadline_) {
    LARGE_INTEGER due;
    // Deadlines have microsecond resolution; positive waits are at least 1us.
    constexpr int64_t max_wait_us = 24LL * 60 * 60 * 1000000;
    due.QuadPart = -std::min(remaining_us, max_wait_us) * 10;
    if (!SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0)) {
      return WindowsError("SetWaitableTimerEx");
    }
    armed_deadline_ = deadline;
  }
  // Using a second, millisecond timeout would sacrifice submillisecond waits
  // or race the high-resolution timer. I/O and cross-thread posts interrupt it.
  const DWORD timeout =
      deadline.IsInfinite() || remaining_us > 0 ? INFINITE : 0;
  return DispatchWaitResult(WaitForMultipleObjectsEx(
      wait_count_, handles_.data(), FALSE, timeout, FALSE));
}

base::Status WfmoEventLoop::AddSocketWatch(SocketFd fd,
                                           uint64_t id,
                                           SocketEventMask events) {
  if (socket_watches_.size() >= kMaxSockets) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "WfmoEventLoop socket capacity reached: {}", kMaxSockets);
    return base::ResourceExhaustedError(
        "WFMO supports at most 62 socket watches");
  }
  auto watch = std::make_unique<SocketWatch>();
  watch->fd = fd;
  watch->id = id;
  watch->event = WSACreateEvent();
  if (watch->event == WSA_INVALID_EVENT) {
    return WindowsError("WSACreateEvent", WSAGetLastError());
  }
  if (WSAEventSelect(fd, watch->event, internal::SocketNetworkEvents(events)) ==
      SOCKET_ERROR) {
    return WindowsError("WSAEventSelect", WSAGetLastError());
  }
  socket_watches_.emplace(fd, std::move(watch));
  handles_dirty_ = true;
  return base::OkStatus();
}

base::Status WfmoEventLoop::RemoveSocketWatch(SocketFd fd, uint64_t id) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end() || it->second->id != id) {
    BASE_LOG_EVERY_N_SEC(Error, 5, "WfmoEventLoop missing watch fd={}", fd);
    return base::NotFoundError("socket watch not found");
  }
  base::Status status;
  if (WSAEventSelect(fd, nullptr, 0) == SOCKET_ERROR) {
    status = WindowsError("WSAEventSelect(unregister)", WSAGetLastError());
  }
  // Only the owner touches the wait set, and listeners run after Wait returns.
  // No queued native packet borrows this node after removal.
  socket_watches_.erase(it);
  handles_dirty_ = true;
  return status;
}

void WfmoEventLoop::RebuildWaitHandles() {
  if (!handles_dirty_) {
    return;
  }
  wait_count_ = 0;
  for (const auto& entry : socket_watches_) {
    if (entry.second->failed) {
      continue;
    }
    handles_[wait_count_] = entry.second->event;
    watches_[wait_count_++] = entry.second.get();
  }
  // Ready sockets win over control signals. The common scheduler already
  // drains tasks and due timers on every turn, including socket-driven turns.
  // An unconsumed auto-reset wake stays signaled until sockets become idle.
  handles_[wait_count_++] = wake_;
  handles_[wait_count_++] = timer_;
  handles_dirty_ = false;
}

base::Status WfmoEventLoop::DispatchWaitResult(DWORD result) {
  if (result == WAIT_TIMEOUT) {
    socket_ready_streak_ = 0;
    return base::OkStatus();
  }
  if (result == WAIT_FAILED) {
    socket_ready_streak_ = 0;
    return WindowsError("WaitForMultipleObjectsEx");
  }
  if (result < WAIT_OBJECT_0 || result >= WAIT_OBJECT_0 + wait_count_) {
    socket_ready_streak_ = 0;
    BASE_LOG_EVERY_N_SEC(Error, 5, "WfmoEventLoop unexpected wait result={}",
                         result);
    return base::InternalError("unexpected WFMO result");
  }
  const DWORD index = result - WAIT_OBJECT_0;
  const DWORD socket_count = wait_count_ - 2;
  if (index >= socket_count) {
    socket_ready_streak_ = 0;
    if (index == socket_count) {
      (void)wake_pending_.exchange(false, std::memory_order_acquire);
    } else {
      armed_deadline_ = Timestamp::Infinite();
    }
    return base::OkStatus();
  }
  auto* watch = watches_[index];
  const auto events = internal::ReadSocketEvents(watch->fd, watch->event);
  if (!events.ok()) {
    socket_ready_streak_ = 0;
    // Enumeration failure leaves the event signaled. Exclude this watch from
    // future waits until explicit unregister, rather than spinning on it.
    watch->failed = true;
    handles_dirty_ = true;
    NotifySocketEvent(watch->fd, watch->id, kSocketEventError);
    return events.status();
  }
  if (*events) {
    if (socket_ready_streak_ < 2) {
      ++socket_ready_streak_;
    }
  } else {
    socket_ready_streak_ = 0;
  }
  NotifySocketEvent(watch->fd, watch->id, *events);
  std::rotate(handles_.begin(), handles_.begin() + index + 1,
              handles_.begin() + socket_count);
  std::rotate(watches_.begin(), watches_.begin() + index + 1,
              watches_.begin() + socket_count);
  return base::OkStatus();
}

WfmoEventLoop::SocketWatch::~SocketWatch() {
  if (event != WSA_INVALID_EVENT && !WSACloseEvent(event)) {
    (void)WindowsError("WSACloseEvent", WSAGetLastError());
  }
}
}  // namespace base
