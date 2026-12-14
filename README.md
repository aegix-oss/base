# base

[简体中文](README.zh-CN.md)

**base** is a C++20 static library for applications that need to drive socket I/O, tasks, and timers on one thread. The application creates an `EventLoop` and calls `RunOnce()` on that same thread. Other threads can post work and wake the loop.

## Features

- Watch sockets for readiness using IOCP (default) or WFMO on Windows, epoll on Linux and Android, and kqueue on macOS.
- Use `network/udp_socket.h` and `network/tcp_socket.h` for callback or coroutine I/O on the owning Executor. TCP supports connect, accept, stream transfer and half-close; UDP supports datagrams and capability-based batching.
- Drive an EventLoop with `Executor`, either on the calling thread or on a named worker, using asynchronous `Post()` and synchronous `Invoke()`.
- Use `base::coro` tasks through `Executor::Spawn()`, `WaitFor()`, `WaitUntil()` and `Yield()`. Coroutine support is enabled by default.
- Schedule work with `PostTask()`, returning `ScopedTask`, or `PostDelayedTask()`, returning `ScopedDelayedTask`. `PostTask` uses the immediate queue; `PostDelayedTask` always uses scheduled nodes and converts nonpositive delays to 500 microseconds. Positive delays are preserved. The handle cancels pending work when destroyed. Keep it on the loop thread for cancellation, or call `Detach()` to let the task run independently. Timers remain separate reusable objects created by `CreateTimer()`.
- Schedule a reusable one-shot timer with `CreateTimer()`. Set its absolute deadline using the loop's monotonic clock, then cancel or rearm it as needed.
- Read and write binary data, including QUIC variable-length integers, with `ByteReader` and `ByteWriter`. Use `BufferPool` for reusable buffer storage.
- Generate [secure random bytes](#secure-random-bytes) using the operating system.
- [Inspect local interfaces and routes](#network-monitoring) once or watch for changes using callbacks or coroutines.

See the [base vs. Boost.Asio performance report](docs/boost-asio-comparison.md) for tasks, timers and TCP/UDP on Sunxi Linux, x86-64 Linux, Sunxi Android, macOS and Windows. It separates GCC and Clang on Linux and compares chained and FIFO resumption for coroutine workloads.

## Event loop architecture

![Event loop architecture: Executor, shared scheduling and native backends](docs/images/event-loop-architecture.png)

### Design

`EventLoop` owns the dispatch policy; platform backends provide native waiting, wakeups and socket watches. Construction is thread-independent; `Bind()` establishes the thread that drives it and runs its callbacks. Applications can call `RunOnce()` themselves, or let [Executor](executor.h) bind and drive the loop through `Run(callback)` on the current thread or `Start()` on a new worker. Cross-thread task submission wakes that owner thread; it does not execute the callback on the submitting thread.

One `RunOnce()` processes an ordinary-task snapshot, due timers and execution hooks, waits for native activity, dispatches socket readiness, then checks timers and hooks again. Native IOCP completions are handled during the native wait. Ordinary work posted by a callback runs in a later turn, preventing recursive queue draining. Delayed tasks and reusable timers share a deadline heap driven by the loop's monotonic clock. The wait deadline combines the next timer, execution-hook hints and `max_wait`; `max_wait` bounds the native wait, not the duration of user callbacks.

Socket readiness is merged before delivery. Registration IDs prevent late events from reaching a new socket that reuses the same descriptor. Edge-triggered users drain I/O until it would block; non-edge-triggered users rearm their interests. Cross-thread wakeups are coalesced. Callbacks run serially and should finish promptly: blocking one callback delays every other task, timer and socket on that loop.

### Supported facilities

| Facility | API and behavior |
| --- | --- |
| Tasks | `PostTask` → `ScopedTask`, `PostDelayedTask` → `ScopedDelayedTask`; thread-safe submission, scoped cancellation, `Detach` for fire-and-forget work |
| Timers | `CreateTimer`, absolute deadlines, cancel/rearm; callback or optional `async_wait` |
| Socket events | Readable/writable/error notifications, registration, removal, rearming and deferred artificial notifications |
| Protocol progress | `RegisterExecution` hooks before/after native waiting, with a hint for the next wait deadline |
| Executor | `Post`, `Invoke`, current-thread/worker driving, graceful `Stop`, cancelling `Shutdown`, and `Join` |
| Coroutines | `Spawn`, `WaitFor`, `WaitUntil`, `Yield` and corral structured concurrency on the same loop |

| Platform | Backend | I/O model |
| --- | --- | --- |
| Windows | IOCP (default) | Native overlapped completions and socket readiness adapters |
| Windows | WFMO (optional) | Bounded readiness backend with a shared high-resolution timer |
| Linux / Android | epoll | Nonblocking readiness I/O |
| macOS | kqueue | Nonblocking readiness I/O |

See [EventLoop's contract](event_loop.h), [the scheduler](task_processor.h) and [Executor usage](#run-with-executor). `EventLoop` itself creates no worker thread; coroutine support can be disabled without removing callback APIs.

`TaskProcessor` composes three internal modules: [immediate queues](task_scheduler.h), [one-shot delayed tasks](delayed_task_scheduler.h), and [timer scheduling](timer_scheduler.h). Immediate `Task` entries use separate queues; delayed tasks and timers share a deadline heap to preserve their common ordering. Public APIs retain the concrete `ScopedTask` and `ScopedDelayedTask` handles and their cancellation, ownership, and lifetime contracts.

## Socket architecture

![Socket architecture: TCP and UDP APIs, common facilities and platform I/O](docs/images/socket-architecture.png)

### Design

`TcpSocket` and `UdpSocket` are concrete transports built on [Socket](network/socket.h). The common layer manages owner-thread checks, native handles, binding, addresses, options, capabilities and close notifications. Each transport owns its I/O state machine, queues, receive storage and cancellation rules. Callback APIs and coroutine awaiters use the same transport operations, backpressure and native I/O; selecting an API does not create a second scheduler or worker.

Open and operate sockets on their Executor's thread, entering it through `Post`, `Invoke` or `Spawn` when needed. POSIX backends use nonblocking syscalls and readiness notifications. Windows can use overlapped IOCP operations or the selected loop's readiness path. Queued operations deliver callbacks/continuations later on the owner thread, even when native I/O completes immediately. Admission status and eventual completion are separate results. UDP also provides an immediate nonblocking `Send(packet)` overload.

Each socket has a fixed 65,535-byte receive buffer. Receive results borrow that storage: subscription views expire when the callback returns; one-shot/awaited views expire at the next accepted receive or `Close()`. Queued sends borrow payload bytes until completion, including cancellation retirement. Send queues are bounded by operation count and bytes; receive processing has a per-dispatch budget. Close rejects new work and retires pending operations: call `Close()` and await `WaitClosed()`, or `co_await async_close()` in `coro::try_(...).finally(...)`, before destruction. Keep the Executor alive through that drain.

### Supported facilities

| Layer | Capabilities |
| --- | --- |
| Common | IPv4/IPv6 and IPv6 scope IDs; bind/local address; socket buffer options; capability reporting; bounded sends; deferred completion; cancellation and explicit close/drain |
| TCP | Connect, listen/accept, queued stream sends, one-shot or subscription receives, EOF and write half-close; `TCP_NODELAY` and keepalive; coroutine connect/accept/send/receive/close |
| UDP | Immediate or queued datagrams, ordered send batches with per-packet results, receive batches, truncation reporting and optional destination/TOS/hop-limit/timestamp/drop metadata; coroutine send/batch/receive/close |
| UDP acceleration | Linux `sendmmsg`/`recvmmsg` and GSO/GRO; Windows USO/URO where available; ordinary nonblocking I/O fallback |

Optional facilities use `SocketFeature::{kDisabled,kAuto,kRequired}` and expose the enabled result through `capabilities()`. Availability depends on the OS, loop, options and route; `kAuto` allows fallback, while `kRequired` reports an unavailable requested facility. Batching and offloads preserve datagram boundaries. TCP is a byte stream, so message framing belongs to the application; [the framing example](examples/network/message_framer.h) demonstrates this distinction.

Start with the [TCP example](examples/tcp_example.cc) or [UDP example](examples/udp_example.cc), then consult the public [TCP](network/tcp_socket.h), [UDP](network/udp_socket.h) and [options](network/socket_types.h) contracts. The diagrams show ownership, dependency and dispatch relationships; they do not imply an `Executor::Post` call for every packet.

## Move-only callbacks

Include [`base/move_only_callback.h`](move_only_callback.h) for `base::MoveOnlyCallback<Args...>`, a C++20 callback wrapper with a `void` result. The wrapper can be moved but not copied; it accepts copyable lvalue targets and move-only rvalue targets. Small noexcept-movable targets use inline storage. Invocation calls the target as an lvalue and propagates exceptions; `Reset()` releases it. Check for a nonempty callback before invocation. TCP, UDP and DNS keep their operation-specific callback aliases; receive subscription management remains internal in [`network/socket_subscription.h`](network/socket_subscription.h).

Network headers live under `base/network/` (for example, `base/network/tcp_socket.h`); update includes previously using `base/net/`. The old internal `SocketCallback` is now the public `base::MoveOnlyCallback`.

## DNS resolution

[`DnsResolver`](network/dns_resolver.h) resolves hostnames and numeric IPs to owning `SocketAddress` values that can be passed directly to TCP/UDP APIs. `AF_UNSPEC` queries both address families; `AF_INET` and `AF_INET6` restrict the result. Results are deduplicated and sorted by family (IPv4 first), address bytes, scope ID and port. This is a stable address list, not a connection preference or Happy Eyeballs policy.

Create the resolver with `DnsResolver::Open(executor)` on the Executor thread. Callback `Resolve(host, port, callback, family)` returns a `StatusOr<RequestId>` immediately after admission; rejected requests invoke no callback. Accepted requests deliver exactly one result on that same Executor thread, including cancellation. `async_resolve(host, port, family)` uses the same implementation and suspends only the calling coroutine. Both return `StatusOr<std::vector<SocketAddress>>` as the completion result.

Each resolver owns one worker thread and a bounded queue (64 undelivered requests by default). Blocking system `getaddrinfo` calls run on that worker, preserving system DNS/hosts behavior while the EventLoop continues handling tasks and I/O. Queries on one resolver are processed serially. No Asio dependency, DNS packet implementation or additional address type is needed. `NotFound` reports no address, `Unavailable` a system lookup failure, and `ResourceExhausted` a queue/resource limit; native lookup errors retain their numeric code in the message.

`Cancel(id)` cancels only that undelivered request. `Close()` rejects new requests and cancels outstanding ones; wait for `WaitClosed()` before destroying the resolver or stopping its Executor. In coroutines, put `co_await resolver->async_close()` in `base::coro::try_(...).finally(...)`. System `getaddrinfo` cannot be interrupted portably: cancellation and close wait for any running lookup to return, so they have no hard timeout. The callback interface also works with `BASE_ENABLE_COROUTINES=OFF`.

The [complete DNS example](examples/dns_example.cc) includes creation, error handling and close/drain in both styles. With examples enabled, run `base_dns_callback_example [host]` or `base_dns_coroutine_example [host]` (append `.exe` on Windows); the default host is `localhost` and the port is 443.

## Secure random bytes

[`FillSecureRandom()`](random.h) fills a writable `std::span<std::byte>` from the operating system's secure random source. You can call it on any thread without an `Executor`. An empty buffer succeeds. If the call fails, discard the entire buffer because it may be only partially filled.

```cpp
#include <array>
#include <cstddef>

#include "base/random.h"
#include "base/statusor.h"

base::StatusOr<std::array<std::byte, 16>> MakeNonce() {
  std::array<std::byte, 16> nonce;
  auto status = base::FillSecureRandom(nonce);
  if (!status.ok()) {
    return status;
  }
  return nonce;
}
```

## Network monitoring

Call `base::GetNetworkSnapshot()` for a synchronous snapshot of local interfaces, IP addresses and routes. Check `ipv4_routes_available` and `ipv6_routes_available` before interpreting an empty route list. The call does not probe internet connectivity.

Use [`NetworkMonitor`](network/network_monitor.h) to watch for changes. `Start()` delivers the first snapshot before it returns. The monitor polls every two seconds by default and reports changes, read errors and recovery. Set `NetworkMonitorOptions::poll_interval` to adjust the interval. Changes between samples can be missed.

This example prints the initial interface count and subsequent updates. Press Enter to stop. The main thread waits for input while `Invoke()` runs setup and destruction on the Executor thread.

```cpp
#include <iostream>
#include <memory>
#include <utility>

#include "base/executor.h"
#include "base/network/network_monitor.h"

int main() {
  base::Executor executor;
  std::unique_ptr<base::NetworkMonitor> monitor;
  executor.Start();
  auto status = executor.Invoke([&]() -> base::Status {
    auto opened = base::NetworkMonitor::Open(executor);
    if (!opened.ok()) {
      return opened.status();
    }
    monitor = std::move(*opened);
    return monitor->Start([](base::StatusOr<base::NetworkSnapshot> sample) {
      if (!sample.ok()) {
        std::cerr << sample.status() << '\n';
        return;
      }
      std::cout << "Generation " << sample->generation << ", "
                << sample->interfaces.size() << " interfaces\n";
    });
  });

  if (status.ok()) {
    std::cin.get();
  } else {
    std::cerr << status << '\n';
  }
  executor.Invoke([&] { monitor.reset(); });
  executor.Stop();
  executor.Join();
  return status.ok() ? 0 : 1;
}
```

`monitor->snapshot()` reads the cached snapshot. `Close()` stops polling, and `WaitClosed(callback)` reports completion after any active callback returns. Destruction calls `Close()` automatically.

With `BASE_ENABLE_COROUTINES=ON`, you can use `co_await monitor->async_wait_change()` instead of `Start()`. The first wait starts polling and returns the initial snapshot. Only one wait may be pending, and the monitor retains only the latest result between waits. Use `co_await monitor->async_close()` before destroying the monitor.

## Build and run

Run the following commands from the root of the `base` repository. You need CMake 3.19 or later, C++20 with exceptions enabled, and a standard library providing `std::format`. If your standard library lacks `std::format`, use `-DBASE_USE_FMT=ON` with an installed fmt CMake package. Tests, examples and microbenchmarks (`BASE_BUILD_BENCHMARKS`) are off by default.

`BASE_ENABLE_COROUTINES` defaults to `ON`. [cmake/corral.cmake](cmake/corral.cmake) fetches a pinned corral revision into `coroutine/corral/` on first configuration. For offline builds, set `-DFETCHCONTENT_SOURCE_DIR_BASE_CORRAL=/path/to/corral` to an existing checkout. Both modes require Git to check and apply [patches](coroutine/README.md#patches) to copies of the headers in the build directory. Set `-DBASE_ENABLE_COROUTINES=OFF` to skip corral and omit the coroutine APIs.

### API notes

Socket operations and destruction belong to the EventLoop thread. Send buffers are borrowed until completion; receive results contain borrowed views. Call `Close()` and wait for `WaitClosed()`, or use `async_close()` in a coroutine `finally`, before destroying a socket. See the [TCP design and lifetime contract](docs/008-TCP实现与Socket公共层.md) and the callback/coroutine [TCP example](examples/tcp_example.cc) and [UDP example](examples/udp_example.cc).

Common options, capabilities and buffer types live in `network/socket_types.h`. Include `coroutine/coroutine.h` for `base::coro`, optionally shortened with `namespace coro = base::coro;` in a consumer's `.cc`. Separate client/server programs, TCP message framing and measured performance are described in the [socket refactoring notes](docs/011-Socket公共层与示例重构.md).

Public results use `base::Status` / `base::StatusOr<T>`; include `base/status.h` / `base/statusor.h`. `StatusOr::value()` throws `std::logic_error` on error; invalid `*` / `->` always terminates.

Pass callbacks directly to the forwarding-reference APIs. Tasks invoke their stored callable as an rvalue; reusable timers and execution hooks invoke it as an lvalue. Rvalues move into the concrete node once; copyable lvalues copy once. Move-only captures are supported without an intermediate erased callable allocation.

Logging uses `base/logging.h`. Install an application-owned `base::Logger` with `base::SetLogger()` before starting workers, or leave it unset to disable logs. Registration must not race logging. `LOGT/D/I/W/E`, per-call-site rate limits and once-only messages honor the sink filter; failed checks and fatal errors terminate even without a sink. See [the example sink](examples/console_logger.h).

Checks use `base/check.h`. `BASE_CHECK` and `BASE_CHECK_EQ/NE/LT/LE/GT/GE` remain active in every build. Comparisons evaluate each operand once and include both values in failure diagnostics; successful checks do not format values. The corresponding `BASE_DCHECK` macros are debug-only: with `NDEBUG`, expressions are type-checked but never evaluated. Do not put operations required for program behavior inside a `BASE_DCHECK` expression.

Checks also accept streamed context, for example `BASE_CHECK(ready) << "socket=" << fd` or `BASE_CHECK_EQ(actual, expected) << "packet size"`. Streamed expressions run only on failure, and never for a disabled `BASE_DCHECK`. Raw pointer comparisons print addresses, including character pointers; character values include their numeric representation. Failed checks fall back to `stderr` when no logger is installed, Error logging is filtered, or constructing the log message fails.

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

### Android (NDK cross-compilation)

Android uses the epoll backend and POSIX TCP/UDP implementations. Install the Android NDK, CMake, Ninja and SDK Platform-Tools (`adb`). Run from the `base` repository root. The example targets `arm64-v8a` and API 26; choose the ABI and minimum API for your application/device, and use a separate build directory for each ABI. These are example settings, not a declaration of the library's minimum supported Android version. Toolchain arguments follow the [NDK CMake guide](https://developer.android.com/ndk/guides/cmake).

The commands below build fmt for Android as well as base, so they also work with an NDK whose libc++ lacks `std::format`. In the local NDK r26b check, the default format probe failed and `BASE_USE_FMT=ON` was needed. Use an existing [fmt source checkout](https://fmt.dev/latest/get-started/) or obtain one first:

```sh
git clone --depth 1 https://github.com/fmtlib/fmt.git build-android/fmt-src
```

**Windows host (PowerShell)** — replace the NDK path with your installation:

```powershell
$androidNdk = 'C:/path/to/Android/Sdk/ndk/<version>'
$androidPrefix = Join-Path $PWD 'build-android/fmt-arm64-install'
$androidArgs = @(
  '-G', 'Ninja',
  "-DCMAKE_TOOLCHAIN_FILE=$androidNdk/build/cmake/android.toolchain.cmake",
  '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-26',
  '-DANDROID_STL=c++_static', '-DCMAKE_BUILD_TYPE=Release'
)
cmake -S build-android/fmt-src -B build-android/fmt-arm64 @androidArgs `
  -DFMT_TEST=OFF -DFMT_DOC=OFF -DFMT_INSTALL=ON -DBUILD_SHARED_LIBS=OFF `
  -DCMAKE_INSTALL_LIBDIR=lib "-DCMAKE_INSTALL_PREFIX=$androidPrefix"
cmake --build build-android/fmt-arm64 --parallel
cmake --install build-android/fmt-arm64
cmake -S . -B build-android/arm64 @androidArgs `
  -DBASE_USE_FMT=ON "-Dfmt_DIR=$androidPrefix/lib/cmake/fmt" `
  -DBASE_BUILD_EXAMPLES=ON -DBASE_BUILD_TESTS=OFF
cmake --build build-android/arm64 --parallel
```

**Linux/macOS host (Bash)** — the same target configuration:

```bash
android_ndk='/path/to/Android/Sdk/ndk/<version>'  # Replace with your installed NDK path.
android_prefix="$PWD/build-android/fmt-arm64-install"
android_args=(
  -G Ninja
  "-DCMAKE_TOOLCHAIN_FILE=$android_ndk/build/cmake/android.toolchain.cmake"
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26
  -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
)
cmake -S build-android/fmt-src -B build-android/fmt-arm64 "${android_args[@]}" \
  -DFMT_TEST=OFF -DFMT_DOC=OFF -DFMT_INSTALL=ON -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_INSTALL_LIBDIR=lib "-DCMAKE_INSTALL_PREFIX=$android_prefix"
cmake --build build-android/fmt-arm64 --parallel
cmake --install build-android/fmt-arm64
cmake -S . -B build-android/arm64 "${android_args[@]}" \
  -DBASE_USE_FMT=ON "-Dfmt_DIR=$android_prefix/lib/cmake/fmt" \
  -DBASE_BUILD_EXAMPLES=ON -DBASE_BUILD_TESTS=OFF
cmake --build build-android/arm64 --parallel
```

Outputs include `build-android/arm64/libbase.a` and Android executables under `build-android/arm64/examples/`. Coroutine support remains enabled by default. To use an NDK with working `std::format`, skip the fmt build and replace the two fmt arguments with `-DBASE_USE_FMT=OFF`. Do not use a host-built fmt library for the Android target.

With a matching device/emulator connected and USB debugging authorized, run the loopback example (the commands work in both shells):

```sh
adb shell mkdir -p /data/local/tmp/base
adb push build-android/arm64/examples/base_event_loop_example /data/local/tmp/base/
adb shell chmod 755 /data/local/tmp/base/base_event_loop_example
adb shell /data/local/tmp/base/base_event_loop_example 100
```

This standalone example uses `c++_static`, so no separate `libc++_shared.so` push is needed. For APK/JNI integration, add `base` through `add_subdirectory`, link `base::base` and use the application's consistent ABI, API and [C++ runtime configuration](https://developer.android.com/ndk/guides/cpp-support). With `c++_shared`, package that runtime too. Setting `BASE_BUILD_TESTS=ON` builds Android test executables, but host `ctest` cannot run them directly; deploy them with `adb` or configure a cross-compiling runner.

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
  auto bound = loop.Bind();
  if (!bound.ok()) {
    std::cerr << bound << '\n';
    return 1;
  }
  bool done = false;
  auto task = loop.PostDelayedTask([&done] {
    std::cout << "hello from base\n";
    done = true;
  }, base::TimeDelta::FromMilliseconds(10));

  while (!done) {
    auto status = loop.RunOnce();
    if (!status.ok()) {
      std::cerr << status << '\n';
      (void)loop.Close();
      return 1;
    }
  }
  return loop.Close().ok() ? 0 : 1;
}
```

The example keeps `task` alive while the loop waits. After the delay, the callback prints `hello from base` and ends the loop. Construction is thread-independent: call `Bind()` on the driving thread before posting any work, then `Close()` on that thread after producers and I/O have stopped. An unbound or closed loop may be destroyed on another thread once concurrent access has ended. Binding is one-shot; `CheckOwner()` asserts ownership in debug builds. Owner-only timer/task operations, ordinary socket I/O and coroutine suspension rely on the caller's thread-affinity contract in release builds; close/drain and destruction checks remain active.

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
  worker.Start();  // Returns after the worker's EventLoop is initialized.
  worker.Post([] { /* asynchronous work */ });
  const int result = worker.Invoke([] { return 42; });
  worker.Stop();  // Close admission and drain accepted ordinary work.
  worker.Join();

  base::Executor current("main-loop");
  current.Run([&] { current.Stop(); });  // Drives this thread; creates no worker.
  return result == 42 ? 0 : 1;
}
```

Each Executor runs once, through either `Start()` or `Run(callback)`. It owns an initially unbound EventLoop; the driving thread binds and closes it. `Run` schedules its ordinary or coroutine entry after initialization and blocks until the loop exits. Returning from the entry does not automatically stop the loop. `event_loop()` is available only on the driving thread; use Executor's lifecycle methods to stop the driver.

`Post`, `Invoke` and `Spawn` require a successful `Start()` or an active `Run`. Debug builds diagnose calls before startup and after stopping with `std::logic_error`, and empty callbacks with `std::invalid_argument`; release builds omit these precondition checks and require correct caller usage. There is no pre-start queue. `Post` forwards directly to the EventLoop without an Executor mutex. Cross-thread queue synchronization remains in TaskProcessor.

`Stop()` rejects new submissions, drains accepted ordinary work, and waits for coroutine roots and their children (including coroutine timers). Ordinary delayed work is not guaranteed to execute. `Shutdown()` rejects new submissions and cancels the nursery after the current EventLoop turn: callbacks already in its snapshot may finish, and Executor work left for later turns is discarded. Necessary EventLoop completions continue until the nursery closes. Cancellation is cooperative; an uncancellable operation can delay exit indefinitely. Neither method interrupts a running callback. `Join()` waits for completion; it does not request stopping and cannot be called from a callback. The destructor requests `Shutdown()` and joins; call `Stop()` then `Join()` explicitly when draining is required.

`Post` stores a callable once (one move for rvalues, one copy for lvalues), supports move-only captures, and invokes it as an rvalue, matching EventLoop. Adapt objects that only implement `operator() &` at the call site. `Invoke` synchronously borrows its callback: directly callable objects are neither moved nor copied, and mutable state changes affect the original object. A const object requiring a mutable call uses a local decayed copy. On the loop thread it executes inline; elsewhere `packaged_task` and `future` carry the result or exception. The original callable remains owned by the caller, including its eventual destruction. A cancelled invocation reports `std::future_error` with `broken_promise`. An uncaught `Post` exception stops the loop and propagates through `Join()` or `Run(callback)` after cleanup. Do not submit after stopping or directly stop/close the owned EventLoop while using Executor submission APIs.

Serialize `Start`, `Run`, `Join` and destruction externally. Multiple producers may submit concurrently while running. Before `Stop`, `Shutdown` or destruction, stop producers and wait for every `Post`/`Invoke`/`Spawn` call to return; queued asynchronous callbacks need not have completed. A callback that stops the loop, or exits it by throwing, must obey the same rule. The debug `running_` check diagnoses inactive calls but does not synchronize a submission racing with closure. Never destroy the Executor from its own callback. Thread names are best effort; `Run(callback)` changes the caller's name and does not restore it.

Executor uses the existing logging sink: Info records construction, destruction, joining, start requests, loop readiness/exit and the first Stop/Shutdown request; Error records loop failures. Messages include the thread name and Executor address. Install a logger before starting work to receive them.

## Coroutine APIs

Linking `base::base` propagates `BASE_ENABLE_COROUTINES=1` or `0`; all consumers must use the same configuration. Only enabled builds declare `Spawn`, `WaitFor`, `WaitUntil`, and `Yield`. `Spawn` accepts a callable producing a void awaitable, such as `base::coro::Task<void>`, and owns the callable/arguments until completion. Use `co_await` on `base::coro::Task<T>` inside the root to obtain results. Waits and yields are owner-thread-only. A root exception cancels the other roots and is rethrown by `Join()` or `Run(callback)`. See [the integration notes](coroutine/README.md) and [coroutine tests](tests/coroutine_test.cc).
