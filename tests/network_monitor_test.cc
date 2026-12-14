#include "base/network/network_monitor.h"
#include <cstdlib>
#include <iostream>
#include "base/clock.h"
#include "base/executor.h"
#include "base/timer.h"
#define CHECK(x)                                   \
  do {                                             \
    if (!(x)) {                                    \
      std::cerr << __LINE__ << ": " << #x << '\n'; \
      std::abort();                                \
    }                                              \
  } while (false)

namespace base::internal {
struct NetworkMonitorTestAccess {
  static auto Open(Executor& executor,
                   std::function<StatusOr<NetworkSnapshot>()> reader) {
    return NetworkMonitor::Create(executor, {TimeDelta::FromMilliseconds(10)},
                                  std::move(reader));
  }
};
}  // namespace base::internal

namespace {
void RetryStartAndDestroyInCallback() {
  using namespace base;
  Executor executor;
  int reads = 0;
  bool returned = false;
  bool closed = false;
  executor.Run([&] {
    auto opened = internal::NetworkMonitorTestAccess::Open(
        executor, [&]() -> StatusOr<NetworkSnapshot> {
          if (++reads == 1) {
            return UnavailableError("initial read");
          }
          return NetworkSnapshot{};
        });
    CHECK(opened.ok());
    auto monitor = std::move(*opened);
    CHECK(IsUnavailable(monitor->Start([](auto) { CHECK(false); })));
    CHECK(!monitor->snapshot().ok());
    CHECK(monitor
              ->WaitClosed([&](Status status) {
                CHECK(status.ok() && returned && !closed);
                closed = true;
              })
              .ok());
    auto status = monitor->Start([&, value = std::make_unique<int>(42)](
                                     StatusOr<NetworkSnapshot> sample) {
      CHECK(sample.ok() && sample->generation == 1);
      monitor.reset();
      CHECK(*value == 42 && !closed);
      returned = true;
    });
    CHECK(status.ok() && closed && reads == 2);
    executor.Stop();
  });
}
}  // namespace

int main() {
  using namespace base;
  RetryStartAndDestroyInCallback();
  auto real = GetNetworkSnapshot();
  CHECK(real.ok());
  CHECK(!real->interfaces.empty());
  CHECK(real->generation == 0);
  Executor executor;
  CHECK(!NetworkMonitor::Open(executor).ok());
  int reads = 0, events = 0, closed = 0;
  NetworkSnapshot retained;
  std::unique_ptr<NetworkMonitor> monitor;
  executor.Run([&] {
    CHECK(!NetworkMonitor::Open(executor, {TimeDelta::Zero()}).ok());
    auto failure = internal::NetworkMonitorTestAccess::Open(
        executor, []() -> StatusOr<NetworkSnapshot> {
          return UnavailableError("initial read");
        });
    CHECK(failure.ok());
    CHECK(!(*failure)->Start([](auto) { CHECK(false); }).ok());
    (*failure)->Close();
    failure = FailedPreconditionError("release on owner");
    auto opened = internal::NetworkMonitorTestAccess::Open(
        executor, [&]() -> StatusOr<NetworkSnapshot> {
          ++reads;
          if (reads == 4) {
            return UnavailableError("sample failed");
          }
          NetworkSnapshot value;
          value.interfaces.push_back(
              {1, reads < 3 ? "old" : "new", true, 1500, {}});
          return value;
        });
    CHECK(opened.ok());
    monitor = std::move(*opened);
    CHECK(monitor
              ->WaitClosed([&](Status status) {
                CHECK(status.ok());
                ++closed;
              })
              .ok());
    CHECK(monitor
              ->Start([&](StatusOr<NetworkSnapshot> sample) {
                CHECK(executor.IsCurrent());
                ++events;
                if (events == 1) {
                  CHECK(sample.ok() && sample->generation == 1);
                  retained = *sample;
                } else if (events == 2) {
                  CHECK(reads == 3 &&
                        sample->generation == 2);  // equal sample was coalesced
                  CHECK(retained.interfaces[0].name == "old");
                } else if (events == 3) {
                  CHECK(!sample.ok());
                  CHECK(!monitor->snapshot().ok());
                } else {
                  CHECK(events == 4 && sample->generation ==
                                           3);  // recovery invalidates caches
                  monitor->Close();
                  CHECK(closed ==
                        0);  // waiters cannot finish inside the active callback
                  CHECK(monitor
                            ->WaitClosed([&](Status status) {
                              CHECK(status.ok() && closed == 1);
                              ++closed;
                              monitor.reset();  // safe deletion in completion
                              executor.Stop();
                            })
                            .ok());
                }
              })
              .ok());
    CHECK(!monitor->Start([](auto) {}).ok());
    CHECK(monitor->snapshot()->generation == 1);
  });
  CHECK(reads == 5 && events == 4 && closed == 2 && !monitor);
  CHECK(retained.interfaces[0].name == "old");

  Executor stopped;
  int stopped_reads = 0, stopped_events = 0;
  std::unique_ptr<Timer> stop_timer;
  stopped.Run([&] {
    auto handle = internal::NetworkMonitorTestAccess::Open(
        stopped, [&]() -> StatusOr<NetworkSnapshot> {
          ++stopped_reads;
          return NetworkSnapshot{};
        });
    CHECK(handle.ok());
    CHECK((*handle)->Start([&](auto) { ++stopped_events; }).ok());
    (*handle)->Close();
    bool complete = false;
    CHECK((*handle)
              ->WaitClosed([&](Status s) {
                CHECK(s.ok());
                complete = true;
              })
              .ok());
    CHECK(complete);
    auto timer = stopped.event_loop().CreateTimer([&] {
      CHECK(stopped_reads == 1 && stopped_events == 1);
      stopped.Stop();
    });
    CHECK(timer.ok());
    stop_timer = std::move(*timer);
    CHECK(stop_timer
              ->SetDeadline(stopped.event_loop().clock().Now() +
                            TimeDelta::FromMilliseconds(45))
              .ok());
  });

  Executor worker;
  worker.Start();
  worker.Invoke([&] {
    auto handle = NetworkMonitor::Open(worker);
    CHECK(handle.ok());
    CHECK((*handle)->Start([](auto) { throw 1; }).ok());
    bool complete = false;
    CHECK((*handle)
              ->WaitClosed([&](Status status) {
                CHECK(IsInternal(status));
                complete = true;
              })
              .ok());
    CHECK(complete);
  });
  worker.Stop();
  worker.Join();
}
