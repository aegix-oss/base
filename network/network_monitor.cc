#include "base/network/network_monitor.h"

#include <limits>
#include <stdexcept>
#include <utility>

#include "base/check.h"
#include "base/clock.h"
#include "base/executor.h"
#include "base/timer.h"

namespace base {

NetworkMonitor::NetworkMonitor(std::shared_ptr<Core> core)
    : core_(std::move(core)) {}

NetworkMonitor::~NetworkMonitor() {
  Close();
}

StatusOr<std::unique_ptr<NetworkMonitor>> NetworkMonitor::Open(
    Executor& executor,
    NetworkMonitorOptions options) {
  return Create(executor, options, GetNetworkSnapshot);
}

StatusOr<std::unique_ptr<NetworkMonitor>> NetworkMonitor::Create(
    Executor& executor,
    NetworkMonitorOptions options,
    Reader reader) {
  if (!executor.IsCurrent()) {
    return FailedPreconditionError("Open NetworkMonitor on its Executor");
  }
  if (!reader || options.poll_interval < TimeDelta::FromMilliseconds(10) ||
      options.poll_interval > TimeDelta::FromSeconds(3600)) {
    return InvalidArgumentError("Network poll interval must be 10ms..1h");
  }
  auto core = std::make_shared<Core>(executor, options, std::move(reader));
  return std::unique_ptr<NetworkMonitor>(new NetworkMonitor(std::move(core)));
}

std::shared_ptr<NetworkMonitor::Core> NetworkMonitor::GetCore() const {
  if (!core_->executor.IsCurrent()) {
    throw std::logic_error("NetworkMonitor requires its Executor thread");
  }
  return core_;
}

Status NetworkMonitor::Start(Callback callback) {
  auto core = GetCore();
  if (!callback) {
    return InvalidArgumentError("Missing network callback");
  }
  if (core->mode != Mode::kIdle) {
    return FailedPreconditionError("NetworkMonitor already started/closed");
  }
  auto status = core->StartSampling(Mode::kCallback);
  if (!status.ok()) {
    return status;
  }
  core->callback = std::move(callback);
  core->Deliver(core->current);
  return OkStatus();
}

StatusOr<NetworkSnapshot> NetworkMonitor::snapshot() const {
  auto core = GetCore();
  if (core->mode == Mode::kIdle || core->mode == Mode::kClosed) {
    return FailedPreconditionError("No active network snapshot");
  }
  if (core->had_read_error) {
    return UnavailableError("Last network sample failed");
  }
  return core->current;
}

void NetworkMonitor::Close() {
  GetCore()->Close();
}

Status NetworkMonitor::WaitClosed(CloseCallback completion) {
  auto core = GetCore();
  if (!completion) {
    return InvalidArgumentError("Missing close callback");
  }
  core->close_waiters.push_back(std::move(completion));
  core->FinishClose();
  return OkStatus();
}

NetworkMonitor::Core::Core(Executor& executor,
                           NetworkMonitorOptions options,
                           Reader reader)
    : executor(executor),
      poll_interval(options.poll_interval),
      reader(std::move(reader)) {}

NetworkMonitor::Core::~Core() = default;

Status NetworkMonitor::Core::StartSampling(Mode requested_mode) {
  auto initial = reader();
  if (!initial.ok()) {
    return initial.status();
  }
  auto timer = executor.event_loop().CreateTimer([weak = weak_from_this()] {
    if (auto core = weak.lock()) {
      core->Poll();
    }
  });
  if (!timer.ok()) {
    return timer.status();
  }
  poll_timer = std::move(*timer);
  auto status = SchedulePoll();
  if (!status.ok()) {
    poll_timer.reset();
    return status;
  }

  // Commit the mode only after setup succeeds so a failed start can be retried.
  mode = requested_mode;
  initial->generation = 1;
  current = std::move(*initial);
  return OkStatus();
}

Status NetworkMonitor::Core::SchedulePoll() {
  const auto now = executor.event_loop().clock().Now();
  return poll_timer->SetDeadline(now + poll_interval);
}

void NetworkMonitor::Core::Poll() {
  if (mode == Mode::kClosed) {
    return;
  }
  auto next = reader();
  // Rearm before delivery because the callback may close the monitor.
  auto status = SchedulePoll();
  if (!status.ok()) {
    Fail(status);
    return;
  }
  if (!next.ok()) {
    had_read_error = true;
    Deliver(next.status());
    return;
  }

  // Recovery publishes a fresh generation even if the network is unchanged.
  if (!had_read_error && current.SameNetwork(*next)) {
    return;
  }
  if (current.generation == std::numeric_limits<uint64_t>::max()) {
    Fail(ResourceExhaustedError("Network generation exhausted"));
    return;
  }
  next->generation = current.generation + 1;
  current = std::move(*next);
  had_read_error = false;
  Deliver(current);
}

void NetworkMonitor::Core::Deliver(StatusOr<NetworkSnapshot> result) {
#if BASE_ENABLE_COROUTINES
  if (mode == Mode::kCoroutine) {
    pending_change = std::move(result);
    ScheduleChange();
    return;
  }
#endif
  // The callback may release the monitor and still use its captures.
  auto active = std::move(callback);
  dispatching = true;
  try {
    active(std::move(result));
  } catch (...) {
    final_status = InternalError("NetworkMonitor callback threw");
    Close();
  }
  dispatching = false;
  if (mode == Mode::kCallback) {
    callback = std::move(active);
  }
  FinishClose();
}

void NetworkMonitor::Core::Fail(Status error) {
  final_status = std::move(error);
  Deliver(final_status);
  Close();
}

void NetworkMonitor::Core::Close() {
  if (mode == Mode::kClosed) {
    return;
  }
  mode = Mode::kClosed;
  if (poll_timer) {
    poll_timer->Cancel();
  }
#if BASE_ENABLE_COROUTINES
  pending_change.reset();
  if (change_waiter) {
    pending_change = final_status.ok() ? CancelledError("NetworkMonitor closed")
                                       : final_status;
    ScheduleChange();
  }
#endif
  FinishClose();
}

void NetworkMonitor::Core::FinishClose() {
  // Close completions must run after the last delivery has returned.
  if (mode != Mode::kClosed || dispatching) {
    return;
  }
#if BASE_ENABLE_COROUTINES
  if (change_waiter) {
    return;
  }
#endif
  callback.Reset();
  auto pending = std::move(close_waiters);
  for (auto& completion : pending) {
    try {
      completion(final_status);
    } catch (...) {
      final_status.Update(InternalError("NetworkMonitor close callback threw"));
    }
  }
}

#if BASE_ENABLE_COROUTINES
coro::NetworkChangeAwaiter NetworkMonitor::async_wait_change() {
  return coro::NetworkChangeAwaiter(*this);
}

coro::NetworkMonitorCloseAwaiter NetworkMonitor::async_close() {
  return coro::NetworkMonitorCloseAwaiter(*this);
}

Status NetworkMonitor::BeginWait(Callback completion) {
  auto core = GetCore();
  if (core->mode == Mode::kClosed) {
    return CancelledError("NetworkMonitor closed");
  }
  if (core->mode == Mode::kCallback || core->change_waiter) {
    return FailedPreconditionError("NetworkMonitor has a callback or waiter");
  }
  if (core->mode == Mode::kIdle) {
    auto status = core->StartCoroutineSampling();
    if (!status.ok()) {
      return status;
    }
  }
  core->change_waiter = std::move(completion);
  core->ScheduleChange();
  return OkStatus();
}

void NetworkMonitor::CancelWait() {
  auto core = GetCore();
  core->notification_timer->Cancel();
  core->change_waiter.Reset();
  core->FinishClose();
}

Status NetworkMonitor::Core::StartCoroutineSampling() {
  auto timer = executor.event_loop().CreateTimer([weak = weak_from_this()] {
    if (auto core = weak.lock()) {
      core->ResumeChange();
    }
  });
  if (!timer.ok()) {
    return timer.status();
  }
  auto status = StartSampling(Mode::kCoroutine);
  if (!status.ok()) {
    return status;
  }
  notification_timer = std::move(*timer);
  pending_change = current;
  return OkStatus();
}

void NetworkMonitor::Core::ScheduleChange() {
  if (!change_waiter || !pending_change || notification_timer->IsSet()) {
    return;
  }
  // Reuse a timer so close can drain even after task admission stops.
  const auto now = executor.event_loop().clock().Now();
  BASE_CHECK(notification_timer->SetDeadline(now).ok());
}

void NetworkMonitor::Core::ResumeChange() {
  if (!change_waiter || !pending_change) {
    return;
  }
  // Release the slot before resuming so the coroutine can wait again.
  auto active = std::move(change_waiter);
  auto result = std::move(*pending_change);
  pending_change.reset();
  dispatching = true;
  active(std::move(result));
  dispatching = false;
  FinishClose();
}
#endif

}  // namespace base
