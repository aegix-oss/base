#ifndef BASE_EVENT_LOOP_H_
#define BASE_EVENT_LOOP_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/clock.h"
#include "base/delayed_task.h"
#include "base/flat_hash_map.h"
#include "base/status.h"
#include "base/statusor.h"
#include "base/task.h"
#include "base/task_processor.h"
#include "base/timer.h"

namespace base {
#if defined(_WIN32)
// IOCP remains the default and supports native completion adapters. WFMO is a
// bounded readiness-only alternative with a shared high-resolution timer.
enum class EventLoopType { kIocp, kWfmo };
#endif
// NativeHandle identifies the backend's OS queue; SocketFd identifies a socket.
// Neither alias transfers ownership. Use the platform-specific header when a
// protocol adapter needs native completion registration rather than readiness.
#if defined(_WIN32)
using NativeHandle = void*;
using SocketFd = uintptr_t;
#else
using NativeHandle = int;
using SocketFd = int;
#endif
using SocketEventMask = uint8_t;
inline constexpr SocketFd kInvalidSocketFd = static_cast<SocketFd>(-1);
inline constexpr SocketEventMask kSocketEventReadable = 0x01;
inline constexpr SocketEventMask kSocketEventWritable = 0x02;
inline constexpr SocketEventMask kSocketEventError = 0x04;

class EventLoop;
class Executor;
namespace coro {
class Yield;
}

// Borrowed by RegisterSocket. Notifications run on the loop's owner thread;
// they report readiness and never consume socket data on behalf of the caller.
class SocketEventListener {
 public:
  virtual ~SocketEventListener() = default;
  virtual void OnSocketEvent(EventLoop* loop,
                             SocketFd fd,
                             SocketEventMask events) = 0;
};

// Common task, timer, execution and socket dispatch policy for all backends.
// Construction does not bind a thread. Bind on the intended owner before using
// the loop; only task posting, WakeUp and documented observations may then run
// elsewhere. Stop/join producers and finish I/O/coroutine shutdown before Close
// on the owner. An unbound or closed object may be destroyed on any thread,
// after all concurrent access has ended. The supplied Clock must outlive it.
class EventLoop {
 private:
  struct SocketRegistration;

 protected:
  explicit EventLoop(const Clock& clock);

 public:
  virtual ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  // Bind once to the calling thread and initialize the native backend. Tasks
  // are rejected until this succeeds. Failure cleans partial initialization
  // and permanently closes the object; exceptions also leave it destructible.
  Status Bind();

  // Owner only after Bind, outside RunOnce. Stop/join producers and finish
  // borrowed native I/O and coroutine cleanup first: this does not drive them
  // or own external Socket/Timer objects. Invalidates task handles, releases
  // owned callbacks and native resources. Idempotent once closed; an unbound
  // object may also be closed without binding. Destruction itself runs no work.
  Status Close();
  // Thread-safe observation, not protection against concurrent
  // Close/destruction.
  bool IsBound() const noexcept {
    return state_.load(std::memory_order_acquire) == State::kBound;
  }
  // Thread-safe, asynchronous, one-shot submission. An empty callback or a
  // stopped loop returns an invalid handle. The handle cancels on destruction:
  // retain it on the owner or call Detach() for fire-and-forget work. Producer
  // threads must detach or transfer their handles to the owner for
  // cancellation.
  [[nodiscard]] ScopedTask PostTask(std::nullptr_t) {
    ReportEmptyTask();
    return {};
  }

  [[nodiscard]] ScopedDelayedTask PostDelayedTask(std::nullptr_t, TimeDelta) {
    ReportEmptyTask();
    return {};
  }

  // Immediate work is owned by TaskQueue. The concrete handle retains
  // cancellation and cross-thread pending queries without a public wrapper.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  [[nodiscard]] ScopedTask PostTask(Callback&& callback) {
    if (IsEmptyCallback(callback)) {
      ReportEmptyTask();
      return {};
    }
    if (!IsBound()) {
      DiscardCallback(std::forward<Callback>(callback));
      return {};
    }
    bool wake = false;
    auto task =
        processor_.PostTask(std::forward<Callback>(callback), nullptr, &wake);
    if (task.IsValid() && wake) {
      WakeUp();
    }
    return task;
  }

  // Always returns a delayed handle. The processor normalizes nonpositive
  // delays to 500 microseconds, exactly as for the public delayed API.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  [[nodiscard]] ScopedDelayedTask PostDelayedTask(Callback&& callback,
                                                  base::TimeDelta delay) {
    if (IsEmptyCallback(callback)) {
      ReportEmptyTask();
      return {};
    }

    if (!IsBound()) {
      DiscardCallback(std::forward<Callback>(callback));
      return {};
    }

    bool wake = false;
    auto task = processor_.PostDelayedTask(std::forward<Callback>(callback),
                                           delay, nullptr, &wake);
    // Reuse the processor's owner check from this successful publication.
    if (task && wake) {
      WakeUp();
    }
    return ScopedDelayedTask(std::move(task));
  }

  // Owner only. Creates an initially unset, reusable one-shot timer. Its node
  // shares deadline ordering with delayed tasks, but retains its callback after
  // firing or Cancel() so it can be scheduled again without rebuilding it.
  [[nodiscard]] StatusOr<std::unique_ptr<Timer>> CreateTimer(std::nullptr_t) {
    return ValidateTimer(true);
  }
#if BASE_ENABLE_COROUTINES
  // Owner only. Coroutine mode: no user callback, await Timer::async_wait().
  // The mode is fixed at creation; the callback overload remains callback-only.
  [[nodiscard]] StatusOr<std::unique_ptr<Timer>> CreateTimer();
#endif

  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&>)
  [[nodiscard]] base::StatusOr<std::unique_ptr<Timer>> CreateTimer(
      Callback&& callback) {
    auto status = ValidateTimer(IsEmptyCallback(callback));
    if (!status.ok()) {
      DiscardCallback(std::forward<Callback>(callback));
      return status;
    }
    return std::unique_ptr<Timer>(
        new Timer(processor_.MakeTimer(std::forward<Callback>(callback))));
  }
  // Owner-only protocol progress hook, called before and after the native wait
  // in a successful RunOnce. The result is a wait hint measured from callback
  // entry, not a throttle on subsequent invocations: zero requests no blocking,
  // infinity adds no deadline, and negative values are logged/clamped to zero.
  // Registration returns a nonzero ID. Callbacks may register/unregister hooks;
  // a newly registered hook is excluded from the current execution snapshot.
  [[nodiscard]] StatusOr<uint64_t> RegisterExecution(std::nullptr_t) {
    return ValidateExecution(true);
  }
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<TimeDelta, std::decay_t<Callback>&>)
  [[nodiscard]] base::StatusOr<uint64_t> RegisterExecution(
      Callback&& callback) {
    auto status = ValidateExecution(IsEmptyCallback(callback));
    if (!status.ok()) {
      DiscardCallback(std::forward<Callback>(callback));
      return status;
    }
    const auto id = next_execution_id_++;
    execution_registrations_.push_back(
        std::make_shared<ExecutionRegistrationImpl<std::decay_t<Callback>>>(
            id, std::forward<Callback>(callback)));
    return id;
  }
  // Returns false for an unknown ID. A running callback remains alive through
  // its return even when it unregisters itself.
  bool UnregisterExecution(uint64_t id);

  // ET backends keep socket interests installed. Readers drain until blocked;
  // writers resume on writable notifications after a blocked send.
  virtual bool SupportsEdgeTriggered() const = 0;
  // Owner only; the caller owns the socket and listener. Unregister before
  // closing the socket or destroying the listener. Callbacks may unregister.
  base::Status RegisterSocket(SocketFd fd,
                              SocketEventMask events,
                              SocketEventListener* listener);
  // Invalidates the listener before removing the native watch. Late events
  // cannot target a later registration that happens to reuse the same fd.
  base::Status UnregisterSocket(SocketFd fd);
  // For non-ET backends, restore the supplied interest bits without clearing
  // other armed bits. ET backends reject this with FailedPrecondition.
  base::Status RearmSocket(SocketFd fd, SocketEventMask events);
  // Merge synthetic event bits for later delivery. Never invokes the listener
  // inline; calls made during dispatch are deferred to a later RunOnce.
  base::Status ArtificiallyNotifyEvent(SocketFd fd, SocketEventMask events);

  // Run an ordinary-task snapshot, due timers and protocol progress, then poll
  // native I/O and dispatch sockets, followed by due timers/progress again.
  // Timer readiness is sampled after the ordinary batch so older deadlines
  // reached during that batch need not wait for I/O callbacks as well.
  // If no task/timer batch ran before a blocking wait and no execution hook is
  // registered, an idle producer wake may deliver one ordinary snapshot before
  // returning. Owner posts made by native callbacks prevent that handoff.
  // Callback-posted ordinary work waits for a later turn; timer schedules
  // always retain the original turn cutoff, including when rearmed by this
  // handoff. There is no fixed ordinary-task count limit within a snapshot.
  // max_wait bounds the native wait deadline, not total callback execution
  // time. Nested calls and negative waits are rejected. Callbacks must not
  // throw or destroy the loop; they run synchronously on the bound thread.
  base::Status RunOnce(base::TimeDelta max_wait = base::TimeDelta::Infinite());
  // Thread-safe while bound; no-op before Bind/after Close. Calls must finish
  // before Close begins. Waking does not run tasks; the owner drives RunOnce.
  virtual void WakeUp() = 0;
  // Borrowed OS loop handle. Adapters must not close it or add a second
  // consumer. A readiness backend with no single native queue returns an
  // invalid handle (nullptr on Windows WFMO).
  virtual NativeHandle native_handle() const = 0;
  // Diagnostic backend/wait description, not a scheduling capability contract.
  virtual const char* wait_mechanism() const = 0;
  bool IsOnLoopThread() const;
  const Clock& clock() const;
  // Owner only; irreversible. Reject new tasks/timers/executions/socket watches
  // and cancel pending one-shot tasks. Existing timers, execution hooks and
  // native I/O remain available for draining; this is not a run-loop exit flag.
  void StopAcceptingTasks();

 protected:
#if defined(__linux__) || defined(__APPLE__)
  // Conservative by default for custom backends. native backends opt out until
  // native I/O is registered or the native handle escapes to an adapter.
  mutable std::atomic<bool> native_io_used_{true};
#endif
  // Called by Bind after processor ownership is established, before admission.
  // A task-only custom backend may use these default no-op implementations.
  virtual Status Initialize();

  // Called once by Close (also on partial initialization failure). The native
  // queue must outlive any contexts it can still reference during teardown.
  virtual void Uninitialize() noexcept;

  // Derived destructors check this before their members start being destroyed.
  void CheckClosed() const;

  // Block/poll until an absolute loop-clock deadline or native activity. Zero
  // means poll, infinity means no deadline. Native callbacks are dispatched
  // here; socket listeners are deferred to the common dispatch phase.
  virtual base::Status Wait(Timestamp deadline) = 0;
  // Backend watch hooks receive a unique registration ID. Store it with the
  // native context and return it through NotifySocketEvent; fd alone is not a
  // safe identity after close/reuse. These hooks must not call listeners
  // inline.
  virtual base::Status AddSocketWatch(SocketFd fd,
                                      uint64_t id,
                                      SocketEventMask events) = 0;
  virtual base::Status UpdateSocketWatch(SocketFd fd,
                                         uint64_t id,
                                         SocketEventMask events);
  virtual base::Status RemoveSocketWatch(SocketFd fd, uint64_t id) = 0;
  // Owner-only ingress from a native watch; stale IDs and unarmed bits are
  // filtered before readiness is merged into the pending notification queue.
  void NotifySocketEvent(SocketFd fd, uint64_t id, SocketEventMask events);
  // Close removes watches while backend resources still exist.
  void CloseSockets();
  // Snapshot registration ownership while invoking hooks, then return the
  // earliest wait hint among registrations that are still active.
  Timestamp RunExecutions();

  void QueueSocketEvent(const std::shared_ptr<SocketRegistration>& registration,
                        SocketEventMask events);
  void PrepareArtificialEvents();
  base::Status DispatchSocketEvents();

 private:
  friend class Executor;
  friend class coro::Yield;

  // Executor can discard its ordinary submissions while the same EventLoop
  // continues to service coroutine cancellation/I/O completion callbacks.
  // Executor's caller guarantees valid admission; debug diagnoses misuse.
  template <class Callback>
  void PostExecutorTask(Callback&& callback, const bool* run_allowed) {
#ifndef NDEBUG
    if (!IsBound()) {
      throw std::logic_error("Executor EventLoop is not bound");
    }
#endif
    bool wake = false;
    const bool posted = processor_.PostTask<false>(
        std::forward<Callback>(callback), run_allowed, &wake);
#ifndef NDEBUG
    if (!posted) {
      throw std::logic_error("Executor EventLoop rejected dispatch");
    }
#endif
    if (posted && wake) {
      WakeUp();
    }
  }
  void ReportEmptyTask();
  Status ValidateTimer(bool empty);
  Status ValidateExecution(bool empty);
  struct ExecutionRegistration {
    uint64_t id;
    TimeDelta (*invoke)(ExecutionRegistration*);
    bool active = true;
    Timestamp deadline;
  };
  template <class Callback>
  struct ExecutionRegistrationImpl : ExecutionRegistration {
    template <class F>
    ExecutionRegistrationImpl(uint64_t id, F&& value)
        : ExecutionRegistration{
              id,
              [](ExecutionRegistration* entry) {
                return std::invoke(
                    static_cast<ExecutionRegistrationImpl*>(entry)->callback);
              }},
          callback(std::forward<F>(value)) {}
    Callback callback;
  };
  std::vector<std::shared_ptr<ExecutionRegistration>> execution_registrations_;
  // Keeps callbacks alive while they register or unregister executions.
  std::vector<std::shared_ptr<ExecutionRegistration>> execution_snapshot_;

 private:
  struct SocketRegistration {
    SocketFd fd;
    uint64_t id;
    SocketEventListener* listener;
    // armed is interest state, pending is merged native/current-turn readiness,
    // and artificial holds synthetic bits awaiting next-turn preparation.
    SocketEventMask armed;
    SocketEventMask pending = 0;
    SocketEventMask artificial = 0;
    bool active = true;
    bool queued = false;
    bool artificial_queued = false;
  };

  struct SocketNotification {
    std::shared_ptr<SocketRegistration> registration;
    SocketEventMask events;
  };
  base::flat_hash_map<SocketFd, std::shared_ptr<SocketRegistration>> sockets_;
  // Queue ownership keeps registration metadata alive after UnregisterSocket;
  // active/listener decide whether delivery is still legal. Queued flags avoid
  // one queue entry per repeated notification of the same registration.
  std::deque<std::shared_ptr<SocketRegistration>> pending_sockets_;
  std::deque<std::shared_ptr<SocketRegistration>> artificial_sockets_;
  std::vector<SocketNotification> socket_batch_;

 private:
  enum class State { kUnbound, kBinding, kBound, kClosing, kClosed };
  std::atomic<State> state_{State::kUnbound};
  const Clock& clock_;
  TaskProcessor processor_;
  std::vector<ReadyScheduledTask> ready_;
  uint64_t next_execution_id_ = 1;
  uint64_t next_socket_id_ = 1;
  bool running_ = false;
#if defined(_WIN32)
 protected:
  // Use existing tail padding; registering I/O must not shift hot containers.
  mutable std::atomic<bool> native_io_used_{true};
#endif
};

// Construct an unbound host loop on any thread. Call Bind on its future owner;
// backend initialization errors are returned there. Clock must outlive the
// loop.
base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
    const Clock& clock = *Clock::Get());
#if defined(_WIN32)
// Explicit selection; never silently fall back to a different event loop type.
base::StatusOr<std::unique_ptr<EventLoop>> CreateEventLoop(
    EventLoopType type,
    const Clock& clock = *Clock::Get());
#endif
}  // namespace base
#endif  // BASE_EVENT_LOOP_H_
