# corral integration

`base::Executor` owns the EventLoop and thread. corral owns coroutine frames,
child task relationships, cancellation propagation and combiners. Build-time
patches apply to a private copy of the headers. The checkout stays unchanged.

## Build

`BASE_ENABLE_COROUTINES` defaults to `ON`. `../cmake/corral.cmake` uses
FetchContent to fetch `https://github.com/hudson-trading/corral.git`, pinned to
`e9ece78359266efa79fb83a4947cf648f4779fb8`, into `corral/`. The downloaded tree
is ignored by Git; its MIT license is in `corral/COPYING`.

The upstream test/example projects are not configured. No Asio, Catch2 or
other upstream example dependency is downloaded. An offline checkout can be
selected with `FETCHCONTENT_SOURCE_DIR_BASE_CORRAL`.

When `BASE_ENABLE_COROUTINES=OFF`, CMake neither fetches corral nor compiles
the coroutine sources, and neither Executor nor Timer declares coroutine APIs.
The public target supplies the feature macro as 1 or 0. Do not change it
independently in an application: it also affects Executor's class layout.

## Patches

With coroutines enabled, CMake requires Git even for offline builds.
[corral.cmake](../cmake/corral.cmake) selects the numbered
[patches](../cmake/patches/corral) in order. Clang and AppleClang use
`0001-corral_clang.patch` except in MSVC mode. MSVC uses
`0002-corral_msvc.patch`. All compilers use `0003-corral_frame_cache.patch`.
Android armeabi-v7a and macOS arm64 with AppleClang also use
`0004-corral_executor.patch`. It keeps callbacks queued in FIFO order,
skips a redundant call while the executor is running, and marks queue
growth as unlikely.
On Android armeabi-v7a, `0005-corral_android_executor_result.patch` also
keeps the executor pointer load inside `await_resume()` so Clang reads
it before reusing the awaiter's storage for another coroutine local.
All coroutine builds then apply `0006-corral_resume_policy.patch` and publish
[resume_policy.h](resume_policy.h) as `corral/detail/ResumePolicy.h`.
Rebuild the library and all consumers together when upgrading. The layout of
both executors changes. Do not mix generated headers from different builds.

CMake works on temporary copies of the selected headers in the build
directory. It skips each patch that passes `git apply --reverse --check`.
If a remaining patch fails, configuration stops before publishing any headers.
The upstream checkout stays unchanged.

After applying the patches, CMake publishes the headers under `corral-frames/`
and copies [frame_cache.h](frame_cache.h) to `corral/detail/FrameCache.h`.
It removes the temporary inputs during configuration. Keep `corral-frames/`
for incremental builds and targets that include the public coroutine headers.

## Choosing how tasks resume

```cpp
using Mode = base::CoroutineResumeMode;
base::Executor ordinary("control");  // Chained when coroutine support is on.
base::Executor queued("queued", Mode::kCorralFifo);
base::Executor network("network", Mode::kBaseChained);
```

With coroutine support enabled, both the no-argument and name-only constructors
select `kBaseChained`. Pass `kCorralFifo` explicitly to use the original ready
queue without a policy. With coroutine support disabled, both constructors
default to FIFO and explicit chaining throws `std::invalid_argument`.
The mode is fixed at construction, including before Start/Run and during shutdown.

On the loop thread, after Bind and before opening admission, SpawnScope binds
its own optional policy to its nursery. Binding failure aborts startup.
Only the outer main drain can accept a ready promise into an empty slot with
an empty FIFO. A pending slot precedes subsequent queued callbacks. A nested
main drain can consume it, while a capture drain only consumes its temporary
queue. Other submissions retain the original runSoon path. Cross-executor
wakeups remember the queue that actually received them, including captures.
The policy borrows each frame until consumption, clears the slot before
resuming, and outlives nursery teardown. A root failure stops new offers
without dropping the pending step or changing the executor's mode.

To return to FIFO, construct a new executor with `kCorralFifo`, direct new work
to it and close the old executor using its original lifecycle contract.

## APIs

Include `base/coroutine/coroutine.h` for the public `base::coro` names.
These are the original corral types/functions, without wrapper tasks or runtime
overhead. A consumer may add `namespace coro = base::coro;` in its own `.cc`;
the library does not install a global namespace alias. EventLoop traits and
other integration internals still use corral directly.

`Executor::Current()` returns the Executor driving the calling thread, or
`nullptr` outside an Executor run. It is also available without coroutine
support. Roots, awaited children, nursery children and ordinary callbacks can
use it without passing an Executor reference through every function:

```cpp
base::coro::Task<void> Work() {
  auto& executor = co_await base::this_coro::executor;
  co_await executor.WaitFor(base::TimeDelta::FromMilliseconds(100));
  co_await executor.Yield();
}
// Submit Work with executor.Spawn(Work).
```

With coroutine support enabled, `base::this_coro::executor` (declared in
`base/coroutine/this_coro.h`, also included by `base/executor.h`) queries
`Executor::Current()` and returns an `Executor&` without scheduling work.
It throws `std::logic_error` if no Executor is driving the calling thread.
`Executor::IsCurrent()` checks whether that Executor owns the calling thread.

The pointer is borrowed and thread-local. It remains available during shutdown
cleanup. A nested current-thread Executor temporarily replaces it and restores
the outer value on exit, including exception paths. It does not propagate to
unrelated threads and does not extend the Executor's lifetime.
The reference returned by `co_await base::this_coro::executor` has the same
lifetime and thread restrictions.

* `Spawn(function, args...)` posts a root into the Executor's nursery. Like
  `Post`, it requires successful `Start()` or an active `Run`, and supports
  move-only state and concurrent producers. Stop producers and complete their
  submission calls before stopping the Executor. Submission never invokes the
  task inline. The callable must
  produce a void corral awaitable; value-returning tasks are awaited inside it.
  Arguments are decayed and owned, unless explicitly wrapped in `std::ref`.
* `WaitFor(TimeDelta)` starts its duration when awaited. Nonpositive durations
  become 500 microseconds. Infinite durations remain pending until cancelled.
* `WaitUntil(Timestamp)` uses the owning EventLoop's monotonic clock domain.
  Past deadlines wait for 500 microseconds; Zero is invalid, and Infinite is cancellable.
  At suspension, a finite deadline is converted to a remaining delay for
  `PostDelayedTask`; its subsequent clock sample can shift delivery slightly
  later than the original deadline.
* `Yield()` posts a continuation to a later EventLoop turn, allowing I/O and
  other work to run. It does not just spin corral's ready queue.

DelayedAwaiter and yield objects must be constructed and awaited on the owning Executor
thread, and cannot outlive the loop. Their callbacks never access the awaiter
after resuming it, since resumption may destroy its coroutine frame.
`DelayedAwaiter` directly holds the `ScopedDelayedTask` returned by
`PostDelayedTask`, which cancels the continuation when the wait is
cancelled or destroyed. All waits use the timer heap; nonpositive delays are
normalized to 500 microseconds. `Yield` keeps a concrete `ScopedTask`
and does not incur this delay.

## Task groups

Include `base/coroutine/coroutine.h` to use `base::coro::RunTaskGroup`.
The body and its children run on the current coroutine thread. For example,
start a background task and cancel it when a separate event arrives.

```cpp
namespace coro = base::coro;

coro::Task<void> RunUntilReady(base::Executor& executor, coro::Event& ready) {
  co_await coro::RunTaskGroup([&](coro::TaskGroup& group) -> coro::Task<void> {
    group.Spawn(BackgroundWork, std::ref(executor));
    co_await ready;
    group.Cancel();
  });
}
```

Returning normally from the body waits for all children. If all children
finish first, the body still waits for `ready`. `Cancel()` requests cancellation
of the entire group, including the body, so call it as the last step of the
body. Parent cancellation also cancels the group. An uncaught exception
cancels the remaining work and propagates to the caller after cleanup.

The group and body callable live until the last task exits. A child can
outlive the body's local variables. Keep borrowed data in the outer coroutine
or capture it by value in the body callable. Never retain the group beyond
`RunTaskGroup`. Only spawn, signal events or cancel on the owning thread.

The native corral APIs, including `CORRAL_WITH_NURSERY` and `TaskStarted`,
remain available for tasks that need a startup handshake.

## Coroutine Timer

`EventLoop::CreateTimer(callback)` creates a callback-only Timer;
`EventLoop::CreateTimer()` creates a coroutine-only Timer. Each instance keeps
its mode for life. The no-argument overload and `Timer::async_wait()` are
available only with `BASE_ENABLE_COROUTINES=1`.

```cpp
base::coro::Task<base::Status> Tick(base::Executor& executor) {
  auto& loop = executor.event_loop();
  auto created = loop.CreateTimer();
  if (!created.ok()) co_return created.status();
  auto timer = std::move(*created);
  auto status = timer->SetDeadline(
      loop.clock().Now() + base::TimeDelta::FromMilliseconds(100));
  if (!status.ok()) co_return status;
  co_return co_await timer->async_wait();
}
```

Only one coroutine may wait on a Timer at a time, on its EventLoop thread.
`SetDeadline` moves the current wait earlier or later without completing it.
Past deadlines dispatch later; infinity suspends expiry until rearmed or
cancelled. Invalid deadlines leave the existing schedule unchanged.

Expiry returns OK. External `Cancel()` or Timer destruction completes an active
wait with Cancelled in a later dispatch phase, never inside Cancel/destruction.
An expiry or cancellation before registration is retained and consumed once.
An unset/already-consumed Timer, callback-mode Timer, or second concurrent wait
returns FailedPrecondition. Re-arm explicitly before waiting again.

Corral cancellation removes the wait and its pending schedule synchronously,
without a later resumption. If an old wait has already completed and the Timer
has been rearmed, cancelling the old wait preserves the new schedule/result.
The shared `TimerContext` survives Timer destruction, but never keeps the loop
alive: every active wait must finish or be cancelled before loop destruction.

Coroutine mode reuses the Timer's native scheduling node. A second reusable
notification node defers cancellation delivery and remains usable after the
loop stops accepting ordinary tasks; it does not schedule a second timeout.
Both nodes are reused across waits and hold only weak context references.

## Ownership and cancellation

`SpawnScope` encapsulates one `corral::UnsafeNursery` as the boundary to existing
callback code. Root wrappers catch exceptions and save the first failure for
Executor's existing `Join`/`Run` reporting path. Cancellation itself is
not an exception in corral: it propagates through the task tree and destroys
locals; use RAII for synchronous cleanup.

`Stop` closes external admission, drains accepted ordinary callbacks through
the existing fence and waits until the nursery is empty. Thus accepted roots
may continue waiting on timers or yielding after Stop.

`Shutdown` begins nursery cancellation after the current EventLoop turn and
uses `UnsafeNursery::asyncClose` to observe completion. It keeps the loop alive
until cancellation finishes. An owner-thread gate on Executor submissions
discards pending Post/Invoke/Spawn callbacks during this drain; raw EventLoop
I/O completions remain usable. A discarded Invoke still reports broken_promise.
No extra callable wrapper or capture allocation is added to Post's running path.

The scope is destroyed only after it has closed, before the EventLoop. A task
that refuses cancellation can delay shutdown indefinitely. Custom awaiters must
implement corral's cancellation protocol correctly, retain native I/O storage
until cancellation is confirmed, and arrange to deliver confirmations on the
owner thread. Avoid using Executor::Post for those internal confirmations once
admission is closed; use the still-live EventLoop on its documented terms.

Only EventLoop identity is adapted; `corral::run(EventLoop&, ...)` is not
provided. Executor already drives that loop, so a second/nested driver would
violate EventLoop's ownership contract.

## Validation

`base_executor_resume_mode` runs with coroutine support on and off.
`base_coroutine_resume_policy` checks FIFO, cancellation after readiness,
capture, nested drains, isolation, retirement and the Windows backends.
The existing coroutine, timer, cleanup and coroutine socket cases run in
both modes. CTest's `stress` label selects the three 60-second smoke tests.
For a separate lifecycle or long-running job, run the built test directly.

```text
base_coroutine_resume_stress_test --mode=mixed --scenario=shutdown --iterations=1000
base_coroutine_resume_stress_test --mode=mixed --scenario=soak --seconds=7200 --seed=314159 --producers=8
```

The base I/O and extra benchmarks accept `--resume-mode=corral_fifo` or
`--resume-mode=base_chained` alongside the original positional arguments.
The I/O runner forwards this option only to base. For the four-way
`await_task` diagnostic, point `resume_compare.py` at two Release binary
directories. The baseline must contain the pre-change base and single-runner
Boost executables. Both candidate modes use the same executable.

```text
python benchmarks/io_compare/resume_compare.py --baseline OLD_BIN --candidate NEW_BIN --out paired.jsonl
```

`tests/coroutine_test.cc` covers task results and capture lifetime, timer
deadlines, yielding, combiners, nursery startup/join, same-batch timer
cancellation, delayed cancellation confirmations, root exceptions, concurrent
producers followed by Stop, and rejection before startup. `executor_test.cc`
also checks at compile time that all four APIs are present only in enabled
builds, and retains the existing Post/Invoke/lifecycle regression tests.
`coroutine_timer_test.cc` additionally covers mode exclusivity, rearming while
waiting, single-consumer completion, cancellation, destruction, admission stop,
same-batch invalidation, and retaining a newly armed timer after an old wait is
cancelled. The disabled build checks both coroutine Timer APIs are absent.
