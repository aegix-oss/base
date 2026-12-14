#include "base/event_loop.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/compiler.h"
#include "base/logging.h"
#if defined(_WIN32)
#include "base/iocp_event_loop.h"
#include "base/wfmo_event_loop.h"
#elif defined(__APPLE__)
#include "base/kqueue_event_loop.h"
#else
#include "base/epoll_event_loop.h"
#endif
#include "base/task_processor.h"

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

EventLoop::EventLoop(const Clock& clock) : clock_(clock), processor_(clock) {}

EventLoop::~EventLoop() {
  CheckClosed();
}

void EventLoop::CheckClosed() const {
  const auto state = state_.load(std::memory_order_acquire);
  BASE_CHECK(state == State::kUnbound || state == State::kClosed);
  BASE_CHECK(!running_);
  BASE_CHECK(sockets_.empty());
}

Status EventLoop::Bind() {
  auto expected = State::kUnbound;
  if (!state_.compare_exchange_strong(expected, State::kBinding,
                                      std::memory_order_acq_rel)) {
    return FailedPreconditionError("EventLoop can only be bound once");
  }
  try {
    processor_.Bind();
    auto status = Initialize();
    if (status.ok()) {
      state_.store(State::kBound, std::memory_order_release);
      return status;
    }
    (void)Close();
    return status;
  } catch (...) {
    if (processor_.IsOwner()) {
      (void)Close();
    } else {
      state_.store(State::kClosed, std::memory_order_release);
    }
    throw;
  }
}

Status EventLoop::Close() {
  auto state = state_.load(std::memory_order_acquire);
  if (state == State::kClosed) {
    return OkStatus();
  }
  if (state == State::kUnbound) {
    if (state_.compare_exchange_strong(state, State::kClosed,
                                       std::memory_order_acq_rel)) {
      return OkStatus();
    }
    return FailedPreconditionError("EventLoop binding is in progress");
  }
  if (!processor_.IsOwner() || running_ || state == State::kClosing) {
    return FailedPreconditionError("EventLoop Close requires an idle owner");
  }
  state_.store(State::kClosing, std::memory_order_release);
  processor_.Close();
  ready_.clear();
  // Capture destructors may unregister other hooks or socket watches. Inactive
  // snapshots keep hook storage alive while such reentrant cleanup executes.
  for (auto& registration : execution_registrations_) {
    registration->active = false;
  }
  execution_snapshot_.clear();
  execution_snapshot_.swap(execution_registrations_);
  execution_snapshot_.clear();
  try {
    CloseSockets();
  } catch (...) {
    // An allocation failure while removing a watch must not strand the native
    // queue or leave the object bound. No user dispatch is active at this
    // point.
    for (auto& entry : sockets_) {
      entry.second->active = false;
      entry.second->listener = nullptr;
    }
    sockets_.clear();
    pending_sockets_.clear();
    artificial_sockets_.clear();
    socket_batch_.clear();
    Uninitialize();
    state_.store(State::kClosed, std::memory_order_release);
    throw;
  }
  pending_sockets_.clear();
  artificial_sockets_.clear();
  socket_batch_.clear();
  Uninitialize();
  state_.store(State::kClosed, std::memory_order_release);
  return OkStatus();
}

Status EventLoop::Initialize() {
  return OkStatus();
}

void EventLoop::Uninitialize() noexcept {}

void EventLoop::ReportEmptyTask() {
  BASE_LOG_EVERY_N_SEC(Warning, 5,
                       "EventLoop task submission rejected an empty callback");
}

Status EventLoop::ValidateTimer(bool empty) {
  if (!IsBound()) {
    return FailedPreconditionError("EventLoop is not bound");
  }
  processor_.CheckOwner();
  if (empty) {
    BASE_LOG_EVERY_N_SEC(Warning, 5,
                         "EventLoop::CreateTimer rejected an empty callback");
    return base::InvalidArgumentError("empty timer callback");
  }
  if (!processor_.accepting()) {
    LOGD("EventLoop::CreateTimer rejected: loop stopped");
    return base::FailedPreconditionError("loop stopped");
  }
  return OkStatus();
}

#if BASE_ENABLE_COROUTINES
StatusOr<std::unique_ptr<Timer>> EventLoop::CreateTimer() {
  auto status = ValidateTimer(false);
  if (!status.ok()) {
    return status;
  }
  return std::unique_ptr<Timer>(
      new Timer(coro::detail::TimerContext::Create(processor_)));
}
#endif

Status EventLoop::ValidateExecution(bool empty) {
  if (!IsBound()) {
    return FailedPreconditionError("EventLoop is not bound");
  }
  processor_.CheckOwner();
  if (empty) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "EventLoop::RegisterExecution rejected an empty callback");
    return base::InvalidArgumentError("empty execution callback");
  }
  if (!processor_.accepting()) {
    LOGD("EventLoop::RegisterExecution rejected: loop stopped");
    return base::FailedPreconditionError("loop stopped");
  }
  if (next_execution_id_ == 0) {
    BASE_LOG_EVERY_N_SEC(Error, 5, "EventLoop execution IDs exhausted");
    return base::ResourceExhaustedError("execution IDs exhausted");
  }
  return OkStatus();
}

bool EventLoop::UnregisterExecution(uint64_t id) {
  processor_.CheckOwner();
  auto it = std::find_if(execution_registrations_.begin(),
                         execution_registrations_.end(),
                         [id](const auto& entry) { return entry->id == id; });
  if (it == execution_registrations_.end()) {
    LOGD("EventLoop::UnregisterExecution: unknown id={}", id);
    return false;
  }
  (*it)->active = false;
  execution_registrations_.erase(it);
  return true;
}

base::Status EventLoop::RegisterSocket(SocketFd fd,
                                       SocketEventMask events,
                                       SocketEventListener* listener) {
  if (!IsBound()) {
    return FailedPreconditionError("EventLoop is not bound");
  }
  processor_.CheckOwner();
  if (!ValidSocket(fd) || !ValidSocketEvents(events) || !listener) {
    BASE_LOG_EVERY_N_SEC(Warning, 5,
                         "EventLoop::RegisterSocket invalid arguments: fd={} "
                         "events={} has_listener={}",
                         fd, static_cast<unsigned>(events),
                         (listener != nullptr));
    return base::InvalidArgumentError("invalid socket registration");
  }
  if (!processor_.accepting()) {
    LOGD("EventLoop::RegisterSocket rejected: loop stopped, fd={}", fd);
    return base::FailedPreconditionError("loop stopped");
  }
  if (sockets_.contains(fd)) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5, "EventLoop::RegisterSocket already registered: fd={}", fd);
    return base::AlreadyExistsError("socket already registered");
  }
  if (next_socket_id_ == 0) {
    BASE_LOG_EVERY_N_SEC(Error, 5, "EventLoop socket IDs exhausted");
    return base::ResourceExhaustedError("socket IDs exhausted");
  }
  const uint64_t id = next_socket_id_++;
  auto registration = std::make_shared<SocketRegistration>(
      SocketRegistration{fd, id, listener, events});
  sockets_.emplace(fd, registration);
  const auto status = AddSocketWatch(fd, id, events);
  if (!status.ok()) {
    LOGD("EventLoop::RegisterSocket rolling back fd={} id={}: {}", fd, id,
         status.ToString());
    registration->active = false;
    sockets_.erase(fd);
  }
  return status;
}

base::Status EventLoop::UnregisterSocket(SocketFd fd) {
  processor_.CheckOwner();
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    LOGD("EventLoop::UnregisterSocket: unknown fd={}", fd);
    return base::NotFoundError("socket not registered");
  }
  const auto registration = it->second;
  registration->active = false;
  registration->listener = nullptr;
  sockets_.erase(it);
  // Detach the listener even if removing the OS watch fails. The platform
  // retains any native context that could still receive a late event.
  return RemoveSocketWatch(fd, registration->id);
}

base::Status EventLoop::RearmSocket(SocketFd fd, SocketEventMask events) {
  processor_.CheckOwner();
  if (!ValidSocketEvents(events)) {
    BASE_LOG_EVERY_N_SEC(Warning, 5,
                         "EventLoop::RearmSocket invalid events={} fd={}",
                         static_cast<unsigned>(events), fd);
    return base::InvalidArgumentError("invalid socket events");
  }
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    LOGD("EventLoop::RearmSocket: unknown fd={}", fd);
    return base::NotFoundError("socket not registered");
  }
  if (SupportsEdgeTriggered()) {
    LOGD("EventLoop::RearmSocket rejected for ET backend: fd={}", fd);
    return base::FailedPreconditionError(
        "edge-triggered sockets do not require rearming");
  }
  auto& registration = *it->second;
  const SocketEventMask armed = registration.armed | events;
  if (armed == registration.armed) {
    return base::OkStatus();
  }
  const auto status = UpdateSocketWatch(fd, registration.id, armed);
  if (status.ok()) {
    registration.armed = armed;
  }
  return status;
}

base::Status EventLoop::ArtificiallyNotifyEvent(SocketFd fd,
                                                SocketEventMask events) {
  processor_.CheckOwner();
  if (!ValidSocketEvents(events)) {
    BASE_LOG_EVERY_N_SEC(
        Warning, 5,
        "EventLoop::ArtificiallyNotifyEvent invalid events={} fd={}",
        static_cast<unsigned>(events), fd);
    return base::InvalidArgumentError("invalid socket events");
  }
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    LOGD("EventLoop::ArtificiallyNotifyEvent: unknown fd={}", fd);
    return base::NotFoundError("socket not registered");
  }
  auto& registration = it->second;
  registration->artificial |= events;
  if (!registration->artificial_queued) {
    registration->artificial_queued = true;
    artificial_sockets_.push_back(registration);
  }
  return base::OkStatus();
}

base::Status EventLoop::RunOnce(base::TimeDelta max_wait) {
  if (!IsBound() || std::this_thread::get_id() != processor_.owner_thread()) {
    return FailedPreconditionError(
        "EventLoop RunOnce requires its bound owner");
  }
  if (running_) {
    BASE_LOG_EVERY_N_SEC(Warning, 5, "EventLoop::RunOnce rejected nested call");
    return base::FailedPreconditionError("nested RunOnce");
  }
  if (max_wait < base::TimeDelta::Zero()) {
    BASE_LOG_EVERY_N_SEC(Warning, 5,
                         "EventLoop::RunOnce rejected negative max_wait={}",
                         max_wait.ToString());
    return base::InvalidArgumentError("negative max_wait");
  }
  running_ = true;
  struct Reset {
    bool& value;
    ~Reset() { value = false; }
  } reset{running_};
  auto& processor = processor_;
  const Timestamp limit = max_wait == base::TimeDelta::Zero()
                              ? Timestamp::Zero()
                          : max_wait == base::TimeDelta::Infinite()
                              ? Timestamp::Infinite()
                              : clock().Now().SaturatingAdd(max_wait);
  // Freeze eligibility before invoking user code, but sample timer readiness
  // after the ordinary batch: older timers can expire while that batch runs.
  // Cancellation removes their heap entries; a rearm gets a sequence beyond
  // cutoff and cannot reintroduce the old generation into this turn.
  if (!artificial_sockets_.empty()) {
    PrepareArtificialEvents();
  }
  const uint64_t cutoff = processor.BeginTurn();
  const bool ran_tasks = processor.RunTasks();
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
  // A task-only loop has no user native completion to poll. Recheck after
  // callbacks, which may register timers, hooks or I/O. Coalesced wakes stay
  // queued until the next blocking wait; processor ingress remains visible.
  // Public owner/reentrancy checks and the frozen task turn remain unchanged.
  if (ran_tasks && !native_io_used_.load(std::memory_order_relaxed) &&
      !processor.HasTimers() && ready_.empty() &&
      execution_registrations_.empty() && execution_snapshot_.empty()) {
    BASE_DCHECK(pending_sockets_.empty() && artificial_sockets_.empty() &&
                socket_batch_.empty());
    return base::OkStatus();
  }
#endif
  if (processor.HasTimers()) {
    processor.TakeReady(clock().Now(), cutoff, ready_);
  }
  const bool had_tasks = ran_tasks || !ready_.empty();
  if (!ready_.empty()) {
    processor.RunReady(ready_);
  }
  const Timestamp execution_deadline =
      execution_registrations_.empty() && execution_snapshot_.empty()
          ? Timestamp::Infinite()
          : RunExecutions();
  // After doing work, poll I/O instead of sleeping before returning control to
  // the caller. Only query the submission queue when a blocking wait is
  // possible.
  Timestamp deadline = Timestamp::Zero();
  if (!had_tasks && pending_sockets_.empty() && artificial_sockets_.empty()) {
    deadline = std::min({limit, execution_deadline, processor.NextDeadline()});
  }
  base::Status status = Wait(deadline);
  if (status.ok() && !had_tasks && deadline != Timestamp::Zero() &&
      execution_registrations_.empty()) {
    // An idle producer wake need not spend another turn executing its first
    // ordinary snapshot and then polling I/O again. Keep execution-hook order
    // unchanged, and keep the original timer cutoff below. Native callbacks
    // that queued owner work prevent this handoff from overtaking that work.
    processor.RunTasksAfterWait();
  }
  if (!pending_sockets_.empty() || !socket_batch_.empty()) {
    status.Update(DispatchSocketEvents());
  }
  if (!status.ok()) {
    return status;
  }
  // Waiting/I/O can make an older timer due. Reuse the original cutoff so a
  // callback cannot repeatedly rearm itself and monopolize this RunOnce.
  if (processor.HasTimers()) {
    processor.TakeReady(clock().Now(), cutoff, ready_);
  }
  if (!ready_.empty()) {
    processor.RunReady(ready_);
  }
  if (!execution_registrations_.empty() || !execution_snapshot_.empty()) {
    RunExecutions();
  }
  return base::OkStatus();
}

bool EventLoop::IsOnLoopThread() const {
  const auto state = state_.load(std::memory_order_acquire);
  return state != State::kUnbound && state != State::kClosed &&
         processor_.IsOwner();
}

const Clock& EventLoop::clock() const {
  return clock_;
}

void EventLoop::StopAcceptingTasks() {
  processor_.Stop();
  // A callback may stop the loop after the current batch left the processor.
  for (auto& entry : ready_) {
    if (!entry.task->reusable) {
      processor_.Cancel(*entry.task);
    }
  }
}

base::Status EventLoop::UpdateSocketWatch(SocketFd, uint64_t, SocketEventMask) {
  return base::FailedPreconditionError(
      "backend uses permanent socket interests");
}

void EventLoop::NotifySocketEvent(SocketFd fd,
                                  uint64_t id,
                                  SocketEventMask events) {
  processor_.CheckOwner();
  auto it = sockets_.find(fd);
  if (it != sockets_.end() && it->second->id == id) {
    QueueSocketEvent(it->second, events & it->second->armed);
  } else {
    LOGT("EventLoop ignored stale socket notification: fd={} id={}", fd, id);
  }
}

void EventLoop::CloseSockets() {
  processor_.CheckOwner();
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
    const base::TimeDelta delay = entry->invoke(entry.get());
    if (entry->active) {
      if (delay < base::TimeDelta::Zero()) {
        BASE_LOG_EVERY_N_SEC(Warning, 5,
                             "EventLoop execution id={} returned negative "
                             "delay={}; clamping to zero",
                             entry->id, delay.ToString());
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

base::Status EventLoop::DispatchSocketEvents() {
  // Clear queue flags while building the batch, before calling listeners.
  // Reentrant notifications then create future work instead of modifying the
  // event mask currently being delivered to a listener.
  socket_batch_.clear();
#if BASE_LINUX_ARM32_GCC
  // A lone edge-triggered registration is the entire snapshot. Hold it
  // locally and clear its queue flags before invoking a reentrant listener.
  if (pending_sockets_.size() == 1 && SupportsEdgeTriggered()) {
    auto registration = std::move(pending_sockets_.front());
    pending_sockets_.pop_front();
    const auto events = registration->pending;
    registration->pending = 0;
    registration->queued = false;
    if (registration->active) {
      registration->listener->OnSocketEvent(this, registration->fd, events);
    }
    return base::OkStatus();
  }
#endif
  const size_t count = std::min<size_t>(128, pending_sockets_.size());
  for (size_t i = 0; i < count; ++i) {
    auto registration = std::move(pending_sockets_.front());
    pending_sockets_.pop_front();
    const auto events = registration->pending;
    registration->pending = 0;
    registration->queued = false;
    socket_batch_.push_back({std::move(registration), events});
  }
  base::Status result;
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

base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(const Clock& clock) {
#if defined(_WIN32)
  return CreateEventLoop(EventLoopType::kIocp, clock);
#elif defined(__APPLE__)
  auto loop = std::unique_ptr<KqueueEventLoop>(new KqueueEventLoop(clock));
#else
  auto loop = std::unique_ptr<EpollEventLoop>(new EpollEventLoop(clock));
#endif
#if !defined(_WIN32)
  return std::unique_ptr<EventLoop>(std::move(loop));
#endif
}

#if defined(_WIN32)
base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(EventLoopType type,
                                                           const Clock& clock) {
  if (type == EventLoopType::kIocp) {
    auto loop = std::unique_ptr<IocpEventLoop>(new IocpEventLoop(clock));
    return std::unique_ptr<EventLoop>(std::move(loop));
  }
  if (type == EventLoopType::kWfmo) {
    auto loop = std::unique_ptr<WfmoEventLoop>(new WfmoEventLoop(clock));
    return std::unique_ptr<EventLoop>(std::move(loop));
  }
  LOGW("Invalid EventLoop type");
  return base::InvalidArgumentError("invalid EventLoop type");
}
#endif

}  // namespace base
