#include "base/executor.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "base/check.h"
#include "base/logging.h"
#include "base/thread_utils.h"

namespace base {
namespace {
std::string DefaultThreadName() {
#if defined(_WIN32)
  const auto pid = _getpid();
#else
  const auto pid = getpid();
#endif
  return "worker_" + std::to_string(pid);
}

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
    : Executor(std::move(thread_name),
               BASE_ENABLE_COROUTINES ? CoroutineResumeMode::kBaseChained
                                      : CoroutineResumeMode::kCorralFifo) {}

Executor::Executor(std::string thread_name, CoroutineResumeMode mode)
    : thread_name_(thread_name.empty() ? DefaultThreadName()
                                       : std::move(thread_name))
#if BASE_ENABLE_COROUTINES
      ,
      resume_mode_(mode)
#endif
{
  if (mode != CoroutineResumeMode::kCorralFifo &&
      mode != CoroutineResumeMode::kBaseChained) {
    throw std::invalid_argument("invalid coroutine resume mode");
  }
#if !BASE_ENABLE_COROUTINES
  if (mode == CoroutineResumeMode::kBaseChained) {
    throw std::invalid_argument("base was built without coroutines");
  }
#endif
  auto created = CreateEventLoop();
  if (!created.ok()) {
    throw std::runtime_error(created.status().ToString());
  }
  loop_ = std::move(*created);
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

void Executor::Start() {
  LOGI("Executor '{}' ({}) Start requested", thread_name_,
       static_cast<const void*>(this));
  std::unique_lock lock(mutex_);
  if (started_ || stop_requested_.load(std::memory_order_acquire)) {
    throw std::logic_error("Executor cannot be started again");
  }
  started_ = true;
  try {
    worker_ = std::thread([this] { (void)Drive(); });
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
}

void Executor::RunCurrent(void (*entry)(void*), void* context) {
  LOGI("Executor '{}' ({}) Run requested", thread_name_,
       static_cast<const void*>(this));
  {
    std::lock_guard lock(mutex_);
    if (started_ || stop_requested_.load(std::memory_order_acquire)) {
      throw std::logic_error("Executor cannot be started again");
    }
    started_ = true;
  }
  if (auto failure = Drive(entry, context)) {
    std::rethrow_exception(failure);
  }
}

std::exception_ptr Executor::Drive(void (*entry)(void*), void* context) {
  CurrentExecutorGuard current(current_, this);
  {
    std::lock_guard lock(mutex_);
    owner_ = std::this_thread::get_id();
  }
  auto* owned_loop = loop_.get();
#if BASE_ENABLE_COROUTINES
  std::unique_ptr<coro::SpawnScope> owned_spawn_scope;
#endif
  std::exception_ptr failure;
  try {
    try {
      SetThreadName(thread_name_.c_str());
    } catch (...) {
      LOGW("Executor '{}' ({}) could not set its thread name", thread_name_,
           static_cast<const void*>(this));
    }
    auto bound = owned_loop->Bind();
    if (!bound.ok()) {
      throw std::runtime_error(bound.ToString());
    }
#if BASE_ENABLE_COROUTINES
    owned_spawn_scope.reset(new coro::SpawnScope(*owned_loop, resume_mode_));
    spawn_scope_ = owned_spawn_scope.get();
    LOGI("Executor '{}' ({}) coroutine resume mode={}, bound={}", thread_name_,
         static_cast<const void*>(this),
         resume_mode_ == CoroutineResumeMode::kBaseChained ? "base_chained"
                                                           : "corral_fifo",
         spawn_scope_->resume_policy_.has_value());
#endif
    if (entry) {
      auto task = owned_loop->PostTask([entry, context] { entry(context); });
      if (!task.IsValid()) {
        throw std::logic_error("Executor EventLoop rejected Run entry");
      }
      task.Detach();
    }
    {
      std::lock_guard lock(mutex_);
      running_.store(!stop_requested_.load(std::memory_order_acquire),
                     std::memory_order_release);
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
          // The caller stopped producers and completed their submissions before
          // Stop. Owner posts from the preceding turn are complete too, so all
          // accepted ordinary tasks precede this fence.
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
    running_.store(false, std::memory_order_release);
    drain_requested_ = true;
    // Prevent later lifecycle calls from waking resources during Close. The
    // mutex also waits for any earlier lifecycle wake call to finish.
    shutdown_requested_ = true;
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
  // User captures and native resources are released on the loop thread, with
  // no Executor mutex held. Their destructors may reenter lifecycle methods.
  try {
    auto closed = owned_loop->Close();
    if (!closed.ok() && !failure) {
      failure = std::make_exception_ptr(std::runtime_error(closed.ToString()));
    }
  } catch (...) {
    if (!failure) {
      failure = std::current_exception();
    }
  }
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
    running_.store(false, std::memory_order_release);
    stop_requested_.store(true, std::memory_order_release);
    if (loop_->IsBound()) {
      loop_->WakeUp();
    }
  }
  LOGI("Executor '{}' ({}) Stop requested: drain ordinary work", thread_name_,
       static_cast<const void*>(this));
}

void Executor::Shutdown() {
  {
    std::lock_guard lock(mutex_);
    if (shutdown_requested_ || finished_) {
      return;
    }
    shutdown_requested_ = true;
    running_.store(false, std::memory_order_release);
    stop_requested_.store(true, std::memory_order_release);
    if (loop_->IsBound()) {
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
  // The pointer is stable, but access still requires the bound owner (including
  // cleanup before Close finishes). Construction alone does not grant access.
  if (!loop_->IsOnLoopThread()) {
    throw std::logic_error(
        "Executor EventLoop access requires its owner thread");
  }
  return *loop_;
}

bool Executor::IsCurrent() const {
  // Ordinary external callers need no further checks. A nested Executor may
  // temporarily replace Current(), so compare the stable loop ownership too.
  return Current() && loop_->IsOnLoopThread();
}

}  // namespace base
