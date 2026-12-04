#include "base/event_loop.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "absl/log/absl_check.h"
#include "absl/log/absl_log.h"
#if defined(_WIN32)
#include "base/iocp_event_loop.h"
#include "base/wfmo_event_loop.h"
#elif defined(__APPLE__)
#include "base/kqueue_event_loop.h"
#else
#include "base/epoll_event_loop.h"
#endif
#include "base/task_scheduler.h"

namespace base {
namespace {
bool ValidSocket(SocketFd fd) {
#if defined(_WIN32)
  return fd != kInvalidSocketFd;
#else
  return fd >= 0;
#endif
}

bool ValidSocketEvents(SocketEventMask events) {
  return events != 0 &&
         (events & ~(kSocketEventReadable | kSocketEventWritable |
                     kSocketEventError)) == 0;
}
}  // namespace

EventLoop::EventLoop(const Clock& clock) : clock_(clock), scheduler_(clock) {}

EventLoop::~EventLoop() {
  scheduler_.CheckOwner();
  ABSL_CHECK(!running_);
  ABSL_CHECK(sockets_.empty());
  StopAcceptingTasks();
}

ScopedTask EventLoop::PostTask(Task callback) {
  return PostDelayedTask(std::move(callback), base::TimeDelta::Zero());
}

ScopedTask EventLoop::PostDelayedTask(Task callback, base::TimeDelta delay) {
  if (!callback) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::PostDelayedTask rejected an empty task";
    return {};
  }
  return FinishPost(scheduler_.Post(std::move(callback), delay));
}

absl::StatusOr<std::unique_ptr<Timer>> EventLoop::CreateTimer(
    TimerCallback callback) {
  scheduler_.CheckOwner();
  if (!callback) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::CreateTimer rejected an empty callback";
    return absl::InvalidArgumentError("empty timer callback");
  }
  if (!scheduler_.accepting()) {
    ABSL_VLOG(1) << "EventLoop::CreateTimer rejected: loop stopped";
    return absl::FailedPreconditionError("loop stopped");
  }
  return std::unique_ptr<Timer>(
      new Timer(scheduler_.MakeTimer(std::move(callback))));
}

absl::StatusOr<uint64_t> EventLoop::RegisterExecution(
    absl::AnyInvocable<base::TimeDelta()> callback) {
  scheduler_.CheckOwner();
  if (!callback) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RegisterExecution rejected an empty callback";
    return absl::InvalidArgumentError("empty execution callback");
  }
  if (!scheduler_.accepting()) {
    ABSL_VLOG(1) << "EventLoop::RegisterExecution rejected: loop stopped";
    return absl::FailedPreconditionError("loop stopped");
  }
  if (next_execution_id_ == 0) {
    ABSL_LOG_EVERY_N_SEC(ERROR, 5) << "EventLoop execution IDs exhausted";
    return absl::ResourceExhaustedError("execution IDs exhausted");
  }
  const auto id = next_execution_id_++;
  execution_registrations_.push_back(std::make_shared<ExecutionRegistration>(
      ExecutionRegistration{id, std::move(callback), true, Timestamp::Zero()}));
  return id;
}

bool EventLoop::UnregisterExecution(uint64_t id) {
  scheduler_.CheckOwner();
  auto it = std::find_if(execution_registrations_.begin(),
                         execution_registrations_.end(),
                         [id](const auto& entry) { return entry->id == id; });
  if (it == execution_registrations_.end()) {
    ABSL_VLOG(1) << "EventLoop::UnregisterExecution: unknown id=" << id;
    return false;
  }
  (*it)->active = false;
  execution_registrations_.erase(it);
  return true;
}

absl::Status EventLoop::RegisterSocket(SocketFd fd,
                                       SocketEventMask events,
                                       SocketEventListener* listener) {
  scheduler_.CheckOwner();
  if (!ValidSocket(fd) || !ValidSocketEvents(events) || !listener) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RegisterSocket invalid arguments: fd=" << fd
        << " events=" << static_cast<unsigned>(events)
        << " has_listener=" << (listener != nullptr);
    return absl::InvalidArgumentError("invalid socket registration");
  }
  if (!scheduler_.accepting()) {
    ABSL_VLOG(1) << "EventLoop::RegisterSocket rejected: loop stopped, fd="
                 << fd;
    return absl::FailedPreconditionError("loop stopped");
  }
  if (sockets_.contains(fd)) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RegisterSocket already registered: fd=" << fd;
    return absl::AlreadyExistsError("socket already registered");
  }
  if (next_socket_id_ == 0) {
    ABSL_LOG_EVERY_N_SEC(ERROR, 5) << "EventLoop socket IDs exhausted";
    return absl::ResourceExhaustedError("socket IDs exhausted");
  }
  const uint64_t id = next_socket_id_++;
  auto registration = std::make_shared<SocketRegistration>(
      SocketRegistration{fd, id, listener, events});
  sockets_.emplace(fd, registration);
  const auto status = AddSocketWatch(fd, id, events);
  if (!status.ok()) {
    ABSL_VLOG(1) << "EventLoop::RegisterSocket rolling back fd=" << fd
                 << " id=" << id << ": " << status;
    registration->active = false;
    sockets_.erase(fd);
  }
  return status;
}

absl::Status EventLoop::UnregisterSocket(SocketFd fd) {
  scheduler_.CheckOwner();
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    ABSL_VLOG(1) << "EventLoop::UnregisterSocket: unknown fd=" << fd;
    return absl::NotFoundError("socket not registered");
  }
  const auto registration = it->second;
  registration->active = false;
  registration->listener = nullptr;
  sockets_.erase(it);
  // Detach the listener even if removing the OS watch fails. The platform
  // retains any native context that could still receive a late event.
  return RemoveSocketWatch(fd, registration->id);
}

absl::Status EventLoop::RearmSocket(SocketFd fd, SocketEventMask events) {
  scheduler_.CheckOwner();
  if (!ValidSocketEvents(events)) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RearmSocket invalid events="
        << static_cast<unsigned>(events) << " fd=" << fd;
    return absl::InvalidArgumentError("invalid socket events");
  }
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    ABSL_VLOG(1) << "EventLoop::RearmSocket: unknown fd=" << fd;
    return absl::NotFoundError("socket not registered");
  }
  if (SupportsEdgeTriggered()) {
    ABSL_VLOG(1) << "EventLoop::RearmSocket rejected for ET backend: fd=" << fd;
    return absl::FailedPreconditionError(
        "edge-triggered sockets do not require rearming");
  }
  auto& registration = *it->second;
  const SocketEventMask armed = registration.armed | events;
  if (armed == registration.armed) {
    return absl::OkStatus();
  }
  const auto status = UpdateSocketWatch(fd, registration.id, armed);
  if (status.ok()) {
    registration.armed = armed;
  }
  return status;
}

absl::Status EventLoop::ArtificiallyNotifyEvent(SocketFd fd,
                                                SocketEventMask events) {
  scheduler_.CheckOwner();
  if (!ValidSocketEvents(events)) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::ArtificiallyNotifyEvent invalid events="
        << static_cast<unsigned>(events) << " fd=" << fd;
    return absl::InvalidArgumentError("invalid socket events");
  }
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    ABSL_VLOG(1) << "EventLoop::ArtificiallyNotifyEvent: unknown fd=" << fd;
    return absl::NotFoundError("socket not registered");
  }
  auto& registration = it->second;
  registration->artificial |= events;
  if (!registration->artificial_queued) {
    registration->artificial_queued = true;
    artificial_sockets_.push_back(registration);
  }
  return absl::OkStatus();
}

absl::Status EventLoop::RunOnce(base::TimeDelta max_wait) {
  scheduler_.CheckOwner();
  if (running_) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RunOnce rejected nested call";
    return absl::FailedPreconditionError("nested RunOnce");
  }
  if (max_wait < base::TimeDelta::Zero()) {
    ABSL_LOG_EVERY_N_SEC(WARNING, 5)
        << "EventLoop::RunOnce rejected negative max_wait=" << max_wait;
    return absl::InvalidArgumentError("negative max_wait");
  }
  running_ = true;
  struct Reset {
    bool& value;
    ~Reset() { value = false; }
  } reset{running_};
  auto& scheduler = scheduler_;
  const Timestamp limit = max_wait == base::TimeDelta::Zero()
                              ? Timestamp::Zero()
                          : max_wait == base::TimeDelta::Infinite()
                              ? Timestamp::Infinite()
                              : clock().Now().SaturatingAdd(max_wait);
  // Freeze eligibility before invoking user code, but sample timer readiness
  // after the ordinary batch: older timers can expire while that batch runs.
  // Cancellation removes their heap entries; a rearm gets a sequence beyond
  // cutoff and cannot reintroduce the old generation into this turn.
  PrepareArtificialEvents();
  const uint64_t cutoff = scheduler.BeginTurn();
  const bool ran_tasks = scheduler.RunTasks();
  if (scheduler.HasTimers()) {
    scheduler.TakeReady(clock().Now(), cutoff, ready_);
  }
  const bool had_tasks = ran_tasks || !ready_.empty();
  scheduler.RunReady(ready_);
  const Timestamp execution_deadline = RunExecutions();
  // After doing work, poll I/O instead of sleeping before returning control to
  // the caller. Only query the submission queue when a blocking wait is
  // possible.
  Timestamp deadline = Timestamp::Zero();
  if (!had_tasks && pending_sockets_.empty() && artificial_sockets_.empty()) {
    deadline = std::min({limit, execution_deadline, scheduler.NextDeadline()});
  }
  absl::Status status = Wait(deadline);
  if (status.ok() && !had_tasks && deadline != Timestamp::Zero() &&
      execution_registrations_.empty()) {
    // An idle producer wake need not spend another turn executing its first
    // ordinary snapshot and then polling I/O again. Keep execution-hook order
    // unchanged, and keep the original timer cutoff below. Native callbacks
    // that queued owner work prevent this handoff from overtaking that work.
    scheduler.RunTasksAfterWait();
  }
  status.Update(DispatchSocketEvents());
  if (!status.ok()) {
    return status;
  }
  // Waiting/I/O can make an older timer due. Reuse the original cutoff so a
  // callback cannot repeatedly rearm itself and monopolize this RunOnce.
  if (scheduler.HasTimers()) {
    scheduler.TakeReady(clock().Now(), cutoff, ready_);
  }
  scheduler.RunReady(ready_);
  RunExecutions();
  return absl::OkStatus();
}

bool EventLoop::IsOnLoopThread() const {
  return scheduler_.IsOwner();
}

const Clock& EventLoop::clock() const {
  return clock_;
}

void EventLoop::StopAcceptingTasks() {
  scheduler_.Stop();
  // A callback may stop the loop after the current batch left the scheduler.
  for (auto& entry : ready_) {
    if (!entry.task->reusable) {
      scheduler_.Cancel(*entry.task);
    }
  }
}

absl::Status EventLoop::UpdateSocketWatch(SocketFd, uint64_t, SocketEventMask) {
  return absl::FailedPreconditionError(
      "backend uses permanent socket interests");
}

void EventLoop::NotifySocketEvent(SocketFd fd,
                                  uint64_t id,
                                  SocketEventMask events) {
  scheduler_.CheckOwner();
  auto it = sockets_.find(fd);
  if (it != sockets_.end() && it->second->id == id) {
    QueueSocketEvent(it->second, events & it->second->armed);
  } else {
    ABSL_VLOG(2) << "EventLoop ignored stale socket notification: fd=" << fd
                 << " id=" << id;
  }
}

void EventLoop::CloseSockets() {
  scheduler_.CheckOwner();
  while (!sockets_.empty()) {
    (void)UnregisterSocket(sockets_.begin()->first);
  }
}

Timestamp EventLoop::RunExecutions() {
  // Strong references protect self-unregistered callbacks; active also lets an
  // earlier callback suppress a later entry in this same snapshot.
  execution_snapshot_.assign(execution_registrations_.begin(),
                             execution_registrations_.end());
  for (auto& entry : execution_snapshot_) {
    if (!entry->active) {
      continue;
    }
    const Timestamp started = clock_.Now();
    const base::TimeDelta delay = entry->callback();
    if (entry->active) {
      if (delay < base::TimeDelta::Zero()) {
        ABSL_LOG_EVERY_N_SEC(WARNING, 5)
            << "EventLoop execution id=" << entry->id
            << " returned negative delay=" << delay << "; clamping to zero";
      }
      // Charge callback runtime against its wait hint rather than adding that
      // runtime to the protocol's requested deadline.
      entry->deadline =
          started.SaturatingAdd(std::max(delay, base::TimeDelta::Zero()));
    }
  }
  execution_snapshot_.clear();
  Timestamp deadline = Timestamp::Infinite();
  for (const auto& entry : execution_registrations_) {
    deadline = std::min(deadline, entry->deadline);
  }
  return deadline;
}

void EventLoop::QueueSocketEvent(
    const std::shared_ptr<SocketRegistration>& registration,
    SocketEventMask events) {
  if (!events || !registration->active) {
    return;
  }
  registration->pending |= events;
  if (!registration->queued) {
    registration->queued = true;
    pending_sockets_.push_back(registration);
  }
}

void EventLoop::PrepareArtificialEvents() {
  // Snapshot only a bounded set of synthetic notifications. This socket batch
  // budget is independent of the unbounded ordinary-task snapshot.
  const size_t count = std::min<size_t>(128, artificial_sockets_.size());
  for (size_t i = 0; i < count; ++i) {
    auto registration = std::move(artificial_sockets_.front());
    artificial_sockets_.pop_front();
    const auto events = registration->artificial;
    registration->artificial = 0;
    registration->artificial_queued = false;
    QueueSocketEvent(registration, events);
  }
}

absl::Status EventLoop::DispatchSocketEvents() {
  // Clear queue flags while building the batch, before calling listeners.
  // Reentrant notifications then create future work instead of modifying the
  // event mask currently being delivered to a listener.
  socket_batch_.clear();
  const size_t count = std::min<size_t>(128, pending_sockets_.size());
  for (size_t i = 0; i < count; ++i) {
    auto registration = std::move(pending_sockets_.front());
    pending_sockets_.pop_front();
    const auto events = registration->pending;
    registration->pending = 0;
    registration->queued = false;
    socket_batch_.push_back({std::move(registration), events});
  }
  absl::Status result;
  for (const auto& notification : socket_batch_) {
    const auto& registration = notification.registration;
    if (!registration->active) {
      continue;
    }
    if (!SupportsEdgeTriggered()) {
      // Consume only the delivered bits before the callback, so it can rearm
      // them without accidentally removing the other direction's interest.
      const SocketEventMask armed = registration->armed & ~notification.events;
      if (armed != registration->armed) {
        const auto status =
            UpdateSocketWatch(registration->fd, registration->id, armed);
        result.Update(status);
        if (status.ok()) {
          registration->armed = armed;
        }
      }
    }
    // The callback may unregister and destroy its listener. Do not dereference
    // the listener again after this call; only registration metadata is owned.
    registration->listener->OnSocketEvent(this, registration->fd,
                                          notification.events);
  }
  socket_batch_.clear();
  return result;
}

ScopedTask EventLoop::FinishPost(
    std::shared_ptr<internal::ScheduledTask> task) {
  if (!task) {
    ABSL_VLOG(1) << "EventLoop::PostDelayedTask rejected: loop stopped";
  }
  // The owner observes its submissions before its next blocking wait.
  if (task && !IsOnLoopThread()) {
    WakeUp();
  }
  return ScopedTask(std::move(task));
}

absl::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(const Clock& clock) {
#if defined(_WIN32)
  return CreateEventLoop(EventLoopType::kIocp, clock);
#elif defined(__APPLE__)
  auto loop = std::unique_ptr<KqueueEventLoop>(new KqueueEventLoop(clock));
#else
  auto loop = std::unique_ptr<EpollEventLoop>(new EpollEventLoop(clock));
#endif
#if !defined(_WIN32)
  const absl::Status status = loop->Initialize();
  if (!status.ok()) {
    return status;
  }
  return std::unique_ptr<EventLoop>(std::move(loop));
#endif
}

#if defined(_WIN32)
absl::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(EventLoopType type,
                                                           const Clock& clock) {
  if (type == EventLoopType::kIocp) {
    auto loop = std::unique_ptr<IocpEventLoop>(new IocpEventLoop(clock));
    const auto status = loop->Initialize();
    if (!status.ok()) {
      return status;
    }
    return std::unique_ptr<EventLoop>(std::move(loop));
  }
  if (type == EventLoopType::kWfmo) {
    auto loop = std::unique_ptr<WfmoEventLoop>(new WfmoEventLoop(clock));
    const auto status = loop->Initialize();
    if (!status.ok()) {
      return status;
    }
    return std::unique_ptr<EventLoop>(std::move(loop));
  }
  ABSL_LOG(WARNING) << "Invalid EventLoop type";
  return absl::InvalidArgumentError("invalid EventLoop type");
}
#endif

}  // namespace base
