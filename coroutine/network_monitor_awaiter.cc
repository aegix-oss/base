#include "base/coroutine/network_monitor_awaiter.h"

namespace base::coro {

bool NetworkChangeAwaiter::await_suspend(corral::Handle continuation) {
  auto admitted = monitor_.BeginWait([this](StatusOr<NetworkSnapshot> result) {
    Complete(std::move(result));
  });
  if (!admitted.ok()) {
    result_ = std::move(admitted);
    return false;
  }
  Register(continuation);
  return true;
}

std::true_type NetworkChangeAwaiter::await_cancel(corral::Handle) noexcept {
  monitor_.CancelWait();
  Cancelled();
  return {};
}

bool NetworkMonitorCloseAwaiter::await_suspend(corral::Handle continuation) {
  // WaitClosed can complete inline, unlike socket close completion. Do not
  // resume a continuation until registration and Close have both returned.
  auto admitted = monitor_.WaitClosed([this](Status result) {
    if (registering_) {
      result_ = std::move(result);
      completed_inline_ = true;
    } else {
      Complete(std::move(result));
    }
  });
  if (!admitted.ok()) {
    result_ = std::move(admitted);
    return false;
  }
  monitor_.Close();
  if (completed_inline_) {
    return false;
  }
  Register(continuation);
  registering_ = false;
  return true;
}

}  // namespace base::coro
