# base

[English](README.md)

**base** 是一个 C++20 静态库，适用于需要在同一线程处理 socket I/O、任务和定时器的程序。应用创建 `EventLoop` 后，在创建线程上调用 `RunOnce()` 驱动事件循环。其他线程可以投递任务并唤醒循环。

## 基本功能

- 监听 socket 就绪事件。Windows 默认使用 IOCP，也可选用 WFMO；Linux 和 Android 使用 epoll，macOS 使用 kqueue。
- 通过 `network/udp_socket.h`、`network/tcp_socket.h` 在所属 Executor 上使用回调或协程收发。TCP 支持连接、接受连接、字节流及半关闭；UDP 支持报文及按系统能力选择的批量操作。
- 通过 `Executor` 在当前线程或指定名称的工作线程上驱动 EventLoop，支持异步 `Post()` 和同步 `Invoke()`。
- 默认启用协程支持，通过 `base::coro` 使用任务与组合操作，提供 `Executor::Spawn()`、`WaitFor()`、`WaitUntil()` 和 `Yield()`，支持协作式取消。
- 通过 `PostTask()` 或 `PostDelayedTask()` 投递任务，分别返回 `ScopedTask` 或 `ScopedDelayedTask`。`PostTask` 使用即时队列；`PostDelayedTask` 始终使用调度节点，零和负延迟转换为 500 微秒，正延迟保持原值。句柄析构时取消待执行任务，需要取消时在事件循环线程持有句柄，希望任务独立执行时调用 `Detach()`。定时器仍通过 `CreateTimer()` 创建，使用独立、可重复设置的 `Timer` 对象。
- 通过 `CreateTimer()` 创建可复用的单次定时器。使用事件循环的单调时钟设置绝对截止时间，之后可取消或重新设定。
- 使用 `ByteReader` 和 `ByteWriter` 读写二进制数据，包括 QUIC 变长整数；使用 `BufferPool` 复用缓冲区。
- 使用操作系统提供的随机源生成[安全随机字节](#安全随机字节)。
- [查询本机网卡和路由](#网络监控)，或通过回调和协程持续观察网络变化。

查看 [base 与 Boost.Asio 性能对比报告](docs/boost-asio-comparison.zh-CN.md)，了解 Sunxi Linux、x86-64 Linux、Sunxi Android、macOS 和 Windows 上的任务、定时器与 TCP/UDP 表现。Linux 分列 GCC 和 Clang，协程用例还比较链式与 FIFO 恢复。

## 事件循环架构

![事件循环架构：Executor、公共调度层与平台后端](docs/images/event-loop-architecture.zh-CN.png)

### 设计原理

`EventLoop` 统一管理调度规则，平台后端负责原生等待、唤醒和 socket 监听。构造不绑定线程，调用 `Bind()` 的线程负责驱动循环和执行回调。应用可以自行调用 `RunOnce()`，也可以由 [Executor](executor.h) 通过 `Run(callback)` 在当前线程、或通过 `Start()` 在新工作线程绑定并驱动循环。跨线程投递任务会唤醒所属线程，回调仍在所属线程执行。

一轮 `RunOnce()` 依次处理普通任务快照、到期定时器和 execution hook，再等待原生事件、分发 socket 就绪通知，最后再次检查定时器和 hook。IOCP 原生完成通知在底层等待阶段处理。回调中新投递的普通任务留到后续轮次，避免递归排空队列。延迟任务与可复用 Timer 共用基于单调时钟的截止时间堆；下一次定时器、hook 返回的等待提示和 `max_wait` 共同决定原生等待截止时间。`max_wait` 约束等待时间，不限制用户回调的执行时长。

Socket 就绪事件合并后再交付；注册 ID 防止迟到事件误投给复用了同一描述符的新 socket。边沿触发模式需要读写到 would-block，非边沿触发模式按需重新激活监听。跨线程唤醒会合并。所有回调串行执行，应及时返回：阻塞一个回调会延迟同一循环上的其他任务、定时器和 I/O。

### 支持的功能

| 功能 | 接口与行为 |
| --- | --- |
| 任务 | `PostTask` → `ScopedTask`，`PostDelayedTask` → `ScopedDelayedTask`；线程安全投递，支持作用域取消和 `Detach` 后独立执行 |
| 定时器 | `CreateTimer`、绝对截止时间、取消与重新设定；支持回调及可选的 `async_wait` |
| Socket 事件 | 可读、可写、错误通知；注册、移除、重新激活及延后交付的人工通知 |
| 协议推进 | `RegisterExecution` 在原生等待前后执行 hook，并提供下一次等待的截止时间提示 |
| Executor | `Post`、`Invoke`、当前线程/工作线程驱动、排空式 `Stop`、取消式 `Shutdown` 与 `Join` |
| 协程 | `Spawn`、`WaitFor`、`WaitUntil`、`Yield` 及同一循环上的 corral 结构化并发 |

| 平台 | 后端 | I/O 模型 |
| --- | --- | --- |
| Windows | IOCP（默认） | 原生 overlapped 完成通知及 socket 就绪适配 |
| Windows | WFMO（可选） | 容量受限的就绪后端，共用高精度定时器 |
| Linux / Android | epoll | 非阻塞就绪 I/O |
| macOS | kqueue | 非阻塞就绪 I/O |

接口约定见 [EventLoop](event_loop.h)、[任务调度器](task_processor.h) 和 [Executor 用法](#使用-executor-驱动事件循环)。`EventLoop` 自身不创建工作线程；关闭协程编译选项后，回调 API 仍可使用。

`TaskProcessor` 组合三个内部模块：[即时任务队列](task_scheduler.h)、[一次性延迟任务](delayed_task_scheduler.h)和[定时器调度](timer_scheduler.h)。即时 `Task` 独立排队；延迟任务与 Timer 共用截止时间堆，保持统一排序。公开 API 仍分别返回 `ScopedTask` 和 `ScopedDelayedTask`，模块拆分不改变取消、线程归属和生命周期约定。

## Socket 架构

![Socket 架构：TCP/UDP 接口、公共设施与平台 I/O](docs/images/socket-architecture.zh-CN.png)

### 设计原理

`TcpSocket` 和 `UdpSocket` 是基于 [Socket](network/socket.h) 的具体传输实现。公共层管理所属线程检查、原生句柄、绑定、地址、选项、能力与关闭通知；各传输分别管理 I/O 状态机、队列、接收存储和取消规则。回调接口与协程 awaiter 共用同一套传输操作、背压和原生 I/O，选择协程接口不会额外创建调度器或工作线程。

Socket 的创建与操作在所属 Executor 线程完成，跨线程时通过 `Post`、`Invoke` 或 `Spawn` 进入。POSIX 使用非阻塞系统调用与就绪通知；Windows 可使用 overlapped IOCP 或所选循环的就绪路径。排队操作即使立即完成原生 I/O，也会延后在所属线程交付回调或恢复协程。接口返回的受理状态与最终完成结果分开报告；UDP 还提供立即返回的非阻塞 `Send(packet)` 重载。

每个 socket 持有固定的 65,535 字节接收缓冲区。接收结果借用该存储：订阅回调中的视图在回调返回后失效，单次接收或协程返回的视图在下一次接收被受理或 `Close()` 时失效。排队发送借用 payload 直到完成，包括取消后等待原生操作退出的阶段。发送队列按操作数和字节数限制容量，接收处理按每轮预算推进。关闭时拒绝新操作并排空在途操作；析构前必须 `Close()` 并等待 `WaitClosed()`，或在 `coro::try_(...).finally(...)` 中 `co_await async_close()`。整个排空期间 Executor 必须保持存活。

### 支持的功能

| 层次 | 能力 |
| --- | --- |
| 公共层 | IPv4/IPv6 与 IPv6 scope ID；绑定及本地地址；socket 缓冲区选项；能力查询；有界发送队列；延后完成；取消与显式关闭/排空 |
| TCP | 连接、监听/接受连接、排队字节流发送、单次或订阅接收、EOF 与写半关闭；`TCP_NODELAY` 和 keepalive；协程连接/接受/发送/接收/关闭 |
| UDP | 立即或排队发送报文、有序批量发送及逐包结果、批量接收、截断标记；可选目的地址、TOS、hop limit、时间戳与丢包计数元数据；协程发送/批量发送/接收/关闭 |
| UDP 加速 | Linux `sendmmsg`/`recvmmsg` 与 GSO/GRO；可用时使用 Windows USO/URO；回退到普通非阻塞 I/O |

可选能力通过 `SocketFeature::{kDisabled,kAuto,kRequired}` 配置，并通过 `capabilities()` 查询启用结果。实际可用性取决于操作系统、事件循环、选项与路由；`kAuto` 允许降级，`kRequired` 会报告请求能力不可用。批量与卸载操作保留报文边界。TCP 则是字节流，拆包/粘包由应用协议处理，[消息分帧示例](examples/network/message_framer.h) 展示了这一用法。

入门可查看 [TCP 示例](examples/tcp_example.cc) 或 [UDP 示例](examples/udp_example.cc)，完整契约见 [TCP](network/tcp_socket.h)、[UDP](network/udp_socket.h) 与[公共选项](network/socket_types.h)。图中的箭头表示归属、依赖与调度关系，不表示每个报文都要调用一次 `Executor::Post`。

## 只移动回调

通过 [`base/move_only_callback.h`](move_only_callback.h) 使用 `base::MoveOnlyCallback<Args...>`，这是返回 `void` 的 C++20 回调容器。容器本身只能移动、不能复制；可以接收可复制的左值 callable，也支持 move-only 右值 callable。体积较小且移动不抛异常的目标使用内联存储。调用时将目标作为左值执行，异常向调用方传播；`Reset()` 释放目标，调用前应确保回调非空。TCP、UDP、DNS 保留各自的业务回调别名；接收订阅管理仍位于内部头文件 [`network/socket_subscription.h`](network/socket_subscription.h)。

网络头文件位于 `base/network/`，例如 `base/network/tcp_socket.h`；原来使用 `base/net/` 的 include 需要更新。原内部类型 `SocketCallback` 已提升为公开的 `base::MoveOnlyCallback`。

## DNS 解析

[`DnsResolver`](network/dns_resolver.h) 将主机名或数字 IP 解析为拥有自身数据的 `SocketAddress`，可直接用于 TCP/UDP 接口。默认 `AF_UNSPEC` 查询两种地址族，也可指定 `AF_INET` 或 `AF_INET6`。结果按地址族（IPv4 优先）、地址字节、scope ID、端口排序并去重；该顺序用于稳定展示，不表示连接优先级，也不实现 Happy Eyeballs 策略。

在 Executor 线程调用 `DnsResolver::Open(executor)` 创建解析器。非协程接口 `Resolve(host, port, callback, family)` 受理后立即返回 `StatusOr<RequestId>`；受理失败不会调用回调，受理成功则在同一 Executor 线程交付一次结果，包括取消结果。协程接口 `async_resolve(host, port, family)` 复用相同实现，只挂起调用协程。两者的完成结果均为 `StatusOr<std::vector<SocketAddress>>`。

每个解析器持有一个工作线程和有界队列，默认最多保留 64 个尚未交付的请求。可能阻塞的系统 `getaddrinfo` 在工作线程运行，保留系统 DNS/hosts 解析行为；EventLoop 仍可处理其他任务和 I/O。同一解析器内的查询串行处理，无需 Asio、自行编解码 DNS 报文或新定义地址类型。`NotFound` 表示未找到地址，`Unavailable` 表示系统解析失败，`ResourceExhausted` 表示队列或资源受限；原生解析错误码保留在错误信息中。

`Cancel(id)` 仅取消该尚未交付的请求。`Close()` 拒绝新查询并取消在途请求，必须等待 `WaitClosed()` 后才能销毁解析器或停止其 Executor；协程中应在 `base::coro::try_(...).finally(...)` 内 `co_await resolver->async_close()`。系统 `getaddrinfo` 无法被可移植地中断，因此取消和关闭需要等待正在执行的查询返回，不提供硬性超时保证。关闭 `BASE_ENABLE_COROUTINES` 后，非协程接口仍可使用。

[完整 DNS 示例](examples/dns_example.cc) 包含两种方式的创建、查询、错误处理与关闭流程。启用示例后，可运行 `base_dns_callback_example [host]` 或 `base_dns_coroutine_example [host]`（Windows 添加 `.exe`）；默认解析 `localhost`，端口为 443。

## 安全随机字节

[`FillSecureRandom()`](random.h) 使用操作系统的安全随机源填充可写的 `std::span<std::byte>`。可以在任意线程调用，无需创建 `Executor`。空缓冲区直接返回成功。调用失败时可能只写入了部分字节，应丢弃整个缓冲区。

下面的函数生成一个 16 字节的随机数，只有填充成功后才会返回结果。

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

## 网络监控

调用 `base::GetNetworkSnapshot()` 可同步获取本机网卡、IP 地址和路由。路由列表为空时，先检查 `ipv4_routes_available` 和 `ipv6_routes_available`，确认系统是否允许读取对应的路由表。该调用不探测互联网连通性。

需要持续观察变化时，使用 [`NetworkMonitor`](network/network_monitor.h)。`Start()` 成功返回前会同步交付首份快照。此后默认每两秒采样一次，网络变化、读取失败和恢复时都会通知。可通过 `NetworkMonitorOptions::poll_interval` 调整间隔。两次采样之间的短暂变化可能遗漏。

下面的程序打印初始网卡数量和后续更新，按回车键停止。主线程等待输入，`Invoke()` 将监控器的创建、启动和销毁安排在 Executor 线程执行。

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

`monitor->snapshot()` 读取缓存的快照。`Close()` 停止采样，`WaitClosed(callback)` 在当前回调退出后通知关闭完成。销毁监控器时会自动调用 `Close()`。

启用 `BASE_ENABLE_COROUTINES=ON` 时，也可以直接使用 `co_await monitor->async_wait_change()`，无需调用 `Start()`。首次等待启动采样并返回初始快照。同一时刻只允许一个等待者，两次等待之间仅保留最新结果。销毁监控器前调用 `co_await monitor->async_close()` 等待关闭完成。

## 编译与运行

在 `base` 仓库根目录执行以下命令。需要 CMake 3.19 或更高版本、启用异常的 C++20 编译器，以及提供 `std::format` 的标准库。标准库缺少 `std::format` 时，可安装 fmt 的 CMake 包并设置 `-DBASE_USE_FMT=ON`。测试、示例和微基准（`BASE_BUILD_BENCHMARKS`）默认关闭。

`BASE_ENABLE_COROUTINES` 默认开启。首次配置时，[cmake/corral.cmake](cmake/corral.cmake) 会联网下载固定版本的 corral 到 `coroutine/corral/`。离线构建可传入 `-DFETCHCONTENT_SOURCE_DIR_BASE_CORRAL=/path/to/corral` 指定已有的源码目录。两种方式都需要 Git 来检查[补丁](coroutine/README.md#patches)，并将缺少的补丁应用到构建目录中的头文件副本。设置 `-DBASE_ENABLE_COROUTINES=OFF` 后会跳过 corral，也不提供协程 API。

### API 说明

Socket 操作和析构均在所属 EventLoop 线程执行。发送数据借用到完成，接收结果包含借用视图；析构前必须 `Close()` 并等待 `WaitClosed()`，或在协程 finally 中等待 `async_close()`。详见 [TCP 设计与生命周期约定](docs/008-TCP实现与Socket公共层.md)，以及回调/协程两种 [TCP 示例](examples/tcp_example.cc)、[UDP 示例](examples/udp_example.cc)。

公共选项、能力和缓冲区类型位于 `network/socket_types.h`；`coroutine/coroutine.h` 提供 `base::coro` 名称，使用方可在自己的 `.cc` 中声明 `namespace coro = base::coro;`。独立客户端/服务端、TCP 拆包与粘包示例及性能实测见 [Socket 公共层与示例重构](docs/011-Socket公共层与示例重构.md)。

公开返回类型使用 `base::Status` / `base::StatusOr<T>`，分别包含 `base/status.h` / `base/statusor.h`。错误状态上调用 `StatusOr::value()` 抛出 `std::logic_error`；非法 `*` / `->` 始终终止进程。

回调直接传入转发引用接口：一次性 task 以右值调用保存的对象，可复用 timer 和 execution 以左值调用。右值进入具体节点时移动一次，可复制左值复制一次；支持 move-only 捕获，没有中间的类型擦除回调分配。

日志统一使用 `base/logging.h`。启动工作线程前，通过 `base::SetLogger()` 安装宿主实现的 `base::Logger`；未安装时关闭日志。注册操作不能与日志调用并发。`LOGT/D/I/W/E`、按调用点限频及仅输出一次的日志遵循 sink 过滤；CHECK/FATAL 即使没有 sink 也会终止进程。[示例 sink](examples/console_logger.h) 展示了接入方式。

检查使用 `base/check.h`。`BASE_CHECK` 和 `BASE_CHECK_EQ/NE/LT/LE/GT/GE` 在所有构建中生效；比较参数各求值一次，失败诊断包含两侧的值，成功路径不格式化。对应的 `BASE_DCHECK` 宏仅在 Debug 生效：定义 `NDEBUG` 后仍检查表达式类型，但不会求值。程序正常运行所必需的操作不能放在 `BASE_DCHECK` 表达式内。

检查支持流式附加信息，例如 `BASE_CHECK(ready) << "socket=" << fd` 或 `BASE_CHECK_EQ(actual, expected) << "packet size"`。流式表达式仅在检查失败时求值，禁用的 `BASE_DCHECK` 也不会求值。原始指针比较输出地址，包括字符指针；字符值会附带数字表示。未安装 logger、Error 日志被过滤或构造日志消息失败时，失败检查会向 `stderr` 输出兜底诊断。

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

### Android（NDK 交叉编译）

Android 使用 epoll 后端及 POSIX TCP/UDP 实现。先安装 Android NDK、CMake、Ninja 和 SDK Platform-Tools（`adb`），以下命令在 `base` 仓库根目录执行。示例目标为 `arm64-v8a`、API 26；请按应用和设备选择 ABI 与最低 API，并为不同 ABI 使用独立构建目录。这些是示例配置，不代表本库声明的最低 Android 版本。工具链参数见 [NDK CMake 官方说明](https://developer.android.com/ndk/guides/cmake)。

下面先为 Android 编译 fmt，再编译 base，兼容 libc++ 尚不支持 `std::format` 的 NDK。本机检查中，NDK r26b 未通过默认 format 检测，需要启用 `BASE_USE_FMT=ON`。可以使用已有的 [fmt 源码](https://fmt.dev/latest/get-started/)，或先获取一份：

```sh
git clone --depth 1 https://github.com/fmtlib/fmt.git build-android/fmt-src
```

**Windows 宿主机（PowerShell）**：将 NDK 路径替换为实际安装位置。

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

**Linux/macOS 宿主机（Bash）**：使用相同的目标配置。

```bash
android_ndk='/path/to/Android/Sdk/ndk/<version>'  # 替换为已安装的 NDK 路径。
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

产物包括 `build-android/arm64/libbase.a` 和 `build-android/arm64/examples/` 下的 Android 可执行文件；协程支持仍默认开启。如果 NDK 已通过 `std::format` 检测，可以跳过 fmt 构建，将两个 fmt 参数替换为 `-DBASE_USE_FMT=OFF`。不要给 Android 目标链接宿主机版本的 fmt 库。

连接 ABI 匹配的设备或模拟器并授权 USB 调试后，可运行回环示例；下面命令适用于两种 shell：

```sh
adb shell mkdir -p /data/local/tmp/base
adb push build-android/arm64/examples/base_event_loop_example /data/local/tmp/base/
adb shell chmod 755 /data/local/tmp/base/base_event_loop_example
adb shell /data/local/tmp/base/base_event_loop_example 100
```

上述独立可执行示例使用 `c++_static`，无需单独推送 `libc++_shared.so`。集成 APK/JNI 时，通过 `add_subdirectory` 引入 base、链接 `base::base`，并与应用统一 ABI、API 和 [C++ 运行时配置](https://developer.android.com/ndk/guides/cpp-support)；使用 `c++_shared` 时还要打包该运行库。开启 `BASE_BUILD_TESTS=ON` 可编译 Android 测试程序，但宿主机 `ctest` 无法直接执行它们，需通过 `adb` 部署或配置交叉编译运行器。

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

示例在等待期间保留 `task` 句柄。延迟到期后，回调打印 `hello from base` 并设置退出标志。构造不绑定线程：在工作线程调用 `Bind()` 成功后才能投递任务；停止生产者、完成 I/O 清理后，在该线程调用 `Close()`。未绑定或已关闭的对象在所有并发访问结束后可由其他线程析构。只允许绑定一次，`CheckOwner()` 在 Debug 构建中断言线程归属，不隐式绑定。Release 构建下，定时器及任务的 owner 专属操作、普通 socket I/O 和协程挂起仍要求调用方遵守线程归属约定；关闭、排空和析构检查继续保留。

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
  worker.Start();  // 工作线程的 EventLoop 初始化完成后返回。
  worker.Post([] { /* 异步执行任务 */ });
  const int result = worker.Invoke([] { return 42; });
  worker.Stop();  // 关闭投递，执行已接收的普通任务后退出。
  worker.Join();

  base::Executor current("main-loop");
  current.Run([&] { current.Stop(); });  // 当前线程驱动循环，不创建工作线程。
  return result == 42 ? 0 : 1;
}
```

每个 Executor 只能通过 `Start()` 或 `Run(callback)` 启动一次。它持有未绑定的 EventLoop，由实际运行线程绑定和关闭。`Run` 在初始化完成后，由事件循环执行普通或协程入口，并持续驱动直到退出；入口返回不会自动停止循环。`event_loop()` 只能在所属线程访问，退出驱动循环应使用 Executor 的生命周期接口。

`Post`、`Invoke` 和 `Spawn` 要求 `Start()` 已成功，或处于 `Run` 运行期间。Debug 构建中，启动前及停止后的调用抛出 `std::logic_error`，空回调抛出 `std::invalid_argument`；Release 构建省略这些前置条件检查，由调用方保证正确使用。不再提供启动前暂存队列。`Post` 直接转发到 EventLoop，不获取 Executor 的锁；跨线程队列同步仍由 TaskProcessor 负责。

`Stop()` 立即关闭投递，排空已接收的普通任务，并等待协程根任务及其子任务结束；协程等待的定时器也会等待，普通延迟任务则不保证执行。`Shutdown()` 关闭投递，在当前一轮 EventLoop 完成后取消协程；已进入本轮快照的回调仍可能执行，后续轮次的 Executor 普通任务会取消。必要的 EventLoop 完成通知继续处理，直到 Nursery 关闭。取消是协作式的，不支持取消的等待可能延迟退出。两者都不会中断正在执行的回调。`Join()` 只等待结束，不请求退出，也不能在回调中调用。析构执行 `Shutdown()` 并等待退出；需要排空时，应显式调用 `Stop()` 再 `Join()`。

`Post` 保存回调时右值移动一次、左值复制一次，支持 move-only 捕获，并沿用 EventLoop 的右值调用约束；仅提供 `operator() &` 的对象由调用方适配。`Invoke` 同步借用回调，可直接调用的对象不发生复制或移动，修改其内部状态会作用于原对象；const 对象需要非 const 调用时会创建一个局部副本。同线程直接执行，跨线程通过 `packaged_task` 和 `future` 传递结果或异常；原回调的所有权及析构仍归调用方。被取消的同步调用会收到带有 `broken_promise` 的 `std::future_error`。`Post` 回调未捕获的异常会停止循环，并在清理后通过 `Join()` 或 `Run(callback)` 重新抛出。停止后不得继续投递；使用 Executor 投递接口期间，不得直接停止或关闭其持有的 EventLoop。

`Start`、`Run`、`Join` 和析构须由调用方串行执行。运行期间支持多个生产者并发投递。调用 `Stop`、`Shutdown` 或析构前，必须先停止生产者，并等待所有 `Post/Invoke/Spawn` 调用返回；不要求已投递的异步任务执行完毕。回调主动停止循环或通过未捕获异常退出时，也须遵守这一约定。Debug 的 `running_` 检查仅诊断未运行时的调用，不保护与关闭并发的投递。不要在自身回调中销毁 Executor。线程名称设置受操作系统限制；`Run(callback)` 会设置调用线程名称，退出时不恢复。

Executor 使用现有 logging 模块：Info 记录构造、析构、等待线程退出、启动请求、循环就绪/退出及首次 Stop/Shutdown 请求；Error 记录循环失败。日志包含线程名称和 Executor 地址，需在启动任务前安装 logger 才会输出。

## 协程 API

链接 `base::base` 会传递 `BASE_ENABLE_COROUTINES=1` 或 `0`，所有调用方须使用一致配置。应用通过 `base::coro` 使用公开协程类型；`base/executor.h` 已包含对应声明。以下 API 仅在启用时声明；使用说明和取消约束见 [coroutine/README.md](coroutine/README.md)。

```cpp
#include "base/executor.h"

#if BASE_ENABLE_COROUTINES
base::coro::Task<void> Work(base::Executor& executor) {
  co_await executor.WaitFor(base::TimeDelta::FromMilliseconds(10));
  const auto deadline = executor.event_loop().clock().Now()
      + base::TimeDelta::FromMilliseconds(10);
  co_await executor.WaitUntil(deadline);
  co_await executor.Yield();
}

int main() {
  base::Executor executor;
  executor.Start();
  executor.Spawn(Work, std::ref(executor));
  executor.Stop();
  executor.Join();
}
#endif
```
