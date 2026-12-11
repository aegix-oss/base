#include "base/coroutine/timer_awaiter.h"

#include <utility>

#include "base/check.h"
#include "base/task_scheduler.h"

namespace base {
namespace coro {

TimerAwaiter::TimerAwaiter(TimerAwaiter&& other) noexcept
    : context_(std::move(other.context_)),
      result_(std::move(other.result_)),
      completed_(other.completed_) {
  BASE_CHECK(!other.registered_);
}

std::true_type TimerAwaiter::await_early_cancel() noexcept {
  if (registered_) {
    context_->Release(*this, true);
  }
  return {};
}

std::true_type TimerAwaiter::await_cancel(corral::Handle) noexcept {
  return await_early_cancel();
}

namespace detail {

std::shared_ptr<TimerContext> TimerContext::Create(
    internal::TaskScheduler& scheduler) {
  auto context = std::make_shared<TimerContext>();
  const std::weak_ptr<TimerContext> weak = context;
  context->task_ = scheduler.MakeTimer([weak] {
    if (auto context = weak.lock()) {
      context->Complete(OkStatus(), false);
    }
  });
  context->notification_ = scheduler.MakeTimer([weak] {
    if (auto context = weak.lock()) {
      // Resumption may queue another notification for this same Timer.
      context->notification_pending_ = false;
      context->Resume();
    }
  });
  return context;
}

TimerContext::~TimerContext() {
  BASE_CHECK(!waiter_);
  if (auto* owner = scheduler()) {
    owner->Cancel(*task_);
    if (notification_) {
      owner->Cancel(*notification_);
    }
  }
}

internal::TaskScheduler* TimerContext::scheduler() const {
  if (!task_) {
    return nullptr;
  }
  return task_->lifetime->scheduler.load(std::memory_order_acquire);
}

void TimerContext::OnSet() {
  phase_ = Phase::kPending;
  result_ = OkStatus();
}

void TimerContext::Cancel() {
  if (auto* owner = scheduler()) {
    owner->Cancel(*task_);
  }
  if (phase_ == Phase::kPending) {
    Complete(CancelledError("timer cancelled"), true);
  }
}

void TimerContext::Close() {
  closed_ = true;
  Cancel();
}

bool TimerContext::Prepare(TimerAwaiter& waiter) {
  auto* owner = scheduler();
  if (!owner) {
    waiter.result_ = FailedPreconditionError("event loop destroyed");
    return true;
  }
  owner->CheckOwner();
  if (closed_) {
    waiter.result_ = CancelledError("timer destroyed");
    return true;
  }
  if (waiter_) {
    waiter.result_ = FailedPreconditionError("timer already has a waiter");
    return true;
  }
  if (phase_ == Phase::kUnset) {
    waiter.result_ = FailedPreconditionError("timer has no pending wait");
    return true;
  }
  if (phase_ == Phase::kCompleted) {
    waiter.result_ = std::move(result_);
    waiter.completed_ = true;
    phase_ = Phase::kUnset;
    return true;
  }
  waiter_ = &waiter;
  waiter.registered_ = true;
  return false;
}

void TimerContext::Release(TimerAwaiter& waiter, bool cancel) {
  BASE_CHECK(waiter_ == &waiter);
  auto* owner = scheduler();
  BASE_CHECK(owner);  // The loop must outlive an active coroutine wait.
  owner->CheckOwner();
  waiter_ = nullptr;
  waiter.registered_ = false;
  waiter.continuation_ = {};
  if (notification_pending_) {
    notification_pending_ = false;
    owner->Cancel(*notification_);
  }
  // A completed old wait must not cancel a newly armed timer generation.
  if (cancel && !waiter.completed_) {
    owner->Cancel(*task_);
    phase_ = Phase::kUnset;
  }
}

void TimerContext::Complete(Status result, bool defer) {
  if (phase_ != Phase::kPending) {
    return;
  }
  if (!waiter_ || waiter_->completed_) {
    phase_ = Phase::kCompleted;
    result_ = std::move(result);
    return;
  }
  // Deliver directly to the active wait; only retain results when no wait
  // can consume them yet.
  waiter_->result_ = std::move(result);
  waiter_->completed_ = true;
  phase_ = Phase::kUnset;
  if (defer) {
    auto* owner = scheduler();
    BASE_CHECK(owner);
    // A past deadline and a fresh sequence defer delivery to a later dispatch
    // phase. Unlike PostTask, an existing reusable node survives admission
    // stop.
    owner->SetDeadline(notification_, Timestamp::FromMicroseconds(1));
    notification_pending_ = true;
  } else {
    Resume();
  }
}

void TimerContext::Resume() {
  if (!waiter_ || !waiter_->completed_) {
    return;
  }
  const auto continuation = std::exchange(waiter_->continuation_, {});
  // Resumption can destroy both the Timer and awaiter. The scheduler callback
  // keeps TimerContext alive; never access the waiter after this point.
  if (continuation) {
    continuation.resume();
  }
}
}  // namespace detail
}  // namespace coro
}  // namespace base
