#include "base/executor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <future>
#include <thread>
#include <vector>

#include "base/tests/executor_test_support.h"
#include "base/tests/test_support.h"
#include "base/thread_utils.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;
struct CoroutineApiAwaiter {
  bool await_ready() const noexcept;
  void await_suspend(std::coroutine_handle<>);
  void await_resume();
};
struct CoroutineApiFactory {
  CoroutineApiAwaiter operator()() const;
};
template <class E>
concept HasCoroutineApi = requires(E& ex) {
  ex.Spawn(CoroutineApiFactory{});
  ex.WaitFor(base::TimeDelta::Zero());
  ex.WaitUntil(base::Timestamp::Infinite());
  (ex.Yield)();
};
static_assert(HasCoroutineApi<base::Executor> == bool(BASE_ENABLE_COROUTINES));
template <class L, class T>
concept HasCoroutineTimerApi = requires(L& loop, T& timer) {
  loop.CreateTimer();
  timer.async_wait();
};
static_assert(HasCoroutineTimerApi<base::EventLoop, base::Timer> ==
              bool(BASE_ENABLE_COROUTINES));

template <class T>
T Await(std::future<T>& future) {
  REQUIRE(future.wait_for(5s) == std::future_status::ready);
  return future.get();
}
template <class F>
void LogicError(F&& function) {
  try {
    function();
    REQUIRE(false);
  } catch (const std::logic_error&) {
  }
}
void CheckName() {
#if defined(_WIN32)
  using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  const auto module = GetModuleHandleW(L"KernelBase.dll");
  const auto get = module ? reinterpret_cast<GetDescription>(
                                GetProcAddress(module, "GetThreadDescription"))
                          : nullptr;
  if (get) {
    PWSTR name = nullptr;
    REQUIRE(SUCCEEDED(get(GetCurrentThread(), &name)));
    REQUIRE(std::wstring_view(name) == L"base-executor");
    LocalFree(name);
  }
#elif defined(__linux__) || defined(__APPLE__)
  char name[64]{};
  REQUIRE(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0);
  REQUIRE(std::string_view(name) == "base-executor");
#endif
}
struct Counts {
  int copies = 0, moves = 0, calls = 0;
};
struct alignas(64) Callback {
  Counts* counts;
  std::array<char, 256> payload{};
  explicit Callback(Counts& c) : counts(&c) {}
  Callback(const Callback& other) : counts(other.counts) { ++counts->copies; }
  Callback(Callback&& other) noexcept : counts(other.counts) {
    ++counts->moves;
  }
  void operator()() & {
    REQUIRE(reinterpret_cast<uintptr_t>(this) % alignof(Callback) == 0);
    ++counts->calls;
  }
};

struct PostCallback : Callback {
  using Callback::Callback;
  void operator()() && { Callback::operator()(); }
};
template <class F>
concept CanPost = requires(base::Executor& executor, F&& f) {
  executor.Post(std::forward<F>(f));
};
static_assert(CanPost<PostCallback>);
static_assert(!CanPost<Callback>);  // EventLoop requires rvalue invocation.

void CurrentThread() {
  base::Executor executor("base-executor");
  const auto caller = std::this_thread::get_id();
  bool ran = false, native_ran = false;
  int owned_value = 0;
  Counts count;
  executor.Run([&] {
    executor.Post(
        [p = std::make_unique<int>(7), &owned_value] { owned_value = *p; });
    executor.Post(PostCallback(count));
    REQUIRE(count.moves == 1 && count.copies == 0 && count.calls == 0);
    executor.Post([&] {
      REQUIRE(std::this_thread::get_id() == caller && executor.IsCurrent());
      REQUIRE(base::Executor::Current() == &executor);
      REQUIRE(executor.event_loop().IsOnLoopThread());
      CheckName();
      Callback inline_callback(count);
      executor.Invoke(inline_callback);
      REQUIRE(count.moves == 1 && count.copies == 0);
      REQUIRE(executor.Invoke([] { return 42; }) == 42);
      const auto mutable_callback = [n = 10]() mutable { return ++n; };
      REQUIRE(executor.Invoke(mutable_callback) == 11);
      LogicError([&] { executor.Join(); });
      executor.event_loop().PostTask([&] { native_ran = true; }).Detach();
      executor.Stop();
      DebugSubmissionRejected([&] { executor.Invoke([] {}); });
      ran = true;
    });
  });
  REQUIRE(base::Executor::Current() == nullptr);
  REQUIRE(ran && native_ran && count.calls == 2 && owned_value == 7);
  REQUIRE(!executor.IsCurrent());
  executor.Join();
  LogicError([&] { executor.Start(); });
  DebugSubmissionRejected([&] { executor.Post([] {}); });
  LogicError([&] { (void)executor.event_loop(); });
}

void WorkerThread() {
  base::Executor executor("base-executor");
  Counts rejected;
  DebugSubmissionRejected([&] { executor.Invoke(Callback(rejected)); });
  REQUIRE(rejected.moves == 0 && rejected.copies == 0 && rejected.calls == 0);
  DebugSubmissionRejected([&] { executor.Invoke([] {}); });
  LogicError([&] { (void)executor.event_loop(); });
  std::promise<std::thread::id> identity;
  auto identity_result = identity.get_future();
  Counts before, after;
  executor.Start();
  executor.Post(PostCallback(before));
  executor.Post([&] {
    CheckName();
    REQUIRE(base::Executor::Current() == &executor);
    identity.set_value(std::this_thread::get_id());
  });
  const auto owner = Await(identity_result);
  REQUIRE(base::Executor::Current() == nullptr);
  REQUIRE(owner != std::this_thread::get_id() && !executor.IsCurrent());
  REQUIRE(before.calls == 1 && before.moves == 1 && before.copies == 0);
  int owned_value = 0;
  executor.Post(
      [p = std::make_unique<int>(11), &owned_value] { owned_value = *p; });
  executor.Post(PostCallback(after));
  auto value =
      executor.Invoke([p = std::make_unique<int>(17), owner]() mutable {
        REQUIRE(std::this_thread::get_id() == owner);
        return std::move(p);
      });
  REQUIRE(*value == 17 && owned_value == 11 && after.moves == 1 &&
          after.copies == 0 && after.calls == 1);
  Counts invoked_rvalue, invoked_lvalue;
  executor.Invoke(Callback(invoked_rvalue));
  REQUIRE(invoked_rvalue.calls == 1 && invoked_rvalue.moves == 0 &&
          invoked_rvalue.copies == 0);
  Callback lvalue(invoked_lvalue);
  executor.Invoke(lvalue);
  REQUIRE(invoked_lvalue.calls == 1 && invoked_lvalue.moves == 0 &&
          invoked_lvalue.copies == 0);
  std::atomic<bool> invoke_capture_destroyed_on_caller{false};
  const auto caller = std::this_thread::get_id();
  auto capture = std::shared_ptr<int>(new int(1), [&](int* p) {
    invoke_capture_destroyed_on_caller = std::this_thread::get_id() == caller;
    delete p;
  });
  executor.Invoke([capture = std::move(capture)] {});
  REQUIRE(
      invoke_capture_destroyed_on_caller);  // Invoke only borrows its input.
  int borrowed = 9;
  REQUIRE(&executor.Invoke([&]() -> int& { return borrowed; }) == &borrowed);
  try {
    executor.Invoke([] { throw std::runtime_error("invoke"); });
    REQUIRE(false);
  } catch (const std::runtime_error& e) {
    REQUIRE(std::string_view(e.what()) == "invoke");
  }
  REQUIRE(executor.Invoke([] { return 23; }) == 23);
  auto stateful = [n = 0]() mutable { return ++n; };
  REQUIRE(executor.Invoke(stateful) == 1);
  REQUIRE(executor.Invoke(stateful) ==
          2);  // Invoke borrows the original object.
  std::weak_ptr<int> delayed_capture;
  bool delayed_ran = false;
  executor.Invoke([&] {
    auto capture = std::make_shared<int>(1);
    delayed_capture = capture;
    executor.event_loop()
        .PostDelayedTask([capture, &delayed_ran] { delayed_ran = true; },
                         base::TimeDelta::FromHours(1))
        .Detach();
  });
  executor.Stop();
  executor.Stop();
  executor.Join();
  executor.Join();
  REQUIRE(!delayed_ran && delayed_capture.expired());
  DebugSubmissionRejected([&] { executor.Invoke([] {}); });
  DebugSubmissionRejected([&] { executor.Invoke(Callback(rejected)); });
  REQUIRE(rejected.moves == 0 && rejected.copies == 0 && rejected.calls == 0);
}

void DirectEventLoopOrder() {
  for (bool current : {true, false}) {
    base::Executor executor;
    std::vector<int> order;
    DebugSubmissionRejected(
        [&] { executor.Invoke([&] { order.push_back(0); }); });
    auto entry = [&] {
      executor.Post([&] { order.push_back(1); });
      executor.Post([&] {
        order.push_back(2);
        executor.Post([&] { order.push_back(3); });
        executor.event_loop().PostTask([&] { order.push_back(4); }).Detach();
        executor.Post([&] { order.push_back(5); });
        executor.Stop();
      });
    };
    if (current) {
      executor.Run(entry);
    } else {
      RunOnWorker(executor, entry);
    }
    executor.Join();
    REQUIRE((order == std::vector<int>{1, 2, 3, 4, 5}));
  }
}

void DrainConcurrentProducers() {
  base::Executor executor;
  std::promise<void> entered, release;
  auto ready = entered.get_future();
  auto gate = release.get_future().share();
  executor.Start();
  executor.Post([&] {
    entered.set_value();
    gate.wait();
  });
  Await(ready);
  std::atomic<int> accepted{0}, executed{0};
  std::vector<std::thread> producers;
  for (int t = 0; t < 4; ++t) {
    producers.emplace_back([&] {
      for (int i = 0; i < 1000; ++i) {
        executor.Post([&] { ++executed; });
        ++accepted;
      }
    });
  }
  for (auto& producer : producers) {
    producer.join();
  }
  REQUIRE(accepted == 4000);
  executor.Stop();
  DebugSubmissionRejected([&] { executor.Post([] {}); });
  DebugSubmissionRejected([&] { executor.Invoke([] {}); });
  release.set_value();
  executor.Join();
  REQUIRE(executed == accepted);
}

struct OwnerDestruction {
  std::thread::id owner;
  std::atomic<bool>* correct;
  ~OwnerDestruction() { *correct = std::this_thread::get_id() == owner; }
};
void ImmediateShutdown() {
  base::Executor executor;
  std::promise<std::thread::id> entered;
  std::promise<void> release;
  auto ready = entered.get_future();
  auto gate = release.get_future().share();
  executor.Start();
  executor.Post([&] {
    entered.set_value(std::this_thread::get_id());
    gate.wait();
  });
  const auto owner = Await(ready);
  std::atomic<bool> destroyed_on_owner{false};
  std::atomic<int> executed{0};
  auto captured = std::make_shared<OwnerDestruction>();
  captured->owner = owner;
  captured->correct = &destroyed_on_owner;
  executor.Post([captured, &executed] { ++executed; });
  captured.reset();
  for (int i = 0; i < 20000; ++i) {
    executor.Post([&] { ++executed; });
  }
  executor.Shutdown();
  executor.Shutdown();
  DebugSubmissionRejected([&] { executor.Post([] {}); });
  DebugSubmissionRejected([&] { executor.Invoke([] {}); });
  release.set_value();
  executor.Join();
  REQUIRE(executed == 0 && destroyed_on_owner);
}

void LifecycleAndErrors() {
  {
    base::Executor executor;
#ifndef NDEBUG
    std::function<void()> empty;
    try {
      executor.Post(empty);
      REQUIRE(false);
    } catch (const std::invalid_argument&) {
    }
    try {
      executor.Post(nullptr);
      REQUIRE(false);
    } catch (const std::invalid_argument&) {
    }
#endif
    int ran = 0;
    DebugSubmissionRejected([&] { executor.Post([&] { ++ran; }); });
    executor.Stop();
    LogicError([&] { executor.Start(); });
    LogicError([&] { executor.Run([] {}); });
    REQUIRE(ran == 0);
  }
  {
    base::Executor executor;
    auto owned = std::make_shared<int>(1);
    std::weak_ptr<int> weak = owned;
    DebugSubmissionRejected([&] { executor.Post([owned] {}); });
    owned.reset();
    executor.Shutdown();
    REQUIRE(weak.expired());
    LogicError([&] { executor.Start(); });
  }
  for (bool current : {true, false}) {
    base::Executor executor;
    try {
      if (current) {
        executor.Run([&] {
          executor.Post([] { throw std::runtime_error("post failure"); });
        });
      } else {
        RunOnWorker(executor, [] { throw std::runtime_error("post failure"); });
      }
      executor.Join();
      REQUIRE(false);
    } catch (const std::runtime_error& e) {
      REQUIRE(std::string_view(e.what()) == "post failure");
    }
    REQUIRE(base::Executor::Current() == nullptr);
  }
  {
    base::Executor executor;
    RunOnWorker(executor,
                [] { throw std::runtime_error("running post failure"); });
    try {
      executor.Join();
      REQUIRE(false);
    } catch (const std::runtime_error& e) {
      REQUIRE(std::string_view(e.what()) == "running post failure");
    }
  }
  for (int i = 0; i < 30; ++i) {
    base::Executor executor;
    executor.Start();
    if (i % 2) {
      executor.Stop();
      executor.Join();
    }
  }
}
void ShutdownFinishesCurrentTurn() {
  base::Executor executor;
  std::vector<int> order;
  executor.Run([&] {
    executor.Post([&] {
      order.push_back(1);
      executor.Post([&] { order.push_back(3); });  // A later EventLoop turn.
      executor.Shutdown();
    });
    executor.Post(
        [&] { order.push_back(2); });  // Already in the current snapshot.
  });
  REQUIRE((order == std::vector<int>{1, 2}));
}
void CurrentExecutorLookup() {
  REQUIRE(base::Executor::Current() == nullptr);
  base::Executor outer;
  outer.Run([&] {
    REQUIRE(base::Executor::Current() == &outer);
    for (bool fail : {false, true}) {
      base::Executor inner;
      try {
        inner.Run([&] {
          REQUIRE(base::Executor::Current() == &inner);
          REQUIRE(inner.IsCurrent() && outer.IsCurrent());
          REQUIRE(inner.event_loop().IsOnLoopThread());
          REQUIRE(outer.event_loop().IsOnLoopThread());
          if (fail) {
            throw std::runtime_error("nested failure");
          }
          inner.Stop();
        });
        REQUIRE(!fail);
      } catch (const std::runtime_error& error) {
        REQUIRE(fail && std::string_view(error.what()) == "nested failure");
      }
      REQUIRE(base::Executor::Current() == &outer);
    }
    outer.Stop();
  });
  REQUIRE(base::Executor::Current() == nullptr);

  base::Executor first, second;
  first.Start();
  second.Start();
  REQUIRE(first.Invoke([] { return base::Executor::Current(); }) == &first);
  REQUIRE(second.Invoke([] { return base::Executor::Current(); }) == &second);
  first.Invoke([&] {
    REQUIRE(first.IsCurrent() && !second.IsCurrent());
    LogicError([&] { (void)second.event_loop(); });
  });
  REQUIRE(base::Executor::Current() == nullptr);
  first.Stop();
  second.Stop();
  first.Join();
  second.Join();

  for (bool current_thread : {true, false}) {
    base::Executor executor;
    bool cleaned = false;
    auto entry = [&] {
      auto capture = std::shared_ptr<int>(new int(0), [&](int* value) {
        REQUIRE(base::Executor::Current() == &executor);
        cleaned = true;
        delete value;
      });
      executor.event_loop()
          .PostDelayedTask([capture = std::move(capture)] {},
                           base::TimeDelta::Infinite())
          .Detach();
      executor.Stop();
    };
    if (current_thread) {
      executor.Run(entry);
    } else {
      RunOnWorker(executor, entry);
    }
    executor.Join();
    REQUIRE(cleaned && base::Executor::Current() == nullptr);
  }
}

void IdleControlRequests() {
  for (bool shutdown : {false, true}) {
    for (int i = 0; i != 8; ++i) {
      base::Executor executor;
      executor.Start();
      // Exercise both a request racing the first turn and an idle loop wake.
      executor.Invoke([] {});
      if (shutdown) {
        executor.Shutdown();
      } else {
        executor.Stop();
      }
      executor.Join();
      REQUIRE(!executor.IsCurrent());
    }
  }
}

void RunEntry() {
  base::Executor executor;
  Counts rejected;
  DebugSubmissionRejected([&] { executor.Post(PostCallback(rejected)); });
  REQUIRE(rejected.moves == 0 && rejected.calls == 0);
  const auto caller = std::this_thread::get_id();
  bool ran = false, posted = false;
  executor.Run([&, value = std::make_unique<int>(42)] {
    REQUIRE(std::this_thread::get_id() == caller);
    REQUIRE(executor.IsCurrent() && executor.event_loop().IsBound());
    // The entry is executed inside RunOnce, after initialization, not by Run
    // before the event loop starts dispatching.
    REQUIRE(!executor.event_loop().RunOnce(base::TimeDelta::Zero()).ok());
    REQUIRE(*value == 42);
    executor.Post([&] { posted = true; });
    REQUIRE(!posted);
    ran = true;
    executor.Stop();
  });
  REQUIRE(ran && posted);
  LogicError([&] { executor.Run([] {}); });
}

void ExecutorNames() {
#if defined(_WIN32)
  const auto pid = GetCurrentProcessId();
#else
  const auto pid = getpid();
#endif
  const auto expected = "worker_" + std::to_string(pid);
  REQUIRE(base::Executor().thread_name() == expected);
  REQUIRE(base::Executor("").thread_name() == expected);
  REQUIRE(base::Executor("custom").thread_name() == "custom");
}

int main() {
  ExecutorNames();
  RunEntry();
  IdleControlRequests();
  CurrentExecutorLookup();
  CurrentThread();
  WorkerThread();
  DirectEventLoopOrder();
  DrainConcurrentProducers();
  ImmediateShutdown();
  LifecycleAndErrors();
  ShutdownFinishesCurrentTurn();
}
