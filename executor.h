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
#include <vector>

#include "base/event_loop.h"

namespace base {

// Owns one EventLoop and drives it on exactly one thread. The loop is created
// and destroyed on that thread, including when Start(false) creates a worker.
// This is a single-run object: construct a new Executor for another run.
// Start/Join/destruction must be externally serialized. Post, Invoke, Stop and
// Shutdown may be called concurrently while the object remains alive. Stop
// external producers before destruction; never destroy this from its callback.
class Executor final {
 public:
  // Optional UTF-8 diagnostic name. Empty preserves the thread's OS name.
  // Start(true) names the caller; Start(false) names only the worker. Naming
  // is best effort and subject to OS limits. The original name is not restored.
  explicit Executor(std::string thread_name = {});
  // Requests Shutdown and joins the worker. Queued work is not implicitly
  // drained: use Stop followed by Join if every accepted Post must execute.
  // For current-thread mode, let Start(true) return before destruction.
  ~Executor();
  Executor(const Executor&) = delete;
  Executor& operator=(const Executor&) = delete;

  // Asynchronous ordinary work. Before startup, saves work in a temporary
  // queue; once running, submits directly to EventLoop. Never runs inline.
  // The concrete callable is stored once: an rvalue moves once, an lvalue
  // copies once. Invoked as an rvalue, matching EventLoop; supports move-only
  // captures. The running path adds no callable wrapper/allocation. Empty
  // function pointers/std::function throw invalid_argument. Admission after
  // Stop/Shutdown throws logic_error. Keep this alive throughout submission.
  // An uncaught callback exception requests shutdown and is rethrown by Join
  // (worker mode) or Start(true), after owner-thread cleanup.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_r_v<void, std::decay_t<Callback>&&>)
  void Post(Callback&& callback) {
    CheckCallback(callback);
    {
      std::lock_guard lock(mutex_);
      CheckAcceptingLocked();
      if (loop_) {
        DetachTask(loop_->PostTask(std::forward<Callback>(callback)));
        return;
      }
    }
    // Cold path only. Moving the pointer during startup keeps F at one move,
    // including rvalue-only callables; packaged_task supplies type erasure.
    std::packaged_task<void()> pending(
        [owned = std::make_unique<std::decay_t<Callback>>(
             std::forward<Callback>(callback))] {
          std::invoke(std::move(*owned));
        });
    std::lock_guard lock(mutex_);
    CheckAcceptingLocked();
    if (loop_) {  // Startup may have completed during callback construction.
      PostPendingLocked(pending);
    } else {
      before_start_.push_back(std::move(pending));
    }
  }

  void Post(std::nullptr_t) {
    throw std::invalid_argument("empty Executor callback");
  }

  // Requires a running EventLoop; never enters the pre-start queue.
  // Borrows the supplied callback until this synchronous call returns; no move
  // or copy when directly callable (otherwise makes a local decayed copy).
  // On the loop thread, invokes without a future;
  // this inline path is also available to callbacks draining after Stop.
  // Elsewhere, requires a running Executor with admission open, submits, and
  // waits for the result/exception. Supports void, references and move-only
  // results. Never hold a lock needed by the callback while waiting.
  // Shutdown can discard an accepted invocation: its waiter receives
  // future_error(broken_promise), rather than waiting indefinitely. Exceptions
  // thrown by an invoked callable propagate to its caller, not the driver.
  template <class Callback>
    requires(std::is_constructible_v<std::decay_t<Callback>, Callback&&> &&
             std::is_invocable_v<std::decay_t<Callback>&>)
  auto Invoke(Callback&& callback)
      -> std::invoke_result_t<std::decay_t<Callback>&> {
    // Reject before allocating a node/future or copying the callback.
    if (!running_.load(std::memory_order_acquire)) {
      throw std::logic_error("Executor Invoke requires a running EventLoop");
    }
    CheckCallback(callback);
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
    if (IsCurrentThread()) {
      return call();
    }
    std::packaged_task<R()> task(std::move(call));
    auto result = task.get_future();
    {
      std::lock_guard lock(mutex_);
      CheckAcceptingLocked();
      if (!running_.load(std::memory_order_acquire)) {
        throw std::logic_error("Executor Invoke requires a running EventLoop");
      }
      DetachTask(loop_->PostTask(std::move(task)));
    }
    return result.get();
  }

  // true: run on the caller, blocking until stopped or failed. false: start
  // an owned worker and return after EventLoop initialization succeeds.
  // May be called only once. Initialization/thread creation failures propagate
  // to the caller. No EventLoop is constructed on the wrong thread.
  void Start(bool current_thread);
  // Closes Executor admission immediately, then drains accepted ordinary work
  // through an EventLoop fence before exiting. Does not wait for future timer
  // deadlines; remaining delayed work is cancelled at teardown. Already due
  // timers and callbacks in the current RunOnce may still run. Nonblocking,
  // idempotent, callable from a callback. Stop before Start drains prequeued
  // work when Start is subsequently called.
  void Stop();
  // Closes admission and requests exit after the current RunOnce. Its task
  // snapshot may finish; tasks left for later turns are cancelled at teardown.
  // Does not interrupt a running callback. Nonblocking and idempotent;
  // before startup it discards pending work and prevents Start.
  void Shutdown();
  // Waits for worker exit and rethrows any driver/Post exception. Does not
  // request stopping. No-op before Start; forbidden on the loop thread.
  // In current-thread mode Start itself provides completion and error
  // reporting.
  void Join();

  // Borrowed access only from the running loop thread (e.g. inside Post or
  // Invoke); throws logic_error elsewhere or before initialization. Do not
  // retain the reference beyond the run. Direct EventLoop submissions retain
  // EventLoop's own contracts; they do not reopen Executor admission.
  EventLoop& event_loop();
  bool IsCurrentThread() const;
  const std::string& thread_name() const noexcept { return thread_name_; }

 private:
  template <class F>
  static void CheckCallback(const F& callback) {
    if (internal::IsEmptyCallback(callback)) {
      throw std::invalid_argument("empty Executor callback");
    }
  }

  void CheckAcceptingLocked() const;
  static void DetachTask(ScopedTask task);
  void PostPendingLocked(std::packaged_task<void()>& pending);
  std::exception_ptr Run();

 private:
  const std::string thread_name_;
  std::thread worker_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  // Only used until EventLoop initialization; flushed before publishing ready_.
  std::vector<std::packaged_task<void()>> before_start_;
  // Published only while safe to post/wake under mutex_.
  EventLoop* loop_ = nullptr;
  std::thread::id owner_;
  bool started_ = false;
  bool ready_ = false;
  bool finished_ = false;
  bool stop_requested_ = false;
  std::atomic<bool> running_{false};
  bool shutdown_requested_ = false;
  bool stop_fence_scheduled_ = false;
  bool stop_fence_reached_ = false;  // Owner thread only.
  std::exception_ptr startup_failure_;
  std::exception_ptr failure_;
};
}  // namespace base
#endif  // BASE_EXECUTOR_H_
