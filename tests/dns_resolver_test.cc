#include "base/network/dns_resolver.h"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>

#include "base/executor.h"
#include "base/tests/test_support.h"

namespace base {
class DnsResolverTestPeer {
 public:
  static auto Open(Executor& executor,
                   size_t limit,
                   DnsResolver::Result (*lookup)(const std::string&,
                                                 uint16_t,
                                                 int)) {
    return DnsResolver::OpenWithLookup(executor, limit, lookup);
  }
};
}  // namespace base

namespace {
using base::DnsResolver;
using namespace std::chrono_literals;

void CheckOk(const base::Status& status) {
  if (!status.ok()) {
    std::cerr << status << '\n';
    REQUIRE(status.ok());
  }
}

template <class T>
void CheckOk(const base::StatusOr<T>& result) {
  CheckOk(result.status());
}

base::SocketAddress Address(const char* text,
                            uint16_t port = 443,
                            uint32_t scope = 0) {
  base::IpAddress ip;
  REQUIRE(ip.FromString(text));
  return {ip, port, scope};
}

template <class T>
void Ready(std::future<T>& future) {
  REQUIRE(future.wait_for(5s) == std::future_status::ready);
  future.get();
}

void NativeCallbacks() {
  base::Executor executor;
  std::unique_ptr<DnsResolver> resolver;
  int completed = 0;
  bool submitted = false;
  std::vector<base::SocketAddress> retained;
  executor.Run([&] {
    REQUIRE(base::IsInvalidArgument(DnsResolver::Open(executor, 0).status()));
    auto opened = DnsResolver::Open(executor);
    REQUIRE(opened.ok());
    resolver = std::move(*opened);
    auto never = [](DnsResolver::Result) { REQUIRE(false); };
    REQUIRE(
        base::IsInvalidArgument(resolver->Resolve("", 443, never).status()));
    REQUIRE(base::IsInvalidArgument(
        resolver->Resolve(std::string("a\0b", 3), 443, never).status()));
    REQUIRE(base::IsInvalidArgument(
        resolver->Resolve("localhost", 0, never).status()));
    REQUIRE(base::IsInvalidArgument(
        resolver->Resolve("localhost", 443, never, -1).status()));
    REQUIRE(base::IsInvalidArgument(
        resolver->Resolve("localhost", 443, {}).status()));
    REQUIRE(base::IsInvalidArgument(resolver->WaitClosed({})));
    REQUIRE(!resolver->Cancel(0));

    auto done = [&] {
      REQUIRE(executor.IsCurrent() && submitted);
      if (++completed == 4) {
        CheckOk(resolver->WaitClosed([&](base::Status status) {
          CheckOk(status);
          REQUIRE(resolver->closed());
          resolver.reset();
          executor.Stop();
        }));
        resolver->Close();
      }
    };
    CheckOk(resolver->Resolve(
        "127.0.0.1", 1234,
        [&, done,
         capture = std::make_unique<int>(7)](DnsResolver::Result result) {
          REQUIRE(*capture == 7 && result.ok() && result->size() == 1);
          REQUIRE(result->front() == Address("127.0.0.1", 1234));
          retained = std::move(*result);
          done();
        },
        AF_INET));
    CheckOk(resolver->Resolve(
        "::1", 4321,
        [done](DnsResolver::Result result) {
          REQUIRE(result.ok() && result->size() == 1);
          REQUIRE(result->front() == Address("::1", 4321));
          done();
        },
        AF_INET6));
    CheckOk(
        resolver->Resolve("localhost", 80, [done](DnsResolver::Result result) {
          REQUIRE(result.ok() && !result->empty());
          for (const auto& address : *result) {
            REQUIRE(address.port() == 80);
            REQUIRE(address.host().IsIPv4() || address.host().IsIPv6());
          }
          done();
        }));
    // Numeric input with an incompatible family fails without external DNS.
    CheckOk(resolver->Resolve(
        "::1", 80,
        [done](DnsResolver::Result result) {
          REQUIRE(!result.ok());
          done();
        },
        AF_INET));
    submitted = true;
  });
  REQUIRE(completed == 4 && retained.front() == Address("127.0.0.1", 1234));
}

struct Gate {
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<int> calls{0};
  std::thread::id owner;
};
Gate* gate =
    nullptr;  // Set before starting a resolver; cleared after close/join.

DnsResolver::Result ControlledLookup(const std::string& host,
                                     uint16_t port,
                                     int family) {
  REQUIRE(std::this_thread::get_id() != gate->owner);
  ++gate->calls;
  if (host == "blocked") {
    gate->entered.set_value();
    gate->released.wait();
  }
  if (host == "missing") {
    return base::NotFoundError("test name does not exist");
  }
  if (host == "throw") {
    throw std::runtime_error("test lookup failure");
  }
  if (host == "empty") {
    return std::vector<base::SocketAddress>{};
  }
  if (family == AF_INET6) {
    return std::vector<base::SocketAddress>{Address("::1", port)};
  }
  return std::vector<base::SocketAddress>{
      Address("fe80::1", port, 3), Address("127.0.0.2", port),
      Address("fe80::1", port, 1), Address("127.0.0.1", port),
      Address("127.0.0.1", port)};
}

void CancellationAndClose(bool close_running) {
  Gate state;
  gate = &state;
  auto entered = state.entered.get_future();
  base::Executor executor;
  executor.Start();
  std::unique_ptr<DnsResolver> resolver;
  int completed = 0;
  DnsResolver::RequestId first = 0, second = 0;
  executor.Invoke([&] {
    state.owner = std::this_thread::get_id();
    auto opened =
        base::DnsResolverTestPeer::Open(executor, 3, ControlledLookup);
    REQUIRE(opened.ok());
    resolver = std::move(*opened);
    auto one =
        resolver->Resolve("blocked", 443, [&](DnsResolver::Result result) {
          REQUIRE(executor.IsCurrent() && base::IsCancelled(result.status()));
          REQUIRE(!resolver->Cancel(first));
          ++completed;
        });
    REQUIRE(one.ok());
    first = *one;
    auto two =
        resolver->Resolve("queued", 443, [&](DnsResolver::Result result) {
          REQUIRE(base::IsCancelled(result.status()));
          ++completed;
        });
    REQUIRE(two.ok());
    second = *two;
    CheckOk(resolver->Resolve("survivor", 443, [&](DnsResolver::Result result) {
      if (close_running) {
        REQUIRE(base::IsCancelled(result.status()));
      } else {
        REQUIRE(result.ok() && result->size() == 4);
        REQUIRE((*result)[0] == Address("127.0.0.1"));
        REQUIRE((*result)[1] == Address("127.0.0.2"));
        REQUIRE((*result)[2] == Address("fe80::1", 443, 1));
        REQUIRE((*result)[3] == Address("fe80::1", 443, 3));
      }
      ++completed;
      resolver->Close();
    }));
    REQUIRE(base::IsResourceExhausted(
        resolver
            ->Resolve("overflow", 443,
                      [](DnsResolver::Result) { REQUIRE(false); })
            .status()));
    CheckOk(resolver->WaitClosed([&](base::Status status) {
      CheckOk(status);
      REQUIRE(completed == 3 && resolver->closed());
      // WaitClosed on an already-closed resolver also defers delivery.
      CheckOk(resolver->WaitClosed([&](base::Status again) {
        CheckOk(again);
        resolver.reset();
        executor.Stop();
      }));
    }));
    REQUIRE(base::IsFailedPrecondition(
        resolver->WaitClosed([](base::Status) { REQUIRE(false); })));
  });
  Ready(entered);
  // This synchronous roundtrip proves DNS does not block the EventLoop.
  executor.Invoke([&] {
    REQUIRE(completed == 0);
    REQUIRE(resolver->Cancel(first) && resolver->Cancel(second));
    if (close_running) {
      resolver->Close();
      resolver->Close();
      REQUIRE(!resolver->closed());
      REQUIRE(base::IsFailedPrecondition(
          resolver
              ->Resolve("late", 443,
                        [](DnsResolver::Result) { REQUIRE(false); })
              .status()));
    }
  });
  state.release.set_value();
  executor.Join();
  REQUIRE(completed == 3 && state.calls == (close_running ? 1 : 2));
  gate = nullptr;
}

void FailuresAndReuse() {
  Gate state;
  gate = &state;
  base::Executor executor;
  std::unique_ptr<DnsResolver> resolver;
  int completed = 0;
  executor.Run([&] {
    state.owner = std::this_thread::get_id();
    auto opened =
        base::DnsResolverTestPeer::Open(executor, 1, ControlledLookup);
    REQUIRE(opened.ok());
    resolver = std::move(*opened);
    CheckOk(resolver->WaitClosed([&](base::Status status) {
      REQUIRE(base::IsInternal(status));
      resolver.reset();
      executor.Stop();
    }));
    CheckOk(resolver->Resolve("missing", 443, [&](DnsResolver::Result result) {
      REQUIRE(base::IsNotFound(result.status()));
      ++completed;
      CheckOk(resolver->Resolve("empty", 443, [&](DnsResolver::Result empty) {
        REQUIRE(base::IsNotFound(empty.status()));
        ++completed;
        CheckOk(
            resolver->Resolve("throw", 443, [&](DnsResolver::Result thrown) {
              REQUIRE(base::IsInternal(thrown.status()));
              ++completed;
              throw std::runtime_error("test callback failure");
            }));
      }));
    }));
  });
  REQUIRE(completed == 3 && state.calls == 3);
  gate = nullptr;
}

#if BASE_ENABLE_COROUTINES
namespace coro = base::coro;

void CoroutineResults() {
  base::Executor executor;
  bool finished = false;
  executor.Run([&]() -> coro::Task<void> {
    auto opened = DnsResolver::Open(executor);
    REQUIRE(opened.ok());
    auto resolver = std::move(*opened);
    co_await coro::try_([&]() -> coro::Task<void> {
      auto invalid = co_await resolver->async_resolve("", 443);
      REQUIRE(base::IsInvalidArgument(invalid.status()));
      auto pending = resolver->async_resolve("127.0.0.1", 443, AF_INET);
      auto moved = std::move(pending);
      auto [v4, v6] = co_await coro::allOf(
          std::move(moved), resolver->async_resolve("::1", 80, AF_INET6));
      REQUIRE(v4.ok() && v6.ok());
      REQUIRE(v4->front() == Address("127.0.0.1"));
      REQUIRE(v6->front() == Address("::1", 80));
      REQUIRE(executor.IsCurrent());
    }).finally([&]() -> coro::Task<void> {
      CheckOk(co_await resolver->async_close());
    });
    REQUIRE(resolver->closed());
    finished = true;
    executor.Stop();
  });
  REQUIRE(finished);
}

void CoroutineCancellation(bool shutdown) {
  Gate state;
  gate = &state;
  auto entered = state.entered.get_future();
  base::Executor executor;
  bool cleaned = false, continued = false;
  coro::Event interrupt;
  executor.Start();
  executor.Spawn([&]() -> coro::Task<void> {
    state.owner = std::this_thread::get_id();
    auto opened =
        base::DnsResolverTestPeer::Open(executor, 8, ControlledLookup);
    REQUIRE(opened.ok());
    auto resolver = std::move(*opened);
    co_await coro::try_([&]() -> coro::Task<void> {
      if (shutdown) {
        (void)co_await resolver->async_resolve("blocked", 443);
        continued = true;
      } else {
        auto result = co_await coro::anyOf(
            resolver->async_resolve("blocked", 443), interrupt.get());
        REQUIRE(!std::get<0>(result) && std::get<1>(result));
        auto next = co_await resolver->async_resolve("next", 80, AF_INET6);
        REQUIRE(next.ok() && next->front() == Address("::1", 80));
      }
    }).finally([&]() -> coro::Task<void> {
      CheckOk(co_await resolver->async_close());
      cleaned = resolver->closed();
    });
    executor.Stop();
  });
  Ready(entered);
  if (shutdown) {
    std::promise<void> submitted;
    auto ready = submitted.get_future().share();
    executor.Post([&, ready] {
      ready.get();  // The producer's Post has returned before closing starts.
      // Release DNS on the next turn, after nursery cancellation has started.
      executor.event_loop()
          .PostTask([&] { state.release.set_value(); })
          .Detach();
      executor.Shutdown();
    });
    submitted.set_value();
  } else {
    executor.Invoke([&] { interrupt.trigger(); });
    state.release.set_value();
  }
  executor.Join();
  REQUIRE(cleaned && !continued);
  REQUIRE(state.calls == (shutdown ? 1 : 2));
  gate = nullptr;
}
#endif

}  // namespace

int main() {
  NativeCallbacks();
  CancellationAndClose(false);
  CancellationAndClose(true);
  FailuresAndReuse();
#if BASE_ENABLE_COROUTINES
  CoroutineResults();
  CoroutineCancellation(false);
  CoroutineCancellation(true);
#endif
  std::cout << "DNS resolver tests passed\n";
}
