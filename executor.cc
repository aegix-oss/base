#include "base/executor.h"

#include "base/check.h"
#include "base/logging.h"
#include "base/thread_utils.h"

namespace base {
namespace {
class CurrentExecutorGuard {
 public:
  CurrentExecutorGuard(Executor*& current, Executor* executor) noexcept
      : current_(current), previous_(std::exchange(current, executor)) {}
  ~CurrentExecutorGuard() { current_ = previous_; }
  CurrentExecutorGuard(const CurrentExecutorGuard&) = delete;
  CurrentExecutorGuard& operator=(const CurrentExecutorGuard&) = delete;

 private:
  Executor*& current_;
  Executor* previous_;
};
}  // namespace

Executor::Executor(std::string thread_name)
    : thread_name_(std::move(thread_name)) {
  LOGI("Executor '{}' ({}) constructed", thread_name_,
       static_cast<const void*>(this));
}

Executor::~Executor() {
  LOGI("Executor '{}' ({}) destroying", thread_name_,
       static_cast<const void*>(this));
  {
    std::lock_guard lock(mutex_);
    BASE_CHECK(owner_ != std::this_thread::get_id());
  }
  Shutdown();
  try {
    Join();
  } catch (...) { /* Run already logged the failure. */
  }
  LOGI("Executor '{}' ({}) destroyed", thread_name_,
       static_cast<const void*>(this));
}

void Executor::CheckDispatch(bool accepted) {
  if (!accepted) {
    throw std::logic_error("Executor EventLoop rejected dispatch");
  }
}

void Executor::CheckAcceptingLocked() const {
  if (drain_requested_ || shutdown_requested_ || finished_) {
    throw std::logic_error("Executor is not accepting work");
  }
}

void Executor::PostPendingLocked(std::packaged_task<void()>& pending) {
  auto result = pending.get_future();
  CheckDispatch(loop_->PostExecutorTask(
      [task = std::move(pending), result = std::move(result)]() mutable {
        task();
        result.get();  // Preserve Post's exception propagation to the driver.
      },
      &run_callbacks_));
}

void Executor::Start(bool current_thread) {
  LOGI("Executor '{}' ({}) Start requested: current_thread={}", thread_name_,
       static_cast<const void*>(this), current_thread);
  {
    std::unique_lock lock(mutex_);
    if (started_ || shutdown_requested_) {
      throw std::logic_error("Executor cannot be started again");
    }
    started_ = true;
    if (!current_thread) {
      try {
        worker_ = std::thread([this] { (void)Run(); });
      } catch (...) {
        started_ = false;
        throw;
      }
      changed_.wait(lock, [this] { return ready_; });
      auto failure = startup_failure_;
      lock.unlock();
      if (failure) {
        worker_.join();
        std::rethrow_exception(failure);
      }
      return;
    }
  }
  if (auto failure = Run()) {
    std::rethrow_exception(failure);
  }
}

std::exception_ptr Executor::Run() {
  CurrentExecutorGuard current(current_, this);
  {
    std::lock_guard lock(mutex_);
    owner_ = std::this_thread::get_id();
  }
  std::unique_ptr<EventLoop> owned_loop;
#if BASE_ENABLE_COROUTINES
  std::unique_ptr<coro::SpawnScope> owned_spawn_scope;
#endif
  std::exception_ptr failure;
  try {
    if (!thread_name_.empty()) {
      try {
        SetThreadName(thread_name_.c_str());
      } catch (...) {
        LOGW("Executor '{}' ({}) could not set its thread name", thread_name_,
             static_cast<const void*>(this));
      }
    }
    auto created = CreateEventLoop();
    if (!created.ok()) {
      throw std::runtime_error(created.status().ToString());
    }
    owned_loop = std::move(*created);
#if BASE_ENABLE_COROUTINES
    owned_spawn_scope = std::make_unique<coro::SpawnScope>(*owned_loop);
    spawn_scope_ = owned_spawn_scope.get();
#endif
    {
      std::lock_guard lock(mutex_);
      loop_ = owned_loop.get();
      if (!shutdown_requested_) {
        for (auto& operation : before_start_) {
          PostPendingLocked(operation);
        }
        before_start_.clear();
      }
      running_.store(true, std::memory_order_release);
      ready_ = true;
      changed_.notify_all();
    }
    LOGI("Executor '{}' ({}) EventLoop ready: backend={}", thread_name_,
         static_cast<const void*>(this), owned_loop->wait_mechanism());
    for (;;) {
#if BASE_ENABLE_COROUTINES
      if (owned_spawn_scope->failure()) {
        failure = owned_spawn_scope->failure();
        break;
      }
#endif
      if (stop_requested_.load(std::memory_order_acquire)) {
        std::lock_guard lock(mutex_);
        if (shutdown_requested_) {
          break;
        }
        if (stop_fence_reached_
#if BASE_ENABLE_COROUTINES
            && owned_spawn_scope->empty()
#endif
        )
          break;
        if (drain_requested_ && !stop_fence_scheduled_) {
          // All Executor submissions precede this fence: Stop closes admission
          // under the same mutex used to submit directly to EventLoop.
          auto fence =
              owned_loop->PostTask([this] { stop_fence_reached_ = true; });
          if (!fence.IsValid()) {
            throw std::logic_error("Executor EventLoop rejected stop fence");
          }
          fence.Detach();
          stop_fence_scheduled_ = true;
        }
      }
      auto status = owned_loop->RunOnce();
      if (!status.ok()) {
        throw std::runtime_error(status.ToString());
      }
    }
  } catch (const std::exception& error) {
    failure = std::current_exception();
    LOGE("Executor '{}' ({}) failed: {}", thread_name_,
         static_cast<const void*>(this), error.what());
  } catch (...) {
    failure = std::current_exception();
    LOGE("Executor '{}' ({}) failed with an unknown exception", thread_name_,
         static_cast<const void*>(this));
  }

  // Close admission before cancellation can resume user cleanup code. Do not
  // hold mutex_ while calling corral: cancellation may finish synchronously.
  {
    std::lock_guard lock(mutex_);
    drain_requested_ = true;
    stop_requested_.store(true, std::memory_order_release);
  }
  run_callbacks_ = false;
#if BASE_ENABLE_COROUTINES
  if (owned_spawn_scope) {
    owned_spawn_scope->Close();
    while (!owned_spawn_scope->closed()) {
      try {
        auto status = owned_loop->RunOnce();
        if (!status.ok()) {
          throw std::runtime_error(status.ToString());
        }
      } catch (...) {
        if (!failure) {
          failure = std::current_exception();
        }
      }
    }
    if (!failure) {
      failure = owned_spawn_scope->failure();
    }
    spawn_scope_ = nullptr;
    owned_spawn_scope.reset();
  }
#endif
  running_.store(false, std::memory_order_release);
  std::vector<std::packaged_task<void()>> cancelled;
  {
    std::lock_guard lock(mutex_);
    drain_requested_ = true;
    before_start_.swap(cancelled);
  }
  // User captures and native resources are released on the loop thread, with
  // no Executor mutex held. Their destructors may reenter lifecycle methods.
  cancelled.clear();
  if (owned_loop) {
    owned_loop->StopAcceptingTasks();
  }
  {
    std::lock_guard lock(mutex_);
    loop_ = nullptr;
  }
  owned_loop.reset();
  LOGI("Executor '{}' ({}) EventLoop exited: failed={}", thread_name_,
       static_cast<const void*>(this), static_cast<bool>(failure));
  {
    std::lock_guard lock(mutex_);
    owner_ = {};
    failure_ = failure;
    if (!ready_) {
      startup_failure_ = failure;
      ready_ = true;
    }
    finished_ = true;
    changed_.notify_all();
  }
  return failure;
}

void Executor::Stop() {
  {
    std::lock_guard lock(mutex_);
    if (drain_requested_ || shutdown_requested_ || finished_) {
      return;
    }
    drain_requested_ = true;
    stop_requested_.store(true, std::memory_order_release);
    if (loop_) {
      loop_->WakeUp();
    }
  }
  LOGI("Executor '{}' ({}) Stop requested: drain ordinary work", thread_name_,
       static_cast<const void*>(this));
}

void Executor::Shutdown() {
  std::vector<std::packaged_task<void()>> cancelled;
  {
    std::lock_guard lock(mutex_);
    if (shutdown_requested_ || finished_) {
      return;
    }
    shutdown_requested_ = true;
    stop_requested_.store(true, std::memory_order_release);
    if (!started_) {
      before_start_.swap(cancelled);
    }
    if (loop_) {
      loop_->WakeUp();
    }
  }
  LOGI("Executor '{}' ({}) Shutdown requested: exit after current turn",
       thread_name_, static_cast<const void*>(this));
}

void Executor::Join() {
  LOGI("Executor '{}' ({}) Join requested", thread_name_,
       static_cast<const void*>(this));
  std::exception_ptr failure;
  {
    std::unique_lock lock(mutex_);
    if (!started_) {
      return;
    }
    if (owner_ == std::this_thread::get_id()) {
      throw std::logic_error("Executor cannot join its own loop thread");
    }
    changed_.wait(lock, [this] { return finished_; });
    failure = failure_;
  }
  if (worker_.joinable()) {
    worker_.join();
    LOGI("Executor '{}' ({}) worker joined", thread_name_,
         static_cast<const void*>(this));
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
}

EventLoop& Executor::event_loop() {
  // CurrentExecutorGuard proves this is the owner. Only Run writes loop_,
  // so this thread can read it directly; foreign/nested access uses the lock.
  if (Current() == this && loop_) {
    return *loop_;
  }
  std::lock_guard lock(mutex_);
  if (!loop_ || owner_ != std::this_thread::get_id()) {
    throw std::logic_error(
        "Executor EventLoop access requires its owner thread");
  }
  return *loop_;
}

bool Executor::IsCurrent() const {
  auto* current = Current();
  if (!current) {
    return false;
  }
  if (current == this) {
    return loop_ != nullptr;
  }
  std::lock_guard lock(mutex_);
  return loop_ && owner_ == std::this_thread::get_id();
}

}  // namespace base
