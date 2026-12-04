# base

[English](README.md)

**base** 是一个 C++17 静态库，适用于需要在同一线程处理 socket I/O、任务和定时器的程序。应用创建 `EventLoop` 后，在创建线程上调用 `RunOnce()` 驱动事件循环。其他线程可以投递任务并唤醒循环。

## 基本功能

- 监听 socket 就绪事件。Windows 默认使用 IOCP，也可选用 WFMO；Linux 和 Android 使用 epoll，macOS 使用 kqueue。
- 通过 `PostTask()` 和 `PostDelayedTask()` 投递普通任务和延迟任务。返回的 `ScopedTask` 析构时会取消待执行任务。需要取消时，在事件循环线程持有句柄；希望任务独立执行时，调用 `Detach()`。
- 通过 `CreateTimer()` 创建可复用的单次定时器。使用事件循环的单调时钟设置绝对截止时间，之后可取消或重新设定。
- 使用 `ByteReader` 和 `ByteWriter` 读写二进制数据，包括 QUIC 变长整数；使用 `BufferPool` 复用缓冲区。

## 编译与运行

在 `base` 仓库根目录执行以下命令。需要 CMake 3.19 或更高版本，以及支持 C++17 的编译器。独立构建时，CMake 首次配置会通过 Git 获取 Abseil。离线构建可传入 `-DFETCHCONTENT_SOURCE_DIR_ABSEIL-CPP=/path/to/abseil-cpp`，指向本地 Abseil 源码目录。测试和示例默认关闭。

### Windows（PowerShell，Visual Studio 2022）

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
.\build\examples\Release\base_event_loop_example.exe 100
```

### Linux 或 macOS（单配置生成器）

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/examples/base_event_loop_example 100
```

最后一条命令运行 [UDP 回环示例](examples/event_loop_example.cc)。示例执行 100 轮，每轮发送 16 个包，同时运行延迟任务和定时器。成功时可看到 `packets_echoed=1600`、`delayed=100` 和 `timer=100`，随后是耗时统计。

## 在自己的程序中使用

将库源码放入名为 `base/` 的子目录，与应用的 `CMakeLists.txt` 和 `main.cc` 并列。链接 `base::base` 即可获得 `base/...` 头文件搜索路径和所需依赖。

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

示例在等待期间保留 `task` 句柄。延迟到期后，回调打印 `hello from base` 并设置退出标志。回调和循环条件都在创建事件循环的线程上执行。

在应用目录构建：

```sh
cmake -S . -B build-app -DCMAKE_BUILD_TYPE=Release
cmake --build build-app --config Release --target hello
```

使用单配置生成器时运行 `./build-app/hello`；使用 Visual Studio 时运行 `.\build-app\Release\hello.exe`。
