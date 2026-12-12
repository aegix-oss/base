# base

[简体中文](README.zh-CN.md)

**base** is a C++20 static library for applications that need to drive socket I/O, tasks, and timers on one thread. The application creates an `EventLoop` and calls `RunOnce()` on that same thread. Other threads can post work and wake the loop.

## Features

- Watch sockets for readiness using IOCP (default) or WFMO on Windows, epoll on Linux and Android, and kqueue on macOS.
- Use `net/udp_socket.h` and `net/tcp_socket.h` for callback or coroutine I/O on the owning Executor. TCP supports connect, accept, stream transfer and half-close; UDP supports datagrams and capability-based batching.
- Drive an EventLoop with `Executor`, either on the calling thread or on a named worker, using asynchronous `Post()` and synchronous `Invoke()`.
- Use corral tasks through `Executor::Spawn()`, `WaitFor()`, `WaitUntil()` and `Yield()`. Coroutine support is enabled by default.
- Schedule immediate or delayed work with `PostTask()` and `PostDelayedTask()`. The returned `ScopedTask` cancels pending work when destroyed. Keep it on the loop thread for cancellation, or call `Detach()` to let the task run independently of the handle.
- Schedule a reusable one-shot timer with `CreateTimer()`. Set its absolute deadline using the loop's monotonic clock, then cancel or rearm it as needed.
- Read and write binary data, including QUIC variable-length integers, with `ByteReader` and `ByteWriter`. Use `BufferPool` for reusable buffer storage.

## Build and run

Run the following commands from the root of the `base` repository. You need CMake 3.19 or later, C++20 with exceptions enabled, and a standard library providing `std::format`. `BASE_ENABLE_COROUTINES` defaults to ON: [cmake/corral.cmake](cmake/corral.cmake) fetches a pinned corral revision into `coroutine/corral/`, requiring Git and network access on initial configuration. Set `-DBASE_ENABLE_COROUTINES=OFF` to disable fetching and omit the coroutine APIs. For offline builds, set `-DFETCHCONTENT_SOURCE_DIR_BASE_CORRAL=/path/to/corral` to an existing upstream checkout. If your standard library lacks `std::format`, use `-DBASE_USE_FMT=ON` with an installed fmt CMake package. Tests, examples and microbenchmarks (`BASE_BUILD_BENCHMARKS`) are off by default.

### API notes

Socket operations and destruction belong to the EventLoop thread. Send buffers are borrowed until completion; receive results contain borrowed views. Call `Close()` and wait for `WaitClosed()`, or use `async_close()` in a coroutine `finally`, before destroying a socket. See the [TCP design and lifetime contract](docs/008-TCP实现与Socket公共层.md) and the callback/coroutine [TCP example](examples/tcp_example.cc) and [UDP example](examples/udp_example.cc).

Common options, capabilities and buffer types live in `net/socket_types.h`. Include `coroutine/coroutine.h` for `base::coro`, optionally shortened with `namespace coro = base::coro;` in a consumer's `.cc`. Separate client/server programs, TCP message framing and measured performance are described in the [socket refactoring notes](docs/011-Socket公共层与示例重构.md).

Public results use `base::Status` / `base::StatusOr<T>`; include `base/status.h` / `base/statusor.h`. `StatusOr::value()` throws `std::logic_error` on error; invalid `*` / `->` always terminates.

Pass callbacks directly to the forwarding-reference APIs. Tasks invoke their stored callable as an rvalue; reusable timers and execution hooks invoke it as an lvalue. Rvalues move into the concrete node once; copyable lvalues copy once. Move-only captures are supported without an intermediate erased callable allocation.

Logging uses `base/logging.h`. Install an application-owned `base::Logger` with `base::SetLogger()` before starting workers, or leave it unset to disable logs. Registration must not race logging. `LOGT/D/I/W/E`, per-call-site rate limits and once-only messages honor the sink filter; failed checks and fatal errors terminate even without a sink. See [the example sink](examples/console_logger.h).

The five socket registries use `base::flat_hash_map<Key, T, Hash, Eq, Allocator>`. It supports general copyable keys, movable values, transparent lookup, copying, allocator propagation, node extraction/merge, and access/insertion/erasure/capacity interfaces. Its defaults use standard-library hashing with transparent string lookup. Growth and tombstone cleanup invalidate references and iterators. See the [container notes](FLAT_HASH_MAP.md) for contracts and limitations.

### Windows (PowerShell, Visual Studio 2022)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
.\build\examples\Release\base_event_loop_example.exe 100
```

### Linux or macOS (single-configuration generator)

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/examples/base_event_loop_example 100
```

The last command runs the [UDP loopback example](examples/event_loop_example.cc). Each of the 100 rounds sends 16 packets while running delayed work and a timer. A successful run reports `packets_echoed=1600`, `delayed=100`, and `timer=100`, followed by timing statistics.

## Use base in an application

Place the library checkout in a directory named `base/` alongside your application's `CMakeLists.txt` and `main.cc`. The target `base::base` supplies the include path for `base/...` headers and links the required dependencies.

**CMakeLists.txt**

```cmake
cmake_minimum_required(VERSION 3.19)
project(hello_base LANGUAGES CXX)

add_subdirectory(base)
add_executable(hello main.cc)
target_link_libraries(hello
  PRIVATE
    base::base
)
```

**main.cc**

```cpp
#include <iostream>
#include "base/event_loop.h"

int main() {
  auto result = base::CreateEventLoop();
  if (!result.ok()) {
    std::cerr << result.status() << '\n';
    return 1;
  }
  auto& loop = **result;
  bool done = false;
  auto task = loop.PostDelayedTask([&done] {
    std::cout << "hello from base\n";
    done = true;
  }, base::TimeDelta::FromMilliseconds(10));

  while (!done) {
    auto status = loop.RunOnce();
    if (!status.ok()) {
      std::cerr << status << '\n';
      return 1;
    }
  }
}
```

The example keeps `task` alive while the loop waits. After the delay, the callback prints `hello from base` and sets the flag that ends the loop. Both the callback and the loop condition run on the creating thread.

Build from the application directory:

```sh
cmake -S . -B build-app -DCMAKE_BUILD_TYPE=Release
cmake --build build-app --config Release --target hello
```

Run `./build-app/hello` with a single-configuration generator or `.\build-app\Release\hello.exe` with Visual Studio.

## Run with Executor

```cpp
#include "base/executor.h"

int main() {
  base::Executor worker("io-worker");
  worker.Start(false);  // Returns after the worker's EventLoop is initialized.
  worker.Post([] { /* asynchronous work */ });
  const int result = worker.Invoke([] { return 42; });
  worker.Stop();  // Close admission and drain accepted ordinary work.
  worker.Join();

  base::Executor current("main-loop");
  current.Post([&] { current.Stop(); });  // Posting before Start is supported.
  current.Start(true);  // Blocks on this thread until the loop exits.
  return result == 42 ? 0 : 1;
}
```

Each Executor runs once. Its EventLoop is created and destroyed on the thread that runs it. `event_loop()` is available only on that thread, for example inside `Post` or `Invoke`; use it there to register sockets or timers. Use Executor's lifecycle methods to stop the driver.

`Post` uses a temporary queue only before EventLoop initialization. Startup submits that queue in order; all subsequent work forwards directly to `EventLoop::PostTask`, without an additional Executor node or queue. Only pre-start work needs extra storage (`unique_ptr` plus `packaged_task`). `Invoke` checks an atomic running flag before allocating a task/future, rejects an inactive loop with `std::logic_error`, and rechecks admission under the submission lock.

`Stop()` rejects new submissions, drains accepted ordinary work, and waits for coroutine roots and their children (including coroutine timers). Ordinary delayed work is not guaranteed to execute. `Shutdown()` rejects new submissions and cancels the nursery after the current EventLoop turn: callbacks already in its snapshot may finish, and Executor work left for later turns is discarded. Necessary EventLoop completions continue until the nursery closes. Cancellation is cooperative; an uncancellable operation can delay exit indefinitely. Neither method interrupts a running callback. `Join()` waits for completion; it does not request stopping and cannot be called from a callback. The destructor requests `Shutdown()` and joins; call `Stop()` then `Join()` explicitly when draining is required.

`Post` stores a callable once (one move for rvalues, one copy for lvalues), supports move-only captures, and invokes it as an rvalue, matching EventLoop. Adapt objects that only implement `operator() &` at the call site. `Invoke` synchronously borrows its callback: directly callable objects are neither moved nor copied, and mutable state changes affect the original object. A const object requiring a mutable call uses a local decayed copy. On the loop thread it executes inline; elsewhere `packaged_task` and `future` carry the result or exception. The original callable remains owned by the caller, including its eventual destruction. A cancelled invocation reports `std::future_error` with `broken_promise`. An uncaught `Post` exception stops the loop and propagates through `Join()` or `Start(true)` after cleanup. Submissions after closing throw `std::logic_error`.

Serialize `Start`, `Join` and destruction externally. `Post`, `Invoke`, `Stop` and `Shutdown` support concurrent callers while the Executor remains alive. Stop producers before destruction, and never destroy the Executor from its own callback. Thread names are best effort; `Start(true)` changes the caller's name and does not restore it.

Executor uses the existing logging sink: Info records construction, destruction, joining, start requests, loop readiness/exit and the first Stop/Shutdown request; Error records loop failures. Messages include the thread name and Executor address. Install a logger before starting work to receive them.

## Coroutine APIs

Linking `base::base` propagates `BASE_ENABLE_COROUTINES=1` or `0`; all consumers must use the same configuration. Only enabled builds declare `Spawn`, `WaitFor`, `WaitUntil`, and `Yield`. `Spawn` accepts a callable producing a void corral awaitable and owns the callable/arguments until completion. Use `co_await` on `corral::Task<T>` inside the root to obtain results. Waits and yields are owner-thread-only. A root exception cancels the other roots and is rethrown by `Join()` or `Start(true)`. See [the integration notes](coroutine/README.md) and [coroutine tests](tests/coroutine_test.cc).
