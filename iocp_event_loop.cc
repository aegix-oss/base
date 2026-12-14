#include "base/iocp_event_loop.h"

#include <winternl.h>

#include <algorithm>
#include <string>

#include "base/check.h"
#include "base/dispatch_completions.h"
#include "base/logging.h"
#include "base/win32_socket_events.h"

namespace base {
namespace {
// These documented ntdll exports have no SDK import library. Resolve them once
// from the process's ntdll; never unload that borrowed module handle.
struct WaitCompletionApi {
  using Create = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
  using Associate = NTSTATUS(NTAPI*)(HANDLE,
                                     HANDLE,
                                     HANDLE,
                                     PVOID,
                                     PVOID,
                                     NTSTATUS,
                                     ULONG_PTR,
                                     PBOOLEAN);
  using Cancel = NTSTATUS(NTAPI*)(HANDLE, BOOLEAN);
  using Remove = NTSTATUS(
      NTAPI*)(HANDLE, PVOID*, PVOID*, PIO_STATUS_BLOCK, PLARGE_INTEGER);
  WaitCompletionApi() {
    const auto module = GetModuleHandleW(L"ntdll.dll");
    if (module) {
      create = reinterpret_cast<Create>(
          GetProcAddress(module, "NtCreateWaitCompletionPacket"));
      associate = reinterpret_cast<Associate>(
          GetProcAddress(module, "NtAssociateWaitCompletionPacket"));
      cancel = reinterpret_cast<Cancel>(
          GetProcAddress(module, "NtCancelWaitCompletionPacket"));
      remove = reinterpret_cast<Remove>(
          GetProcAddress(module, "NtRemoveIoCompletion"));
    }
  }
  Create create = nullptr;
  Associate associate = nullptr;
  Cancel cancel = nullptr;
  Remove remove = nullptr;
};

const WaitCompletionApi& WaitApi() {
  static const WaitCompletionApi api;
  return api;
}

base::Status NativeError(const char* operation, NTSTATUS error) {
  const auto status =
      base::InternalError(std::string(operation) + " NTSTATUS=" +
                          std::to_string(static_cast<uint32_t>(error)));
  BASE_LOG_EVERY_N_SEC(Error, 5, "IocpEventLoop {}", status.ToString());
  return status;
}

base::Status WindowsError(const char* operation) {
  const DWORD error = GetLastError();
  const auto status = base::InternalError(std::string(operation) + ": " +
                                          std::to_string(error));
  BASE_LOG_EVERY_N_SEC(Error, 5, "IocpEventLoop {}", status.ToString());
  return status;
}

base::Status WinsockError(const char* operation, SocketFd fd) {
  const int error = WSAGetLastError();
  const auto status = base::InternalError(std::string(operation) + ": " +
                                          std::to_string(error));
  BASE_LOG_EVERY_N_SEC(Error, 5, "IocpEventLoop fd={} {}", fd,
                       status.ToString());
  return status;
}

}  // namespace

IocpEventLoop::IocpEventLoop(const Clock& clock) : EventLoop(clock) {
  // Bind acquires OS resources on the owner; Close releases partial or complete
  // initialization there before this object may be destroyed elsewhere.
}

IocpEventLoop::~IocpEventLoop() {
  CheckClosed();
}

void IocpEventLoop::Uninitialize() noexcept {
  // Stop sources before closing their sole IOCP consumer. Retired watch nodes
  // remain member-owned through port close; cancellation alone does not make a
  // completion pointer already dequeued into a native batch safe to reclaim.
  if (timer_packet_) {
    const auto status = WaitApi().cancel(timer_packet_, TRUE);
    // PENDING is not permission to reuse the packet. During destruction no
    // consumer remains after port close, and the context stays alive until
    // then.
    constexpr NTSTATUS cancelled = static_cast<NTSTATUS>(0xC0000120L);
    if (status < 0 && status != cancelled) {
      (void)NativeError("NtCancelWaitCompletionPacket(timer)", status);
    }
  }
  if (timer_) {
    if (!CancelWaitableTimer(timer_)) {
      (void)WindowsError("CancelWaitableTimer(destructor)");
    }
    if (!CloseHandle(timer_)) {
      (void)WindowsError("CloseHandle(timer)");
    }
  }
  if (port_) {
    if (!CloseHandle(port_)) {
      (void)WindowsError("CloseHandle(IOCP)");
    }
  }
  if (timer_packet_) {
    if (!CloseHandle(timer_packet_)) {
      (void)WindowsError("CloseHandle(timer wait packet)");
    }
  }
  timer_ = nullptr;
  timer_packet_ = nullptr;
  port_ = nullptr;
  external_port_ = nullptr;
  socket_watches_.clear();
  retired_socket_watches_.clear();
}

NativeHandle IocpEventLoop::native_handle() const {
  if (!IsBound()) {
    return nullptr;
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  return port_;
}

const char* IocpEventLoop::wait_mechanism() const {
  return "IOCP + high-resolution waitable timer";
}

base::Status IocpEventLoop::AssociateHandle(HANDLE handle) {
  if (!IsBound()) {
    return FailedPreconditionError("EventLoop is not bound");
  }
  BASE_CHECK(IsOnLoopThread());
  if (socket_watches_.contains(reinterpret_cast<SocketFd>(handle))) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5,
        "IocpEventLoop::AssociateHandle rejected readiness socket handle={}",
        handle);
    return base::FailedPreconditionError(
        "socket already has a readiness watch");
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  if (CreateIoCompletionPort(handle, port_, 0, 1) != port_) {
    return WindowsError("CreateIoCompletionPort(associate)");
  }
  return base::OkStatus();
}

base::Status IocpEventLoop::AttachCompletionPort(HANDLE port) {
  if (!IsOnLoopThread() || external_port_ || !port || port == port_) {
    return base::FailedPreconditionError("Invalid external completion port");
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  external_port_ = port;
  return base::OkStatus();
}

void IocpEventLoop::DetachCompletionPort(HANDLE port) {
  BASE_CHECK(IsOnLoopThread() && external_port_ == port);
  external_port_ = nullptr;
}

base::Status IocpEventLoop::DispatchCompletionsForShutdown(
    uint32_t timeout_ms) {
  if (!IsOnLoopThread()) {
    return base::FailedPreconditionError(
        "Completion dispatch requires owner thread");
  }
  NativeCompletionEvent events[16];
  ULONG count = 0;
  if (!GetQueuedCompletionStatusEx(port_, events, 16, &count, timeout_ms,
                                   FALSE)) {
    return GetLastError() == WAIT_TIMEOUT
               ? base::OkStatus()
               : WindowsError("GetQueuedCompletionStatusEx(rollback)");
  }
  auto status = internal::DispatchCompletions<NativeCompletion>(
      events, count,
      [](const NativeCompletionEvent& event) { return event.lpOverlapped; });
  status.Update(socket_status_);
  ReclaimSocketWatches();
  return status;
}

base::Status IocpEventLoop::Submit(NativeCompletion& completion,
                                   uint32_t bytes) {
  if (!IsBound()) {
    return FailedPreconditionError("EventLoop is not bound");
  }
  if (!completion.callback) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "IocpEventLoop::Submit rejected empty completion callback");
    return base::InvalidArgumentError("empty completion");
  }
  native_io_used_.store(true, std::memory_order_relaxed);
  if (!PostQueuedCompletionStatus(port_, bytes, 0, &completion.overlapped)) {
    return WindowsError("PostQueuedCompletionStatus");
  }
  return base::OkStatus();
}

void IocpEventLoop::WakeUp() {
  if (!IsBound()) {
    return;
  }
  // Every coalesced wake publishes preceding task/lifecycle changes. OnWake's
  // acquire exchange observes the last producer in this release sequence.
  // A read-only true shortcut cannot publish changes made by that producer.
  if (wake_pending_.exchange(true, std::memory_order_release)) {
    return;
  }
  if (!PostQueuedCompletionStatus(port_, 0, 0, &wake_.completion.overlapped)) {
    const DWORD error = GetLastError();
    BASE_FATAL("IocpEventLoop::WakeUp PostQueuedCompletionStatus failed: {}",
               error);
  }
}

base::Status IocpEventLoop::Initialize() {
  // Concurrency one matches the single owner consumer. It does not make it
  // safe for an adapter to add a second thread draining this same queue.
  port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
  if (!port_) {
    return WindowsError("CreateIoCompletionPort");
  }
  wake_.loop = this;
  wake_.completion.callback = OnWake;
  // Older SDKs do not declare CREATE_WAITABLE_TIMER_HIGH_RESOLUTION.
  timer_ =
      CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
  if (!timer_) {
    return WindowsError("CreateWaitableTimerExW(high resolution)");
  }
  const auto& api = WaitApi();
  if (!api.create || !api.associate || !api.cancel || !api.remove) {
    LOGE("IocpEventLoop requires native IOCP completion APIs");
    return base::UnimplementedError("native IOCP completion APIs unavailable");
  }
  const auto status = api.create(&timer_packet_, MAXIMUM_ALLOWED, nullptr);
  if (status < 0) {
    return NativeError("NtCreateWaitCompletionPacket(timer)", status);
  }
  timer_notification_.loop = this;
  timer_notification_.completion.callback = OnTimer;
  native_io_used_.store(false, std::memory_order_relaxed);
  return base::OkStatus();
}

base::Status IocpEventLoop::Wait(Timestamp deadline) {
  BASE_DCHECK(IsOnLoopThread());
  socket_status_ = base::OkStatus();
  const bool finite = deadline != Timestamp::Zero() && !deadline.IsInfinite();
  int64_t remaining_us =
      finite ? deadline.ToMicroseconds() - clock().Now().ToMicroseconds() : 0;
  const bool poll_socket = poll_after_socket_event_;
  poll_after_socket_event_ = false;
  // Keep the regular native batch size aligned with the vendored MsQuic worker.
  // The speculative path requests only one entry: it avoids timer preparation
  // for continuous readiness traffic without enlarging an empty queue query.
  constexpr ULONG capacity = 16;
  OVERLAPPED_ENTRY events[capacity];
  ULONG count = 0;
  if (poll_socket && finite && remaining_us > 0 &&
      deadline != armed_deadline_) {
    PVOID key = nullptr;
    PVOID context = nullptr;
    IO_STATUS_BLOCK io_status{};
    LARGE_INTEGER timeout{};
    const auto status =
        WaitApi().remove(port_, &key, &context, &io_status, &timeout);
    if (status == 0) {
      // The dequeue status and the operation's status are independent. Keep
      // failed I/O, synthetic keys and byte counts just as in a bulk CQE; a
      // foreign node's OVERLAPPED.Internal is not a substitute for this status.
      count = 1;
      events[0].lpCompletionKey = reinterpret_cast<ULONG_PTR>(key);
      events[0].lpOverlapped = static_cast<OVERLAPPED*>(context);
      events[0].Internal = static_cast<ULONG_PTR>(io_status.Status);
      events[0].dwNumberOfBytesTransferred =
          static_cast<DWORD>(io_status.Information);
    } else if (status == 0x00000102L) {  // STATUS_TIMEOUT
      // A query (or a preemption during it) consumes the original wait budget.
      remaining_us = deadline.ToMicroseconds() - clock().Now().ToMicroseconds();
    } else {
      return NativeError("NtRemoveIoCompletion", status);
    }
  }
  // A ready completion needs no new timer. An older arm/packet may still be
  // outstanding; retain its context and let OnTimer consume it normally.
  if (count == 0) {
    if (deadline.IsInfinite() || (finite && remaining_us <= 0)) {
      // No finite wait remains. A nonblocking poll, however, must preserve an
      // existing arm: ready ordinary tasks do not cancel the next timer
      // deadline. The next blocking wait reconciles a cancelled or rescheduled
      // deadline.
      if (!armed_deadline_.IsInfinite()) {
        if (!CancelWaitableTimer(timer_)) {
          return WindowsError("CancelWaitableTimer(disarm)");
        }
        armed_deadline_ = Timestamp::Infinite();
      }
    } else if (finite && deadline != armed_deadline_) {
      // Resetting the target timer preserves an outstanding wait association.
      // If its old packet is already queued, OnTimer consumes it before reuse.
      LARGE_INTEGER due;
      // Negative due times are relative 100ns units. Bound the conversion
      // before integral ticks; a far-future deadline is revisited after this
      // wake.
      // Timestamp already stores integral microseconds. Convert directly to
      // 100ns ticks instead of constructing and dividing an base::TimeDelta.
      constexpr int64_t max_wait_us = 24LL * 60 * 60 * 1000000;
      due.QuadPart = -std::min(remaining_us, max_wait_us) * 10;
      if (!SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0)) {
        return WindowsError("SetWaitableTimerEx");
      }
      armed_deadline_ = deadline;
    }
    if (finite && remaining_us > 0 && !timer_packet_pending_) {
      const auto status = WaitApi().associate(
          timer_packet_, port_, timer_, nullptr,
          &timer_notification_.completion.overlapped, 0, 0, nullptr);
      if (status < 0) {
        return NativeError("NtAssociateWaitCompletionPacket(timer)", status);
      }
      timer_packet_pending_ = true;
    }
    // The high-resolution timer is the only finite-deadline wake source. A
    // second millisecond IOCP timeout would race its packet and leave an extra
    // wake for the next turn. Producer/I/O completions can still interrupt this
    // wait.
    DWORD timeout = deadline.IsInfinite() || remaining_us > 0 ? INFINITE : 0;
    if (external_port_ && timeout) {
      HANDLE ports[] = {port_, external_port_};
      auto result = WaitForMultipleObjects(2, ports, FALSE, timeout);
      if (result == WAIT_OBJECT_0 + 1) {
        return base::OkStatus();
      }
      if (result != WAIT_OBJECT_0) {
        return WindowsError("wait for completion ports");
      }
      timeout = 0;
    }
    if (!GetQueuedCompletionStatusEx(port_, events, capacity, &count, timeout,
                                     FALSE)) {
      if (GetLastError() == WAIT_TIMEOUT) {
        return base::OkStatus();
      }
      return WindowsError("GetQueuedCompletionStatusEx");
    }
  }
  auto status = internal::DispatchCompletions<NativeCompletion>(
      events, count,
      [](const NativeCompletionEvent& event) { return event.lpOverlapped; });
  status.Update(socket_status_);
  ReclaimSocketWatches();
  return status;
}

void IocpEventLoop::OnWake(NativeCompletionEvent* event) {
  auto* wake = reinterpret_cast<Notification*>(event->lpOverlapped);
  (void)wake->loop->wake_pending_.exchange(false, std::memory_order_acquire);
}

void IocpEventLoop::OnTimer(NativeCompletionEvent* event) {
  auto* timer = reinterpret_cast<Notification*>(event->lpOverlapped);
  timer->loop->timer_packet_pending_ = false;
  timer->loop->armed_deadline_ = Timestamp::Infinite();
}

base::Status IocpEventLoop::AddSocketWatch(SocketFd fd,
                                           uint64_t id,
                                           SocketEventMask events) {
  native_io_used_.store(true, std::memory_order_relaxed);
  auto watch = std::make_unique<SocketWatch>();
  watch->completion.callback = OnSocketReady;
  watch->loop = this;
  watch->fd = fd;
  watch->id = id;
  watch->event = WSACreateEvent();
  if (watch->event == WSA_INVALID_EVENT) {
    return WinsockError("WSACreateEvent", fd);
  }
  const auto created = WaitApi().create(&watch->wait, MAXIMUM_ALLOWED, nullptr);
  if (created < 0) {
    return NativeError("NtCreateWaitCompletionPacket(socket)", created);
  }
  if (WSAEventSelect(fd, watch->event, internal::SocketNetworkEvents(events)) ==
      SOCKET_ERROR) {
    return WinsockError("WSAEventSelect", fd);
  }
  const auto associated =
      WaitApi().associate(watch->wait, port_, watch->event, nullptr,
                          &watch->completion.overlapped, 0, 0, nullptr);
  if (associated < 0) {
    auto status =
        NativeError("NtAssociateWaitCompletionPacket(socket)", associated);
    if (WSAEventSelect(fd, nullptr, 0) == SOCKET_ERROR) {
      status.Update(WinsockError("WSAEventSelect(rollback)", fd));
    }
    return status;
  }
  watch->queued = true;
  watch->active = true;
  // Association can queue immediately; only this owner consumes the port, so
  // ownership is published before the next native dispatch.
  socket_watches_.emplace(fd, std::move(watch));
  return base::OkStatus();
}

base::Status IocpEventLoop::RemoveSocketWatch(SocketFd fd, uint64_t id) {
  auto it = socket_watches_.find(fd);
  if (it == socket_watches_.end() || it->second->id != id) {
    BASE_LOG_EVERY_N_SEC(Error, 5,
                         "IocpEventLoop::RemoveSocketWatch missing fd={} id={}",
                         fd, id);
    return base::NotFoundError("socket watch not found");
  }
  auto watch = std::move(it->second);
  socket_watches_.erase(it);
  watch->active = false;
  base::Status status;
  if (WSAEventSelect(fd, nullptr, 0) == SOCKET_ERROR) {
    status = WinsockError("WSAEventSelect(unregister)", fd);
  }
  status.Update(StopSocketWait(*watch));
  // A completion may already be in the current native batch. A failed cancel
  // also conservatively retains the context through consumption or port close.
  if (watch->queued) {
    retired_socket_watches_.push_back(std::move(watch));
  }
  return status;
}

void IocpEventLoop::OnSocketReady(NativeCompletionEvent* event) {
  auto* watch = reinterpret_cast<SocketWatch*>(event->lpOverlapped);
  watch->queued = false;
  // Unregistered watches can still have queued packets. Consume only the
  // lifetime handoff; never enumerate or notify their former socket listener.
  if (!watch->active) {
    return;
  }
  const auto result = internal::ReadSocketEvents(watch->fd, watch->event);
  if (!result.ok()) {
    watch->loop->socket_status_.Update(result.status());
    LOGD(
        "IocpEventLoop stopped readiness wait for fd={} after network-event "
        "enumeration failed",
        watch->fd);
    watch->loop->NotifySocketEvent(watch->fd, watch->id, kSocketEventError);
    return;
  }
  const auto events = *result;
  // Enumeration clears the WSA event atomically. Only socket recv/send calls
  // re-enable FD_READ/FD_WRITE; do not reset WSAEventSelect per callback.
  const auto status = WaitApi().associate(
      watch->wait, watch->loop->port_, watch->event, nullptr,
      &watch->completion.overlapped, 0, 0, nullptr);
  if (status < 0) {
    watch->loop->socket_status_.Update(
        NativeError("NtAssociateWaitCompletionPacket(rearm socket)", status));
  } else {
    watch->queued = true;
  }
  if (events) {
    watch->loop->poll_after_socket_event_ = true;
  }
  watch->loop->NotifySocketEvent(watch->fd, watch->id, events);
}

base::Status IocpEventLoop::StopSocketWait(SocketWatch& watch) {
  if (watch.wait && watch.queued) {
    const auto status = WaitApi().cancel(watch.wait, TRUE);
    constexpr NTSTATUS pending = 0x00000103L;
    constexpr NTSTATUS cancelled = static_cast<NTSTATUS>(0xC0000120L);
    if (status == 0) {
      watch.queued = false;
    } else if (status != pending && status != cancelled) {
      return NativeError("NtCancelWaitCompletionPacket(socket)", status);
    }
  }
  return base::OkStatus();
}

void IocpEventLoop::ReclaimSocketWatches() {
  // Called after the entire dequeued batch, not from OnSocketReady: another
  // event in the batch may still hold a native pointer that must remain valid.
  retired_socket_watches_.erase(
      std::remove_if(retired_socket_watches_.begin(),
                     retired_socket_watches_.end(),
                     [](const auto& watch) { return !watch->queued; }),
      retired_socket_watches_.end());
}

IocpEventLoop::SocketWatch::~SocketWatch() {
  // Destruction follows successful cancellation, consumed notification, or
  // closure of the sole consumer port. No future dispatch can borrow this node.
  if (wait) {
    if (!CloseHandle(wait)) {
      (void)WindowsError("CloseHandle(socket wait packet)");
    }
  }
  if (event != WSA_INVALID_EVENT) {
    if (!WSACloseEvent(event)) {
      (void)WinsockError("WSACloseEvent", fd);
    }
  }
}

}  // namespace base
