#ifndef BASE_COROUTINE_NETWORK_MONITOR_AWAITER_H_
#define BASE_COROUTINE_NETWORK_MONITOR_AWAITER_H_

#include "base/coroutine/socket_awaiter.h"
#include "base/network/network_monitor.h"

namespace base::coro {

class NetworkChangeAwaiter : public SocketAwaiter<StatusOr<NetworkSnapshot>> {
 public:
  explicit NetworkChangeAwaiter(NetworkMonitor& monitor) : monitor_(monitor) {}
  NetworkChangeAwaiter(NetworkChangeAwaiter&&) noexcept = default;
  bool await_suspend(corral::Handle continuation);
  std::true_type await_cancel(corral::Handle) noexcept;

 private:
  NetworkMonitor& monitor_;
};

class NetworkMonitorCloseAwaiter : public SocketAwaiter<Status> {
 public:
  explicit NetworkMonitorCloseAwaiter(NetworkMonitor& monitor)
      : monitor_(monitor) {}
  NetworkMonitorCloseAwaiter(NetworkMonitorCloseAwaiter&&) noexcept = default;
  bool await_suspend(corral::Handle continuation);
  bool await_early_cancel() noexcept { return false; }
  bool await_cancel(corral::Handle) noexcept { return false; }
  bool await_must_resume() const noexcept { return !result_.ok(); }

 private:
  NetworkMonitor& monitor_;
  bool registering_ = true;
  bool completed_inline_ = false;
};

}  // namespace base::coro
#endif
