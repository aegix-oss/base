#ifndef BASE_EXECUTOR_H_
#define BASE_EXECUTOR_H_

#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#include "base/coroutine/resume_mode.h"
#include "base/event_loop.h"

#if BASE_ENABLE_COROUTINES
#include "base/coroutine/coroutine.h"
#include "base/coroutine/delayed_awaiter.h"
#include "base/coroutine/spawn_scope.h"
#include "base/coroutine/this_coro.h"
#include "base/coroutine/yield.h"
#endif

namespace base {

// Owns an initially unbound EventLoop for its entire lifetime. The driving
// thread binds and closes it; destruction may run on another thread after Join.
// This is a single-run object: construct a new Executor for another run.
// Start/Run/Join/destruction must be externally serialized. While running,
// multiple producers may Post/Invoke/Spawn concurrently. Before Stop/Shutdown
// or destruction, stop producers and wait for all submission calls to return;
// queued asynchronous callbacks need not have finished. A callback must follow
// the same rule before stopping the loop, including exit by uncaught exception.
// Never destroy this from its callback. Submission preconditions are diagnosed
// only in debug builds; release callers must obey them. The debug running-state
// check does not protect submissions racing with shutdown.
class Executor final {
 public:
  // Optional UTF-8 diagnostic name. Empty defaults to worker_<process ID>.
  // Run names the caller; Start names only the worker. Naming
  // is best effort and subject to OS limits. The original name is not restored.
  // Defaults to kBaseChained with coroutine support, kCorralFifo otherwise.
  explicit Executor(std::string thread_name = {});
  // The mode is fixed at construction. Explicit kBaseChained requires
  // coroutine support and throws std::invalid_argument without it.
  Executor(std::string thread_name, CoroutineResumeMode mode);
  // Requests Shutdown and joins the worker. Queued work is not implicitly
  // drained: use Stop followed by Join if every accepted Post must execute.
  // For current-thread mode, let Run return before destruction.
  ~Executor();
  Executor(const Executor&) = delete;
  Executor& operator=(const Executor&) = delete;

  // Borrowed pointer to the Executor driving this thread, or nullptr outside
  // an Executor run. Available to callbacks, coroutines and shutdown cleanup,
  // including builds without coroutine support. Nested Run temporarily
  // replaces the current Executor and restores it on exit, including errors.
  static Executor* Current() noexcept { return current_; }

  // Asynchronous ordinary work, accepted only after Start succeeds or inside
  // Run. Debug diagnoses submissions before startup/after Stop/Shutdown with
  // logic_error; release requires valid admission and a nonempty callback.
  // Never runs inline. No Executor mutex: foreign publications use the
  // scheduler's queue lock; owner publications need no queue lock. Observe the
  // lifecycle contract above: this call must finish before another thread
  // starts closing the loop. The concrete callable is stored once: an rvalue
  // moves once, an lvalue copies once. Invoked as an rvalue, matching
  // EventLoop; supports move-only captures. The running path adds no callable
  // wrapper/allocation. Empty function pointers/std::function throw
  // invalid_argument in debug only. Keep this alive throughout submission. Do
  // not directly stop/close the owned EventLoop while using Executor submission
  // APIs. An uncaught callback exception requests shutdown and is rethrown by
  // Join (worker mode) or Run, after owner-thread cleanup.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  void Post(Callback&& callback) {
#ifndef NDEBUG
    CheckCallback(callback);
    CheckRunning();
#endif
    loop_->PostExecutorTask(std::forward<Callback>(callback), &run_callbacks_);
  }

  void Post(std::nullptr_t) {
#ifndef NDEBUG
    throw std::invalid_argument("empty Executor callback");
#endif
  }

#if BASE_ENABLE_COROUTINES
  // Thread-safe submission through Post; requires Start or an active Run.
  // The root is owned by this Executor's nursery until it finishes. Function
  // and decayed arguments live through completion; use std::ref deliberately.
  // Results belong in awaited child tasks; roots must produce void. A root
  // exception cancels the other roots and is rethrown by Join / Run.
  template <class Function, class... Args>
    requires(std::invocable<std::decay_t<Function>, std::decay_t<Args>...> &&
             coro::Awaitable<std::invoke_result_t<std::decay_t<Function>,
                                                  std::decay_t<Args>...>,
                             void>)
  void Spawn(Function&& function, Args&&... args) {
#ifndef NDEBUG
    CheckCallback(function);
#endif
    Post([this, function = std::forward<Function>(function),
          arguments = std::tuple<std::decay_t<Args>...>(
              std::forward<Args>(args)...)]() mutable {
      std::apply(
          [&](auto&&... values) {
            spawn_scope_->Spawn(std::move(function),
                                std::forward<decltype(values)>(values)...);
          },
          std::move(arguments));
    });
  }

  // Owner-thread-only leaf awaiters. Relative time starts at suspension;
  // nonpositive durations and past deadlines still yield to a later turn.
  // WaitUntil uses this EventLoop's monotonic clock, not wall-clock time;
  // Timestamp::Zero is invalid and Infinite waits until cancelled.
  coro::DelayedAwaiter WaitFor(TimeDelta delay) {
    return coro::DelayedAwaiter(event_loop(), delay);
  }
  coro::DelayedAwaiter WaitUntil(Timestamp deadline) {
    return coro::DelayedAwaiter(event_loop(), deadline);
  }
  coro::Yield Yield() { return coro::Yield(event_loop()); }
#endif

  // Requires a running EventLoop with admission open, including owner calls.
  // Borrows the supplied callback until this synchronous call returns; no move
  // or copy when directly callable (otherwise makes a local decayed copy).
  // On the loop thread, invokes without a future;
  // Elsewhere, requires a running Executor with admission open, submits, and
  // waits for the result/exception. Supports void, references and move-only
  // results. Never hold a lock needed by the callback while waiting.
  // Exceptions thrown by an invoked callable propagate to its caller, not the
  // driver. Finish foreign Invoke calls before requesting shutdown. Admission
  // and nonempty-callback diagnostics are debug-only, as for Post.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_v<std::decay_t<Callback>&>)
  auto Invoke(Callback&& callback)
      -> std::invoke_result_t<std::decay_t<Callback>&> {
    // Debug rejects misuse before allocating or copying the callback.
#ifndef NDEBUG
    CheckRunning();
    CheckCallback(callback);
#endif
    using F = std::decay_t<Callback>;
    using R = std::invoke_result_t<F&>;
    auto call = [&callback]() -> R {
      if constexpr (std::is_invocable_r_v<R, decltype((callback))>) {
        return std::invoke(callback);
      } else {
        F local(std::forward<Callback>(callback));
        return std::invoke(local);
      }
    };
    if (IsCurrent()) {
      return call();
    }
    std::packaged_task<R()> task(std::move(call));
    auto result = task.get_future();
    loop_->PostExecutorTask(std::move(task), &run_callbacks_);
    return result.get();
  }

  // Create an owned worker and return after EventLoop initialization succeeds.
  // May be called only once. Initialization/thread creation failures propagate
  // to the caller. The driving thread binds and initializes the EventLoop.
  void Start();

  // Bind and drive the loop on this calling thread; no worker is created.
  // Schedule the entry before opening admission, then run it from RunOnce with
  // Current(), Post, Invoke and coroutine APIs available. Ordinary callbacks
  // may be move-only; coroutine functions are retained by the root nursery.
  // Blocks until Stop/Shutdown, and rethrows entry/driver failures after
  // cleanup. Start and Run are mutually exclusive, single-use entry points. A
  // returning entry does not stop the loop automatically: call Stop when work
  // is finished.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_v<std::decay_t<Callback>&&>)
  void Run(Callback&& callback) {
    CheckCallback(callback);
    auto entry = [this, callback = std::forward<Callback>(callback)]() mutable {
#if BASE_ENABLE_COROUTINES
      if constexpr (coro::Awaitable<
                        std::invoke_result_t<std::decay_t<Callback>&&>, void>) {
        spawn_scope_->Spawn(std::move(callback));
      } else
#endif
      {
        std::invoke(std::move(callback));
      }
    };
    RunCurrent(
        [](void* context) { (*static_cast<decltype(entry)*>(context))(); },
        &entry);
  }

  void Run(std::nullptr_t) {
    throw std::invalid_argument("empty Executor callback");
  }

  // Requires producers stopped and submission calls completed. Sets running
  // false immediately, then drains accepted ordinary work
  // through an EventLoop fence before exiting. With coroutine support, also
  // waits for accepted roots and their children (including coroutine timers).
  // Ordinary delayed work is not waited for and is cancelled at teardown. Due
  // timers and callbacks in the current RunOnce may still run. Nonblocking,
  // idempotent, callable from a callback. Before startup, prevents Start/Run.
  void Stop();
  // Same producer-quiescence precondition as Stop. Sets running false and
  // requests exit after the current RunOnce. Its task
  // snapshot may finish; tasks left for later turns are cancelled at teardown.
  // Does not interrupt a running callback. Nonblocking and idempotent;
  // before startup it prevents Start/Run.
  // With coroutine support, cancels the root nursery and continues driving
  // internal completions until it closes. Executor Post/Invoke/Spawn callbacks
  // queued for later turns are discarded. Cancellation is cooperative; an
  // uncancellable wait can delay shutdown indefinitely.
  void Shutdown();
  // Waits for worker exit and rethrows any driver/Post exception. Does not
  // request stopping. No-op before Start; forbidden on the loop thread.
  // In current-thread mode Run itself provides completion and error
  // reporting.
  void Join();

  // Borrowed access only from the running loop thread (e.g. inside Post or
  // Invoke); throws logic_error elsewhere or before initialization. Do not
  // retain the reference beyond the run. Direct EventLoop submissions retain
  // EventLoop's own contracts; they do not reopen Executor admission.
  EventLoop& event_loop();
  bool IsCurrent() const;
  const std::string& thread_name() const noexcept { return thread_name_; }

 private:
  template <class F>
  static void CheckCallback(const F& callback) {
    if (IsEmptyCallback(callback)) {
      throw std::invalid_argument("empty Executor callback");
    }
  }

  // State check, not a lease on the loop. The caller serializes submission with
  // shutdown, so no counter or second admission gate is needed on this path.
  void CheckRunning() const {
    if (!running_.load(std::memory_order_acquire)) {
      throw std::logic_error("Executor is not running");
    }
  }

  // Synchronous type-erased borrow of Run's entry; valid until Drive returns.
  void RunCurrent(void (*entry)(void*), void* context);
  // Bind, publish readiness, drive and close on this thread. A null entry is
  // used by Start; Run queues its entry before allowing external submissions.
  std::exception_ptr Drive(void (*entry)(void*) = nullptr,
                           void* context = nullptr);

 private:
  inline static thread_local Executor* current_ = nullptr;
  const std::string thread_name_;
#if BASE_ENABLE_COROUTINES
  friend class coro::SpawnScopeTestPeer;
  const CoroutineResumeMode resume_mode_;
#endif
  std::thread worker_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  // Created unbound with Executor; the worker binds and closes it. Storage
  // survives Join and is finally destroyed with Executor. mutex_ guards only
  // lifecycle transitions. Callers finish submissions before requesting exit.
  std::unique_ptr<EventLoop> loop_;
  std::thread::id owner_;
  bool started_ = false;
  bool ready_ = false;
  bool finished_ = false;
  bool drain_requested_ = false;
  // Application submission state: true after initialization, false from the
  // start of Stop/Shutdown. The driver may still drain/cancel work while false.
  std::atomic<bool> running_{false};
  bool shutdown_requested_ = false;
  // Monotonic hint: until Stop/Shutdown publishes a request, Run need not
  // acquire mutex_ to inspect the protected lifecycle flags on every turn.
  // Once true, all control processing still uses mutex_.
  std::atomic<bool> stop_requested_{false};
  bool stop_fence_scheduled_ = false;
  bool stop_fence_reached_ = false;  // Owner thread only.
  bool run_callbacks_ = true;  // Owner only; outlives all scheduled callbacks.
#if BASE_ENABLE_COROUTINES
  coro::SpawnScope* spawn_scope_ = nullptr;  // Borrowed, owner only.
#endif
  std::exception_ptr startup_failure_;
  std::exception_ptr failure_;
};
}  // namespace base
#endif  // BASE_EXECUTOR_H_
