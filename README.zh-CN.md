# base

[English](README.md)

**base** 是一个 C++20 静态库，适用于需要在同一线程处理 socket I/O、任务和定时器的程序。应用创建 `EventLoop` 后，在创建线程上调用 `RunOnce()` 驱动事件循环。其他线程可以投递任务并唤醒循环。

## 基本功能

- 监听 socket 就绪事件。Windows 默认使用 IOCP，也可选用 WFMO；Linux 和 Android 使用 epoll，macOS 使用 kqueue。
- 通过 `net/udp_socket.h`、`net/tcp_socket.h` 在所属 Executor 上使用回调或协程收发。TCP 支持连接、接受连接、字节流及半关闭；UDP 支持报文及按系统能力选择的批量操作。
- 通过 `Executor` 在当前线程或指定名称的工作线程上驱动 EventLoop，支持异步 `Post()` 和同步 `Invoke()`。
- 默认启用 corral 协程集成，提供 `Executor::Spawn()`、`WaitFor()`、`WaitUntil()` 和 `Yield()`，支持 corral 的任务组合与取消。
- 通过 `PostTask()` 和 `PostDelayedTask()` 投递普通任务和延迟任务。返回的 `ScopedTask` 析构时会取消待执行任务。需要取消时，在事件循环线程持有句柄；希望任务独立执行时，调用 `Detach()`。
- 通过 `CreateTimer()` 创建可复用的单次定时器。使用事件循环的单调时钟设置绝对截止时间，之后可取消或重新设定。
- 使用 `ByteReader` 和 `ByteWriter` 读写二进制数据，包括 QUIC 变长整数；使用 `BufferPool` 复用缓冲区。

## 编译与运行

在 `base` 仓库根目录执行以下命令。需要 CMake 3.19 或更高版本、启用异常的 C++20 编译器，以及提供 `std::format` 的标准库。`BASE_ENABLE_COROUTINES` 默认开启，首次配置需要 Git 和网络，由 [cmake/corral.cmake](cmake/corral.cmake) 下载固定版本的 corral 到 `coroutine/corral/`。设置 `-DBASE_ENABLE_COROUTINES=OFF` 后不下载 corral，也不提供协程 API。离线构建可传入 `-DFETCHCONTENT_SOURCE_DIR_BASE_CORRAL=/path/to/corral` 指定已有上游仓库目录。标准库缺少 `std::format` 时，可安装 fmt 的 CMake 包并设置 `-DBASE_USE_FMT=ON`。测试、示例和微基准（`BASE_BUILD_BENCHMARKS`）默认关闭。

### API 说明

Socket 操作和析构均在所属 EventLoop 线程执行。发送数据借用到完成，接收结果包含借用视图；析构前必须 `Close()` 并等待 `WaitClosed()`，或在协程 finally 中等待 `async_close()`。详见 [TCP 设计与生命周期约定](docs/008-TCP实现与Socket公共层.md)，以及回调/协程两种 [TCP 示例](examples/tcp_example.cc)、[UDP 示例](examples/udp_example.cc)。

公共选项、能力和缓冲区类型位于 `net/socket_types.h`；`coroutine/coroutine.h` 提供 `base::coro` 名称，使用方可在自己的 `.cc` 中声明 `namespace coro = base::coro;`。独立客户端/服务端、TCP 拆包与粘包示例及性能实测见 [Socket 公共层与示例重构](docs/011-Socket公共层与示例重构.md)。

公开返回类型使用 `base::Status` / `base::StatusOr<T>`，分别包含 `base/status.h` / `base/statusor.h`。错误状态上调用 `StatusOr::value()` 抛出 `std::logic_error`；非法 `*` / `->` 始终终止进程。

回调直接传入转发引用接口：一次性 task 以右值调用保存的对象，可复用 timer 和 execution 以左值调用。右值进入具体节点时移动一次，可复制左值复制一次；支持 move-only 捕获，没有中间的类型擦除回调分配。

日志统一使用 `base/logging.h`。启动工作线程前，通过 `base::SetLogger()` 安装宿主实现的 `base::Logger`；未安装时关闭日志。注册操作不能与日志调用并发。`LOGT/D/I/W/E`、按调用点限频及仅输出一次的日志遵循 sink 过滤；CHECK/FATAL 即使没有 sink 也会终止进程。[示例 sink](examples/console_logger.h) 展示了接入方式。

5 处 socket 注册表采用 `base::flat_hash_map<Key, T, Hash, Eq, Allocator>`。已支持通用可复制键、可移动值、透明查询、容器复制、allocator 传播、节点提取/合并，以及访问、插入、删除和容量接口。默认基于标准库哈希，并提供字符串透明查询。扩容及墓碑清理会使迭代器和引用失效，具体契约和限制见[容器说明](FLAT_HASH_MAP.md)。

测试范围与性能数据见[验证记录](benchmarks/README.zh-CN.md)。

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

## 使用 Executor 驱动事件循环

```cpp
#include "base/executor.h"

int main() {
  base::Executor worker("io-worker");
  worker.Start(false);  // 工作线程的 EventLoop 初始化完成后返回。
  worker.Post([] { /* 异步执行任务 */ });
  const int result = worker.Invoke([] { return 42; });
  worker.Stop();  // 关闭投递，执行已接收的普通任务后退出。
  worker.Join();

  base::Executor current("main-loop");
  current.Post([&] { current.Stop(); });  // 支持在 Start 前投递。
  current.Start(true);  // 当前线程进入事件循环，退出前一直阻塞。
  return result == 42 ? 0 : 1;
}
```

每个 Executor 只启动一次，EventLoop 在实际运行线程上创建和销毁。`event_loop()` 只能在该线程访问，例如在 `Post` 或 `Invoke` 回调中注册 socket、创建定时器。退出驱动循环应使用 Executor 的生命周期接口。

`Post` 只在 EventLoop 初始化前进入暂存队列，启动时按顺序投递；运行后直接转发到 `EventLoop::PostTask`，不增加 Executor 节点或队列。仅启动前的任务需要额外存储（`unique_ptr` 加 `packaged_task`）。`Invoke` 在创建任务和 future 前检查原子运行标志，未运行时直接抛出 `std::logic_error`；投递时在锁内再次检查关闭状态。

`Stop()` 立即关闭投递，排空已接收的普通任务，并等待协程根任务及其子任务结束；协程等待的定时器也会等待，普通延迟任务则不保证执行。`Shutdown()` 关闭投递，在当前一轮 EventLoop 完成后取消协程；已进入本轮快照的回调仍可能执行，后续轮次的 Executor 普通任务会取消。必要的 EventLoop 完成通知继续处理，直到 Nursery 关闭。取消是协作式的，不支持取消的等待可能延迟退出。两者都不会中断正在执行的回调。`Join()` 只等待结束，不请求退出，也不能在回调中调用。析构执行 `Shutdown()` 并等待退出；需要排空时，应显式调用 `Stop()` 再 `Join()`。

`Post` 保存回调时右值移动一次、左值复制一次，支持 move-only 捕获，并沿用 EventLoop 的右值调用约束；仅提供 `operator() &` 的对象由调用方适配。`Invoke` 同步借用回调，可直接调用的对象不发生复制或移动，修改其内部状态会作用于原对象；const 对象需要非 const 调用时会创建一个局部副本。同线程直接执行，跨线程通过 `packaged_task` 和 `future` 传递结果或异常；原回调的所有权及析构仍归调用方。被取消的同步调用会收到带有 `broken_promise` 的 `std::future_error`。`Post` 回调未捕获的异常会停止循环，并在清理后通过 `Join()` 或 `Start(true)` 重新抛出。关闭后的投递抛出 `std::logic_error`。

`Start`、`Join` 和析构须由调用方串行执行。对象存活期间，`Post`、`Invoke`、`Stop` 和 `Shutdown` 支持并发调用。析构前先停止生产者，不要在自身回调中销毁 Executor。线程名称设置受操作系统限制；`Start(true)` 会设置调用线程名称，退出时不恢复。

Executor 使用现有 logging 模块：Info 记录构造、析构、等待线程退出、启动请求、循环就绪/退出及首次 Stop/Shutdown 请求；Error 记录循环失败。日志包含线程名称和 Executor 地址，需在启动任务前安装 logger 才会输出。

## 协程 API

链接 `base::base` 会传递 `BASE_ENABLE_COROUTINES=1` 或 `0`，所有调用方须使用一致配置。以下 API 仅在启用时声明；使用说明和取消约束见 [coroutine/README.md](coroutine/README.md)。

```cpp
#include "base/executor.h"

#if BASE_ENABLE_COROUTINES
corral::Task<void> Work(base::Executor& executor) {
  co_await executor.WaitFor(base::TimeDelta::FromMilliseconds(10));
  const auto deadline = executor.event_loop().clock().Now()
      + base::TimeDelta::FromMilliseconds(10);
  co_await executor.WaitUntil(deadline);
  co_await executor.Yield();
}

int main() {
  base::Executor executor;
  executor.Start(false);
  executor.Spawn(Work, std::ref(executor));
  executor.Stop();
  executor.Join();
}
#endif
```
