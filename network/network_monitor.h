#ifndef BASE_NETWORK_NETWORK_MONITOR_H_
#define BASE_NETWORK_NETWORK_MONITOR_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/move_only_callback.h"
#include "base/network/socket_address.h"
#include "base/time_delta.h"

namespace base {
class Executor;
class Timer;
#if BASE_ENABLE_COROUTINES
namespace coro {
class NetworkChangeAwaiter;
class NetworkMonitorCloseAwaiter;
}  // namespace coro
#endif
namespace internal {
struct NetworkMonitorTestAccess;
}

struct NetworkAddress {
  IpAddress address;
  uint32_t scope_id = 0;
  uint8_t prefix_length = 0;
  friend bool operator==(const NetworkAddress&,
                         const NetworkAddress&) = default;
};

struct NetworkInterface {
  uint32_t index = 0;
  std::string name;
  bool up = false;
  uint32_t mtu = 0;
  std::vector<NetworkAddress> addresses;
  // Windows may assign a different IPv6 interface index; POSIX uses index.
  uint32_t ipv6_index = 0;
  friend bool operator==(const NetworkInterface&,
                         const NetworkInterface&) = default;
};

struct NetworkRoute {
  uint32_t interface_index = 0;
  NetworkAddress destination;
  IpAddress gateway;
  uint32_t metric = 0;
  friend bool operator==(const NetworkRoute&, const NetworkRoute&) = default;
};

// Owning, normalized values. generation is assigned by NetworkMonitor, starting
// at 1; a standalone GetNetworkSnapshot returns generation 0. Only interfaces,
// addresses and the OS main unicast routing view are observed, not policy
// rules, DNS, VPN credentials, connectivity or NAT reachability.
struct NetworkSnapshot {
  uint64_t generation = 0;
  std::vector<NetworkInterface> interfaces;
  std::vector<NetworkRoute> routes;
  bool ipv4_routes_available = false;
  bool ipv6_routes_available = false;
  bool SameNetwork(const NetworkSnapshot& other) const;
};

// Synchronous local system enumeration; does not perform network probes. A
// missing/denied route view is advertised by the availability flags. Failed
// interface enumeration returns an error, never a fabricated empty network.
StatusOr<NetworkSnapshot> GetNetworkSnapshot();

struct NetworkMonitorOptions {
  TimeDelta poll_interval = TimeDelta::FromSeconds(2);
};

// Owner-Executor-thread API, including destruction. Uses bounded periodic
// snapshots on every platform (no native notifications yet). Changes between
// samples may be coalesced or missed; this is not a lossless event journal.
// Start installs the callback and delivers the initial snapshot in one owner
// operation, avoiding a separate initial-read/subscribe gap. All callbacks are
// synchronous on that owner; keep them short. Snapshot storage is owned.
class NetworkMonitor final {
 public:
  using Callback = MoveOnlyCallback<StatusOr<NetworkSnapshot>>;
  using CloseCallback = MoveOnlyCallback<Status>;
  static StatusOr<std::unique_ptr<NetworkMonitor>> Open(
      Executor& executor,
      NetworkMonitorOptions options = {});
  ~NetworkMonitor();
  NetworkMonitor(const NetworkMonitor&) = delete;
  NetworkMonitor& operator=(const NetworkMonitor&) = delete;

  // Single start; initial read/registration errors are returned, with no
  // callback. Later read failures are reported through the callback; sampling
  // continues. A throwing callback stops monitoring and is reported by
  // WaitClosed.
  Status Start(Callback callback);
  // Last successful observation; unavailable after a read error until recovery.
  StatusOr<NetworkSnapshot> snapshot() const;
  // Stops sampling immediately; a running callback may finish. No new snapshot
  // delivery after Close. WaitClosed may complete inline, and may destroy this
  // monitor. From a callback it waits until that callback has unwound.
  void Close();
  Status WaitClosed(CloseCallback completion);

#if BASE_ENABLE_COROUTINES
  // First wait starts sampling and returns the initial snapshot. Subsequent
  // waits consume changes/errors; between waits only the latest result is kept.
  // Mutually exclusive with Start; at most one outstanding wait. Cancelling a
  // wait unregisters it but leaves sampling active. Close completes a pending
  // wait with Cancelled. The monitor and Executor must outlive all awaiters.
  coro::NetworkChangeAwaiter async_wait_change();
  // Close and drain delivery, including during coroutine cancellation.
  coro::NetworkMonitorCloseAwaiter async_close();
#endif

 private:
  friend struct internal::NetworkMonitorTestAccess;
  using Reader = std::function<StatusOr<NetworkSnapshot>()>;

  enum class Mode { kIdle, kCallback, kCoroutine, kClosed };

  // A callback can destroy the monitor. The active operation keeps Core alive
  // until delivery and any deferred close completions have finished.
  struct Core : std::enable_shared_from_this<Core> {
    Core(Executor& executor, NetworkMonitorOptions options, Reader reader);
    ~Core();

    Status StartSampling(Mode requested_mode);
    Status SchedulePoll();
    void Poll();
    void Deliver(StatusOr<NetworkSnapshot> result);
    void Fail(Status error);
    void Close();
    void FinishClose();

    Executor& executor;
    const TimeDelta poll_interval;
    Reader reader;
    std::unique_ptr<Timer> poll_timer;
    NetworkSnapshot current;
    bool had_read_error = false;

    Mode mode = Mode::kIdle;
    Callback callback;
    bool dispatching = false;
    std::vector<CloseCallback> close_waiters;
    Status final_status;

#if BASE_ENABLE_COROUTINES
    Status StartCoroutineSampling();
    void ScheduleChange();
    void ResumeChange();

    // Keep only the latest result between waits. Cancelling a wait leaves it
    // available for the next waiter.
    Callback change_waiter;
    std::optional<StatusOr<NetworkSnapshot>> pending_change;
    std::unique_ptr<Timer> notification_timer;
#endif
  };

  static StatusOr<std::unique_ptr<NetworkMonitor>>
  Create(Executor& executor, NetworkMonitorOptions options, Reader reader);
  explicit NetworkMonitor(std::shared_ptr<Core> core);
  std::shared_ptr<Core> GetCore() const;

#if BASE_ENABLE_COROUTINES
  friend class coro::NetworkChangeAwaiter;
  Status BeginWait(Callback completion);
  void CancelWait();
#endif

  std::shared_ptr<Core> core_;
};
}  // namespace base
#if BASE_ENABLE_COROUTINES
#include "base/coroutine/network_monitor_awaiter.h"
#endif
#endif
