# base

[简体中文](README.zh-CN.md)

**base** is a C++17 static library for applications that need to drive socket I/O, tasks, and timers on one thread. The application creates an `EventLoop` and calls `RunOnce()` on that same thread. Other threads can post work and wake the loop.

## Features

- Watch sockets for readiness using IOCP (default) or WFMO on Windows, epoll on Linux and Android, and kqueue on macOS.
- Schedule immediate or delayed work with `PostTask()` and `PostDelayedTask()`. The returned `ScopedTask` cancels pending work when destroyed. Keep it on the loop thread for cancellation, or call `Detach()` to let the task run independently of the handle.
- Schedule a reusable one-shot timer with `CreateTimer()`. Set its absolute deadline using the loop's monotonic clock, then cancel or rearm it as needed.
- Read and write binary data, including QUIC variable-length integers, with `ByteReader` and `ByteWriter`. Use `BufferPool` for reusable buffer storage.

## Build and run

Run the following commands from the root of the `base` repository. You need CMake 3.19 or later and a C++17 compiler. The standalone build fetches Abseil using Git on the first configure. For an offline build, pass `-DFETCHCONTENT_SOURCE_DIR_ABSEIL-CPP=/path/to/abseil-cpp` pointing to a local source checkout. Tests and examples are both off by default.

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
