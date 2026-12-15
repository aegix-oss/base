#include "base/tests/resume_test_support.h"

#include <iterator>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using base::Executor;
using base::coro::Task;
using Mode = base::CoroutineResumeMode;
using Peer = base::coro::SpawnScopeTestPeer;
using Scope = base::coro::SpawnScope;
constexpr auto fifo = Mode::kCorralFifo;
constexpr auto chained = Mode::kBaseChained;

template <class T>
concept PublicBind = requires(T& ex, base::coro::detail::ResumePolicy& policy) {
  ex.bindResumePolicy(policy);
};
static_assert(!PublicBind<corral::Executor>);
static_assert(!std::is_constructible_v<Scope, base::EventLoop&, Mode>);
static_assert(!std::is_move_constructible_v<Scope>);

Task<int> Deep(int n) {
  if (n == 0) co_return 0;
  auto value = co_await Deep(n - 1);
  co_return value + 1;
}

Task<uint64_t> Immediate(uint64_t value, bool fail = false) {
  if (fail) throw value;
  co_return value;
}

#if defined(__linux__) && !defined(__ANDROID__)
// Destroy a task created on another thread after the worker's caches retire.
void CheckFrameLifetime() {
  std::thread worker([task = Immediate(42)]() mutable {
    thread_local Task<uint64_t> pending = std::move(task);
    REQUIRE(pending.valid());
    for (int i = 0; i < 8; ++i) {
      auto small = Deep(i);
      auto other = Immediate(i);
      REQUIRE(small.valid() && other.valid());
    }
  });
  worker.join();
}
#endif

Task<uint64_t> Suspended(Executor& executor) {
  co_await executor.Yield();
  co_return 0xabcdef0123456789ULL;
}

#if defined(_MSC_VER) && defined(_M_X64) && !defined(__clang__)
// A direct child can run a nested loop before returning a move-only value.
// That loop must not enter another direct child on this thread.
Task<std::unique_ptr<int>> NestedChild(Executor& outer) {
  Executor inner("", chained);
  int result = 0;
  inner.Run([&]() -> Task<void> {
    REQUIRE(Executor::Current() == &inner);
    result = co_await Deep(128);
    inner.Stop();
  });
  REQUIRE(Executor::Current() == &outer);
  co_return std::make_unique<int>(result);
}
#endif

Task<int> QueueBeforeReturning(corral::Executor& queue, int& order) {
  std::vector<uintptr_t> stack;
  corral::collectAsyncStackTrace(std::back_inserter(stack));
  REQUIRE(stack.size() >= 2);
  queue.schedule([&order]() noexcept { order = 1; });
  co_return 7;
}

std::string trace;
Task<void> Parent() {
  trace += 'P';
  auto value = co_await Deep(16);
  REQUIRE(value == 16);
  trace += 'R';
}

struct Scenario {
  Scope& a;
  Scope& b;
  base::EventLoop& loop;
  corral::UnsafeNursery& nursery = Peer::Nursery(a);
  corral::Executor* ex = nursery.executor();

  void Start() {
    nursery.start(Parent);
    REQUIRE(Peer::Pending(a) == Peer::Bound(a));
  }

  void Check(const char* expected) {
    REQUIRE(trace == expected);
    REQUIRE(nursery.empty() && !Peer::Pending(a));
    trace.clear();
  }

  void Run() {
    // The outer executor remembers a request to run this short-lived
    // nursery in a capture queue. Destruction must revoke that request in
    // the same queue, even if the nursery has already drained its own work.
    ex->runSoon([this]() noexcept {
      ex->capture([this] {
        corral::Executor transient(loop, nullptr);
        transient.runSoon([]() noexcept { trace += 'T'; });
        transient.drain();
      });
    });
    Check("T");
    ex->runSoon([this]() noexcept {
      Start();
      trace += '1';
      Peer::Nursery(b).executor()->drain();
      trace += '2';
      ex->schedule([]() noexcept { trace += 'Q'; });
    });
    Check("12PQR");
    ex->runSoon([this]() noexcept {
      Start();
      try {
        ex->capture([this] {
          ex->schedule([this]() noexcept {
            trace += 'T';
            ex->schedule([]() noexcept { trace += 'Q'; });
          });
          throw 7;
        });
      } catch (int error) {
        REQUIRE(error == 7);
        trace += 'X';
      }
      REQUIRE(Peer::Pending(a) == Peer::Bound(a));
      ex->drain();
      trace += 'Y';
    });
    Check("TXPQRY");
    ex->runSoon([this]() noexcept {
      Start();
      ex->capture([this] {
        Peer::Nursery(b).start(Parent);
        Peer::Nursery(b).executor()->drain();
        b.Close();
        REQUIRE(b.closed());
      });
      trace += 'X';
    });
    Check("PRXPR");
    Peer::CheckProgress(a);
    ex->runSoon([this]() noexcept {
      Start();
      Peer::Fail(a);
      REQUIRE(Peer::Pending(a) == Peer::Bound(a));
      ex->drain();
      trace += 'X';
      nursery.start(Parent);
      REQUIRE(!Peer::Pending(a));
    });
    Check("PRXPR");
    ex->runSoon([this]() noexcept {
      nursery.start(Parent);
      REQUIRE(!Peer::Pending(a));
    });
    Check("PR");
    REQUIRE(a.failure());
    a.Close();
    REQUIRE(a.closed());
  }
};

struct CancelReady {
  corral::Event event;
  bool block;
  Scope& scope;
  Task<int> Child() {
    trace += 'C';
    co_await event;
    trace += 'D';
    if (block) co_await corral::suspendForever;
    co_return 7;
  }
  Task<void> Wait() {
    trace += 'P';
    auto value = co_await Child();
    REQUIRE(value == 7);
    trace += 'V';
    co_await corral::suspendForever;
    REQUIRE(false);
  }
  void Run() {
    auto& n = Peer::Nursery(scope);
    n.start(&CancelReady::Wait, this);
    REQUIRE(trace == "PC");
    n.executor()->runSoon([this]() noexcept {
      event.trigger();
      REQUIRE(Peer::Pending(scope) == Peer::Bound(scope));
      scope.Close();
      REQUIRE(Peer::Pending(scope) == Peer::Bound(scope));
      trace += 'R';
    });
    REQUIRE(scope.closed() && scope.empty() && !Peer::Pending(scope));
    REQUIRE(trace == (block ? "PCRD" : "PCRDV"));
    trace.clear();
  }
};

struct Twice {
  bool await_ready() const noexcept { return false; }
  void await_suspend(corral::Handle h) const noexcept {
    h.resume();
    h.resume();
  }
  void await_resume() const noexcept {}
};

void CheckRun(Mode mode, bool wfmo) {
  Executor executor("", mode);
#ifdef _WIN32
  if (wfmo) Peer::UseWfmo(executor);
#endif
  int times = 0;
  executor.Run([&]() -> Task<void> {
    REQUIRE(Peer::Bound(Peer::Scope(executor)) == (mode == chained));
#ifdef _WIN32
    REQUIRE(std::string_view(executor.event_loop().wait_mechanism())
                .starts_with(wfmo ? "WFMO" : "IOCP"));
#endif
    co_await Twice{};
    ++times;
    std::vector<uintptr_t> stack;
    corral::collectAsyncStackTrace(std::back_inserter(stack));
    REQUIRE(!stack.empty());
    auto result = co_await Deep(10000);
    REQUIRE(result == 10000);
    constexpr uint64_t high = 0xfedcba9876543210ULL;
    for (uint64_t i = 0; i < 4096; ++i) {
      auto value = co_await Immediate(high + i);
      REQUIRE(value == high + i);
    }
    try {
      (void)co_await Immediate(high, true);
      REQUIRE(false);
    } catch (uint64_t error) {
      REQUIRE(error == high);
    }
#if defined(_MSC_VER) && defined(_M_X64) && !defined(__clang__)
    auto nested = co_await NestedChild(executor);
    REQUIRE(nested && *nested == 128);
#endif
    auto later = co_await Suspended(executor);
    REQUIRE(later == 0xabcdef0123456789ULL);
    int order = 0;
    auto& queue = *Peer::Nursery(Peer::Scope(executor)).executor();
    auto queued = co_await QueueBeforeReturning(queue, order);
    REQUIRE(queued == 7 && order == 1);
    for (bool fail : {false, true}) {
      Executor inner("", mode == chained ? fifo : chained);
      try {
        inner.Run([&] {
          REQUIRE(Executor::Current() == &inner);
          REQUIRE(Peer::Bound(Peer::Scope(inner)) == (mode != chained));
          if (fail) throw 42;
          inner.Stop();
        });
        REQUIRE(!fail);
      } catch (int n) {
        REQUIRE(fail && n == 42);
      }
      REQUIRE(Executor::Current() == &executor);
    }
    co_await executor.Yield();
    executor.Stop();
  });
  REQUIRE(times == 1);
}

void CheckWorkers() {
  Executor unnamed;
  unnamed.Run([&] {
    REQUIRE(Peer::Bound(Peer::Scope(unnamed)));
    unnamed.Stop();
  });

  auto mode = fifo;
  Executor x("first", mode);
  mode = chained;
  Executor y("second", mode);
  y.Start();
  x.Start();
  Executor z("legacy");
  z.Start();
  auto check = [](Executor& ex, bool bound) {
    ex.Invoke([&] { REQUIRE(Peer::Bound(Peer::Scope(ex)) == bound); });
  };
  check(x, false);
  check(y, true);
  check(z, true);
  y.Stop();
  y.Join();
  check(x, false);
  x.Stop();
  z.Stop();
  x.Join();
  z.Join();
}
}  // namespace

int main() {
  CheckWorkers();
#if defined(__linux__) && !defined(__ANDROID__)
  CheckFrameLifetime();
#endif
  for (auto mode : {fifo, chained}) {
    CheckRun(mode, false);
#ifdef _WIN32
    CheckRun(mode, true);
#endif
    auto loop = NewLoop();
    for (auto other : {fifo, chained}) {
      auto a = Peer::Make(*loop, mode);
      auto b = Peer::Make(*loop, other);
      Scenario{*a, *b, *loop}.Run();
    }
    for (bool block : {false, true}) {
      auto scope = Peer::Make(*loop, mode);
      CancelReady{{}, block, *scope}.Run();
    }
  }
}
