# base Socket 与协程支持设计方案

更新日期：2026-12-12。本文保留原有设计细节，并按当前代码同步 TCP、UDP、公共 Socket 层及协程接口。第 13 节是验收准则，不代表其中所有场景都已完成验证；实际测试与 CPU 结果以对应验证记录为准。代码片段为接口或成员节选，完整定义以所链接的头文件为准。

## 1. 建议方案

base 已提供 `UdpSocket` 和 `TcpSocket`，由现有 `Executor` 驱动，复用 `EventLoop` 的 epoll、IOCP、kqueue 和 Windows WFMO 后端。同一个 socket 同时提供回调与 corral 协程 API，调用时按需选择，同一协议的两套 API 共用收发、取消和缓冲区管理，不设置 socket 级别的使用模式。UDP 保留数据报与批次语义，TCP 提供连接、监听、字节流收发和半关闭；详细 TCP 设计见第 7 节。

生命周期采用显式关闭契约：两个派生类分别持有固定接收数组与各自原生操作成员，UDP 另有 Storage；关闭完成后才允许析构。协程通过 `coro::try_/finally` 完成异步清理，回调所有者等待关闭通知；不增加独立 UdpSocketContext 或 Executor 自动关闭登记表。

CPU 开销是回调和协程两套 API 共同的设计与验收要求。两者共用收发路径，分别测量固定负载下的 CPU 成本和空闲开销；不能以提高吞吐、减少实际收包或增加延迟代替降 CPU，也不能只验证其中一种用法。

参考分工如下：

- **Google QUICHE**：报文元数据、批量读写、GSO 分组条件、部分发送和写阻塞处理。
- **MsQuic**：Windows overlapped I/O、USO/URO 探测、接收批次与缓冲区回收、关闭期间保留未完成操作。
- **当前 base**：线程归属、任务与定时器、原生事件分发、Status、地址类型、BufferPool、corral 接入。

不引入 Asio，不复制 QUICHE/MsQuic 的 worker、事件循环或 QUIC 协议层。避免建立第二套调度系统，也不增加 `runtime` 命名的模块。

当前范围是 **UDP 与 TCP Socket**。公共 `Socket` 已承担地址、句柄初始化、选项、线程检查及最终关闭通知；协议收发保留在具体派生类。DNS、TLS、连接池、额外的可靠 UDP 协议和 QUIC pacing 不属于本模块。

## 2. 调研基线与当前能力

本方案基于设计时检查的代码快照，而非假设两个上游库的最新版本与该快照一致；本地路径及外部项目标识已省略：

| 对象 | 本地基线 | 说明 |
| --- | --- | --- |
| 当前 base | 当前仓库的 base 模块 | 本次 socket 设计的集成目标 |
| 外部参考 | [Google QUICHE](https://github.com/google/quiche)、[Microsoft MsQuic](https://github.com/microsoft/msquic) | 链接提供公开源码入口，不表示上游当前版本与设计时检查的快照完全一致 |

### 2.1 当前 base 可以直接复用的部分

| 现有模块 | 能力 | 本次用法与限制 |
| --- | --- | --- |
| `Executor` | `Post/Invoke/Spawn`、`Current/IsCurrent`、启停与 nursery 取消 | 负责线程与任务；保留当前跨线程投递锁及 `Start(bool)` 行为 |
| `EventLoop` | `RegisterSocket/UnregisterSocket/RearmSocket/ArtificiallyNotifyEvent` | POSIX/WFMO 就绪驱动；通知本身不读取 payload |
| `IocpEventLoop` | `AssociateHandle`、`NativeCompletion`、原生完成分发 | 实现 Windows 原生 UDP 异步收发；同一 socket 不混用 readiness 注册 |
| `Timer/PostDelayedTask` | 所属线程上的定时任务 | 仅用于超时及有界重试，不用定时轮询检查可读可写 |
| `network/SocketAddress/IpAddress` | IPv4/IPv6 地址值、原生地址转换及 IPv6 scope ID | TCP/UDP 共用；实际绑定端口由 Socket 查询 |
| `BufferPool` | 所属线程字节池 | 当前 socket 接收不使用它，直接持有固定数组；其它业务仍可独立使用 |
| `Status/StatusOr` | 通用错误表达 | 复用错误分类；按需保留 socket 原生错误码 |
| corral / `base::coro` | 自定义 awaiter、结构化取消、nursery | 实现 socket awaiter，不新增 `use_awaitable/use_future/use_promise` token 系统 |
| `base::this_coro::executor` | 当前执行线程上的 Executor 引用 | 用于协程内部创建和使用 socket，不替代 socket 固定的归属关系 |

现有 `Executor::event_loop()` 仍然是 **public、仅允许所属线程访问**，并非 private。当前 `IsCurrent()` 还支持同一线程上嵌套 Executor 的判断。方案不借此调整这些接口；若以后收紧访问权限，可单独增加 `UdpSocket` 友元。

当前 [SocketAddress](../network/socket_address.h) 已提供原生 sockaddr 双向转换和 IPv6 scope ID。当前 `EventLoop` 没有统一的 socket 操作关闭登记机制；通过“关闭完成后才能析构”的契约管理资源，不为 socket 新增自动托管关闭登记，具体见第 10 节。

### 2.2 从两个参考实现中取什么

| 参考实现 | 实际观察 | 本方案采用 | 不直接移入 |
| --- | --- | --- | --- |
| QUICHE `QuicUdpSocketApi` | 以 buffer span 和 packet-info 有效位传递地址、ECN、TTL、时间等信息 | 独立的 Datagram/PacketInfo 数据模型、元数据缺失可见 | QUIC 专用类型、日志宏、absl 依赖 |
| QUICHE `QuicPacketReader` | 复用接收数组，再向协议层逐包派发；所检查实现使用 loop clock 采样接收时间 | 复用缓冲区、批量读取后传递视图 | 把批次时间声称为逐包内核时间戳 |
| QUICHE batch writers | sendmmsg 和 GSO 是独立实现；GSO 检查地址、包长、ECN、发送时间等条件 | 批量发送与分段卸载分开建模 | QUIC pacing、默认按 QUIC MTU 限制通用 UDP |
| Socket 就绪适配 | 处理 ET/LT、读到阻塞、按需可写通知；Windows ENOBUFS 有退避重试 | 就绪处理与 ENOBUFS 经验 | 无限制读循环，以及把参考实现的平台编译条件直接作为 base 能力判断 |
| MsQuic `quic_datapath.h` | 收包链、route/metadata、显式归还接收数据 | 元数据及批内多个报文视图 | 接收池/租约模型、RSS 分区、QUIC connection context、raw datapath |
| MsQuic Linux datapath | recvmmsg/sendmmsg、GSO/GRO 探测、运行中降级 | 编译检测 + socket 配置 + 实际运行反馈 | io_uring/XDP、多核 worker 池 |
| MsQuic Windows datapath | 扩展函数查询、USO/URO 探测、OVERLAPPED 上下文与引用保护 | 原生 IOCP 完成及取消后延迟释放 | 整个 MsQuic datapath 的对象和线程模型 |

MsQuic 有自己的 execution/datapath，并不能直接替换成一个公共 UDP 对象。**本次参考其实现，不承诺把 MsQuic 的实际传输通道改接到 base::UdpSocket。** 后续如需替换，必须单独评估 MsQuic datapath 边界。

## 3. 架构图与公共层

下面保留原有 **UDP 详细架构图**，不把它误标为 TCP 架构。图中的 Standalone Asio 已替换为当前 `base::Executor + EventLoop`。平台分支同时包含数据 I/O 与完成方式；Generic 表示回退策略，不是新增一个 OS 后端。图内“recvmmsg 后续分区优化”在当前实现中已落地，启用条件见第 8.1 节。

![base UDP Socket 架构图](images/udp-socket-architecture.png)

图中的箭头表达依赖与调度关系，不表示每个报文都要经过一次 `Executor::Post`。所属线程上的 I/O 完成直接进入 socket 操作完成逻辑；跨线程入口才通过 `Post/Invoke/Spawn`。

当前公共层与两个协议的分工如下；TCP 细节在第 7 节展开：

| 层次 | 当前职责 |
| --- | --- |
| `Socket` | `PlatformOpen(Type::kTcp/kUdp)`、公共选项、地址、句柄、线程检查、`Bind/Close` 入口、`WaitClosed/closed/capabilities` |
| `UdpSocket final` | 数据报校验、批量与卸载、Storage、UDP 发送/接收及取消 |
| `TcpSocket final` | Connect/Listen/Accept、部分读写、EOF、ShutdownWrite、连接与接受操作的取消 |
| 通用回调 | `base::MoveOnlyCallback` 提供只移动的回调存储，独立于网络模块 |
| 公共内部辅助 | `SocketOperationQueue/SocketOperationCache`、`SocketSubscription`、Windows 原生完成保护 |
| 协程辅助 | `SocketAwaiter<Result>` 保存结果与 continuation，`SocketCloseAwaiter<SocketType>` 共享关闭排空；协议 awaiter 保留各自取消和结果语义 |

`Socket` 不提供通用虚拟 Send/Receive，也不拥有接收 payload；其析构为 protected，调用方持有具体 `unique_ptr<UdpSocket/TcpSocket>`。`Bind/Close` 为虚函数，具体 final 类型调用可去虚化。发送、接收、Pump 和协议状态机仍按具体类型编译，不为减少代码行数增加逐包虚调用。

## 4. 目录和构建安排

Socket 相关实现集中在 `base/network`；协程适配仍放在 `base/coroutine`：

```text
base/
  move_only_callback.h                    # 通用只移动回调
  network/
    socket.h / socket.cc                   # 公共句柄、地址、选项与关闭通知
    socket_types.h                         # Buffer、传输结果、选项与能力
    socket_address.h / socket_address.cc   # IPv4/IPv6 与原生地址转换
    socket_queue.h                         # SocketOperationQueue/Cache
    socket_subscription.h / socket_completion.h # 订阅与原生完成辅助
    udp_socket.h / udp_socket.cc           # UDP 公共接口及操作管理
    udp_socket_posix.cc / udp_socket_win.cc # mmsg、卸载、IOCP/WFMO
    udp_packet.h / udp_send_batch.h        # 数据报模型与内部聚合算法
    tcp_socket.h / tcp_socket.cc           # TCP 连接、监听与字节流
    tcp_socket_posix.cc / tcp_socket_win.cc # 非阻塞 I/O 与 Winsock 扩展
  coroutine/
    socket_awaiter.h                       # 公共等待结果和关闭排空
    udp_awaiter.h / udp_awaiter.cc         # 单包发送、批量发送、接收
    tcp_awaiter.h / tcp_awaiter.cc         # 连接、接受、发送、接收
    coroutine.h                           # base::coro 门面
    corral/                               # 继续由现有 CMake 获取
  tests/
    udp_socket_test.cc
    tcp_socket_test.cc / socket_test.cc
  examples/
    udp_example.cc / tcp_example.cc        # 本地回调/协程示例入口
    socket_endpoint_main.cc               # 独立客户端/服务端入口
    network/
      udp_client.h / udp_client.cc
      udp_server.h / udp_server.cc
      tcp_client.h / tcp_client.cc
      tcp_server.h / tcp_server.cc
      socket_owner.h / example_runner.h
      message_framer.h / message_framer.cc # TCP 应用层消息分帧
  benchmarks/
    udp_socket_benchmark.cc / tcp_socket_benchmark.cc
    udp_socket_alignment_benchmark.cc
  docs/
    003-base-socket设计方案.md              # 本文，随 base 库维护
```

以上为当前目录。平台差异直接放在对应 `.cc` 中，由 CMake 按平台选择；不另设 `udp_socket_backend.h` 或虚拟 backend 工厂。两个协议分别以私有 `Platform` 保存稳定地址的原生操作记录，Windows 的 IOCP 与 WFMO 实现在同一协议 `_win.cc` 中。

TCP/UDP 属于 base 核心功能，没有独立启用开关。协程 API 与源文件受 `BASE_ENABLE_COROUTINES` 控制，使用 `#if BASE_ENABLE_COROUTINES`；该 CMake option 默认 ON，由 `cmake/corral.cmake` 获取 corral 到 `coroutine/corral`。OFF 时保留回调 API，不编译协议 awaiter、不要求或下载 corral。项目要求 C++20。

当前 mmsg 编译分支限制为 Linux，Android 另要求 API level ≥ 21；卸载代码还检查 SDK 相关常量，打开 socket 时探测系统支持并在实际失败时降级。没有 mmsg 的构建仍使用 recvmsg/sendmsg。Android 的 NDK/API 与真机兼容性仍需独立验证，不能由 Linux 测试推导。测试、示例和基准分别归入 `base/tests`、`base/examples`、`base/benchmarks` IDE 文件夹。

## 5. 公共数据模型

### 5.1 每项代表一个 UDP 数据报

`Datagram` 表达一个逻辑数据报，包含 payload、远端地址及可选发送元数据。一个数据报可由多个 iovec 组成；scatter/gather 仍然只有一个 UDP 数据报，不等于 SendBatch。

`ReceiveBatch` 是不拥有内存的批次 view，引用 socket 内部 Storage 中的 `ReceivedDatagram` 数组。每项 payload 指向同一块固定 receive_buffer 的相应区间。GRO/URO 合并数据在内部恢复为多个逻辑数据报视图，应用不需要自己切分；保存或移动批次不会延长数据有效期。

| 类型/字段 | 约定 |
| --- | --- |
| `Datagram` | 发送 payload 视图、peer、可选 source IP/interface/TOS/TTL |
| `ReceivedDatagram` | 一个逻辑数据报的 payload 视图、peer、PacketInfo、截断标记 |
| `PacketInfo.local_address` | 接收目的地址与实际绑定端口；绑定 wildcard 时不能拿 wildcard 代替真实目的 IP |
| `interface_index` | 单独表达收发网卡；IPv6 scope ID 必须保留 |
| `tos` | 可选 8 位值，含 DSCP 与 ECN；未获得时为空，不伪装成 0 |
| `hop_limit` | 可选值，映射到 IPv4 TTL / IPv6 Hop Limit |
| `dispatch_time` | EventLoop 单调时钟采样，标明可能同批共享 |
| `kernel_receive_time` | 可选时间值，附时钟域；不能直接当作 base::Timestamp 使用 |
| `drop_counter` | 内核可提供时的计数快照；注明累计/回绕语义，不当作精确逐包丢包结论 |
| `payload_truncated/control_truncated` | 数据/辅助数据截断分别可见，不能把残包交给协议层当完整包 |

零长度 UDP 报文是合法报文，不能解释为连接 EOF。配置区分“逻辑数据报容量”和“GRO/URO 接收块容量”，不能因为应用通常收 1200 字节 QUIC 包，就把通用 UDP 上限设为 1200/1500 字节。

### 5.2 C++ 类型定义

以下为 [network/udp_packet.h](../network/udp_packet.h) 中的数据类型节选；共用的 `ConstBuffer/MutableBuffer`、`SocketTransferResult`、`SocketOptions` 和 `SocketCapabilities` 定义在 [network/socket_types.h](../network/socket_types.h)。它们不依赖 corral，回调和协程共用。`PacketInfo` 专门描述接收信息；发送参数直接放在 Datagram 中，不让调用者填写接收时间、丢包计数等无意义的发送字段。

```cpp
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "base/network/socket_address.h"
#include "base/timestamp.h"

namespace base {

// 借用只读字节，不拥有内存。一个缓冲区不一定是一个数据报。
using ConstBuffer = std::span<const std::byte>;

struct Datagram {
  // 按顺序拼接成一个 UDP 数据报，不是多个数据报。
  // 既借用描述符数组，也借用各描述符指向的 payload。
  std::span<const ConstBuffer> buffers;
  SocketAddress peer;

  // 未指定时，沿用 socket 配置或由 OS 选择。
  // 仅指定源 IP，源端口使用 socket 的绑定端口。
  std::optional<IpAddress> source_address;
  std::optional<uint32_t> interface_index;
  std::optional<uint8_t> tos;        // 高 6 位 DSCP，低 2 位 ECN。
  std::optional<uint8_t> hop_limit;  // IPv4 TTL / IPv6 Hop Limit。
};

struct PacketInfo {
  struct KernelTimestamp {
    enum class ClockDomain {
      kSystemRealtime,   // 系统实时时钟，Unix epoch 起算。
      kSystemMonotonic,  // OS 单调时钟，起点按该平台时钟定义。
    };

    ClockDomain clock_domain = ClockDomain::kSystemRealtime;
    int64_t nanoseconds = 0;
  };

  // 实际目的 IP + socket 绑定端口；缺少可靠目的 IP 时为空。
  std::optional<SocketAddress> local_address;
  std::optional<uint32_t> interface_index;
  std::optional<uint8_t> tos;
  std::optional<uint8_t> hop_limit;

  // 使用当前 EventLoop 的时钟域，每个交付数据报都会填写。
  // 可在同一分发批次内共享，默认值仅表示尚未填充。
  Timestamp dispatch_time = Timestamp::Zero();
  std::optional<KernelTimestamp> kernel_receive_time;

  // socket 级内核累计丢包计数快照，不是当前包的丢包数。
  std::optional<uint32_t> drop_counter;

  // 此数据报是否由 GRO/URO 合并接收块切分得到。
  // 为 true 时，其内核时间和其它元数据可能与同块报文共享。
  bool from_coalesced_receive = false;
};

struct ReceivedDatagram {
  // 一个逻辑 UDP 数据报的连续字节视图，指向 socket 的 receive_buffer。
  ConstBuffer payload;
  SocketAddress peer;
  PacketInfo info;

  bool payload_truncated = false;
  bool control_truncated = false;

  // 若能确定，记录截断前的逻辑 UDP payload 长度，不含协议头。
  // 完整报文等于 payload.size()；截断且 OS 未提供总长时为空。
  std::optional<size_t> original_payload_size;
};

// 借用 Storage 的描述符数组，既不拥有描述符，也不拥有 payload。
// 可复制；复制、移动或销毁都不控制 socket 何时开始下一次接收。
class ReceiveBatch {
 public:
  ReceiveBatch() noexcept = default;
  explicit ReceiveBatch(std::span<const ReceivedDatagram> packets) noexcept
      : packets_(packets) {}

  std::span<const ReceivedDatagram> packets() const noexcept { return packets_; }
  bool empty() const noexcept { return packets().empty(); }
  size_t size() const noexcept { return packets().size(); }

 private:
  std::span<const ReceivedDatagram> packets_;
};

}  // namespace base
```

这些是公共数据结构定义；Storage 和固定接收数组的私有定义见第 5.3 节，不向用户暴露平台消息结构。SocketAddress 已保留 IPv6 scope ID，不能用 interface_index 字段替代地址本身必须保留的 scope 信息。

字段使用约定：

- `Datagram.buffers` 的长度和为一次发送的 UDP payload 长度。空数组或长度和为 0 表示发送一个零长度数据报；与空 SendBatch（没有任何数据报）不同。入队前检查长度求和溢出、平台限制和地址族匹配。
- `ConstBuffer` 保持 payload 的 const 属性。现有 `base/iovec.h` 中 iov_base 是可写指针，不直接将它用作发送公共数据类型；平台适配层转换描述符，不能因此修改 payload。
- source_address/interface_index 都是显式约束，不能满足时返回错误；IPv6 scope 和指定网卡冲突时拒绝提交。显式 tos/hop_limit 不支持时也返回错误，不默默忽略；未指定时使用默认配置。发送源地址不允许覆盖绑定端口。
- `optional` 为空表示信息不可得或没有指定；值为 0 不等于为空。例如接收 tos=0 表示已知该包没有设置 DSCP/ECN，不能与未返回 TOS 混淆。
- 接收 peer 必须有效；无法可靠解析来源的原生结果不作为正常 ReceivedDatagram 交付。缺少辅助数据时，仅设置实际可得字段，control_truncated 必须保留；不拿 wildcard 绑定 IP 填充 local_address。
- `KernelTimestamp` 仅接收可以明确转换到上述时钟域及纳秒单位的时间。原始网卡计数等无法转换的值不强塞进此字段；即便标为 OS 单调时钟，也不能直接与 EventLoop 的 Timestamp 相减。from_coalesced_receive 是来源标记，不能据此推导独立逐包到达时间。
- drop_counter 是可选的 32 位累计快照，同一 socket 的连续样本可按模 2^32 求增量；跨 socket/重建后不可比较，多次回绕无法靠两个样本恢复。当前不将其它不同含义的丢包统计混入此字段。
- payload_truncated 为 true 时，payload 只是保留下来的前缀；control_truncated 为 true 时，部分元数据可能缺失。应用需要完整报文时应丢弃残包；无法安全恢复 GRO/URO 分段边界的异常接收块由适配层报错/计数并丢弃，不伪造 ReceivedDatagram。
- ReceivedDatagram 可按值复制，地址和元数据复制为独立值，payload 仍借用 receive_buffer。ReceiveBatch 的复制或移动只复制 span，不复制描述符或字节，也不延长有效期。具体失效时机见第 5.3 节。

例如，两个 buffer 发送为一个数据报，而两个 Datagram 才组成两个数据报：

```cpp
// header/payload 是已存在的 ConstBuffer，peer 是目标 SocketAddress。
ConstBuffer parts[] = {header, payload};
Datagram packet{.buffers = parts, .peer = peer};

// 在所属 Executor 的协程中使用；结果类型为 DatagramSendResult。
auto result = co_await socket.async_send(packet);
// 完成或取消确认前，header/payload 对应的字节必须保持有效。
```

### 5.3 Storage 与固定接收缓冲区

**每个 UdpSocket 只有一块 `std::array<std::byte, 65535>` 接收数组和一个 Storage。** `receive_buffer_` 保存真实字节；Storage 保存当前接收结果的描述符。二者直接作为 UdpSocket 的成员，socket 禁止移动，关闭完成之前由调用方保持存活。不单独建立 UdpSocketContext、UdpReceivePool 或接收租约。TCP 同样有一块固定数组，但返回字节流 view，不使用 UDP Storage。

![固定接收 buffer、Storage 与报文 view 的关系](images/udp-receive-storage.png)

以下是 UdpSocket 的接收相关成员示意，与第 6 节公共 API 属于同一个类；不展开发送队列和平台原生请求成员。没有另一层独立生命周期对象：

```cpp
// 私有定义；需要 <array>，以及上一节 udp_packet.h 中的类型。
namespace base {

class UdpSocket final : public Socket {
 public:
  ~UdpSocket() noexcept;  // 检查已关闭并排空，不在析构中等待。
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;
  UdpSocket(UdpSocket&&) = delete;
  UdpSocket& operator=(UdpSocket&&) = delete;

 private:
  UdpSocket(EventLoop& loop, const SocketOptions& options);  // 通过 Open 创建。
  // 这是本实现的描述符容量上限，不是 OS 的分段数保证。
  static constexpr size_t kMaxReceivedDatagrams = 64;

  struct Storage {
    std::array<ReceivedDatagram, kMaxReceivedDatagrams> packets;
    size_t count = 0;

    ReceiveBatch View() const {
      return ReceiveBatch({packets.data(), count});
    }

    // 仅在上一轮数据已不再允许访问、且无旧 I/O 写入时调用。
    void Clear() {
      // 下一轮会完整覆盖每个对外可见项，无需逐项再次清零。
      count = 0;
    }
  };

  std::array<std::byte, 65535> receive_buffer_;
  Storage storage_;

  // 省略订阅、单次等待者及 dispatch_depth_/pumping_ 等重入保护成员。
  // 当前是否存在原生接收请求由平台操作记录判断，没有 socket 使用模式。

};

}  // namespace base
```

这里保留 Storage 名称，但把它收敛为“当前接收结果的描述符存储”，不再是 ReceiveBatch 私有的租约对象。它只有描述符数组及有效数量，不含字节数组、块编号、空闲列表或 shared_ptr。65535 字节是本方案的用户态接收容量，不等于 SO_RCVBUF 内核队列容量，也不是对任意协议/报文尺寸的承诺；容量之外的结果按截断规则处理。

| 结构/成员 | 是否保存真实 payload | 与固定数组的关系 |
| --- | --- | --- |
| `UdpSocket::receive_buffer_` | **是** | OS 直接写入这块数组，后续接收可覆盖 |
| `UdpSocket::storage_` | 否 | 存放当前数据对应的描述符，和 receive_buffer_ 是并列成员 |
| `Storage::packets[i]` | 否 | 地址/元数据按值保存；payload 指向 receive_buffer 内的有效区间 |
| `Storage::count` | 否 | 标识 packets 数组中本批有效的项数 |
| `ReceiveBatch` | 否 | span 指向 Storage 的前 count 个描述符 |
| `PacketInfo` | 否 | 保存元数据，不持有 receive_buffer |
| `Datagram` | 否 | 发送用借用描述符；可指向接收字节，但必须保证发送完成前不被覆盖 |

例如收到一个 1200 字节数据报时，OS 写入 `receive_buffer_[0..1200)`，Storage 的 packets[0].payload 指向该区间，count 为 1。用户拿到的 ReceiveBatch 只指向 packets[0]，整个过程没有 payload 拷贝。

若一次 GRO/URO 完成得到三个逻辑数据报，则三个 payload 分别指向同一数组中的三个区间，Storage 的 count 为 3。分段数量必须先验证不超过 64，再填写数组；超过上限时返回接收错误，不能越界或静默少交付。当前不会因合并结果解析错误自动扩大数组或切换接收池，应用按接收错误处理；平台能力启用失败另按 Auto/Required 策略处理。

**数据有效期是接口契约，不由 ReceiveBatch 析构控制：**

- 回调接收：从进入 OnReceiveBatch 到该回调返回有效。期间不清空 Storage、不再次写入 receive_buffer；即使回调中 Close，也要保留当前数据至回调退出。返回后保存的 batch/view 即视为失效，不能等下一包到了才停止使用。
- 协程接收：await 返回成功后有效，直到下一次接收操作被接受并开始登记，或 socket 开始 Close/销毁，以先发生者为准。只构造下一次 awaiter 不启动接收；操作因并发冲突被拒绝也不覆盖旧数据。
- 下一次接收可以来自同一个协程，也可以来自其它消费者或 StartReceive。保存旧 batch、复制 ReceivedDatagram 或用 std::move 都不能阻止覆盖；业务必须自行串行安排消费者。
- 协程处理当前数据期间，不自动预投递下一次接收。下一次被接受的接收即使最终失败，旧 view 也已失效，不能继续依赖原内容。
- 需要跨线程、交给并行任务或跨越下一次接收保存数据时，显式复制 payload。只复制元数据不会复制 payload。

**一次接收的流程：**

1. 检查没有未退休的接收请求、没有正在执行的接收回调。接受新的接收后，使上一轮 view 失效并 Clear Storage。
2. 原生请求指向 receive_buffer.data() 和可写容量；Windows 首版最多一个在途 receive。原生地址、长度、control buffer 及 OVERLAPPED 是独立、正确对齐的成员，不占用或复用 payload 字节作为对象存储。
3. 请求完成后先确认 OS 已不再写入该区域，再填写 Storage 中的描述符。传给用户的 payload 长度只能是本次有效长度，不能包含未初始化或上一轮遗留字节。
4. 回调方式交付 storage.View()，回调返回后才允许下一轮接收。协程方式恢复等待者，此后等待新的 async_receive_batch，不自行覆盖数据。
5. 恢复协程可能立即发起下一次接收，因此完成入口在恢复后不能继续读写上一轮 Storage。若原生完成节点尚不能复用，新操作可先登记，待旧完成分发退出后再提交 OS 请求，不重入使用同一 OVERLAPPED。

StartReceive/async_receive_batch 在接收回调内部的重入调用返回 FailedPrecondition；StopReceive 和 Close 可以在回调里调用，但不能清掉正在交付的 Storage。StopReceive 若还在取消原生请求，必须等旧请求退休后才接受新接收，不能在同一数组上叠加两个写入者。

默认使用整个数组完成单消息接收；未启用合并接收时，ReceiveBatch 通常只有一项。当前 Linux recvmmsg 已支持将同一数组切成互不重叠的区域，实际槽数为 `min(receive_batch_size, 65535 / max_receive_packet_size)`，最多 16 槽。例如显式设为 1472 字节、16 槽后使用批量接收；默认 65535 字节只有一槽，保持 recvmsg。切分降低单条消息容量，只有调用方明确接受对应截断风险时启用；GRO/URO 要求完整单槽配置。

固定数组不需要每轮 memset 清零；复用时重置描述符和原生输入输出字段，仅交付实际写入范围。UdpSocket 创建后禁止搬迁；Close 后仍有 native I/O 或正在执行的回调时，调用方必须保留整个 UdpSocket，不能提前析构。ReceiveBatch 自身不延长 socket 生命周期，不能依靠一个旧 view 在关闭后访问数据。

### 5.4 所有权与背压

排队发送 API 采用 **借用 payload + 明确完成通知**；立即单包 Send 则仅在调用期间借用：

- 入队成功后，payload 必须保持有效且不可修改，直到完成回调或 awaiter 完成/取消确认。
- 回调式 Send/SendBatch 在调用期间复制必要描述符和元数据，包括 Datagram 数组及每项 buffers 数组；调用返回后这些描述符数组可以离开作用域，底层 payload 不可以。
- 协程式 async_send/async_send_batch 构造 awaiter 时借用输入，在 await_suspend 登记操作时复制描述符；因此保存 awaiter 后稍晚再 co_await 时，输入描述符与元数据必须活到登记完成。未开始 await 就销毁 awaiter 不启动操作，也不取得 payload 所有权。两种接口的 payload 都必须保留至操作完成或取消确认。
- 入队失败没有完成回调，也不保留任何借用；返回明确错误。
- 为批次数和待发送字节数设上限，超过上限立即拒绝，不建立无限队列。当前协程也返回资源不足结果，不偷偷增加一层无界等待。

接收不使用租约和每批 shared_ptr；每个 socket 的 payload 内存固定为 65535 字节，另有固定描述符与原生操作所需的存储。业务没有发起下一次协程接收时，新到数据暂留内核队列，队列满可能丢包；回调连续接收也必须先处理完当前回调。不能通过无限用户态排队掩盖处理不及时。

回调中如果要异步发送收到的数据，回调返回前必须将 payload 复制到持续存活至发送完成的独立存储中；只捕获 ReceiveBatch 不够。协程可以先 await 发送完成，再发起下一次接收，直接借用同一块数组；期间其它消费者也不能启动接收。

关闭完成需要 OS 操作、已接受操作通知和正在执行的回调全部退休，不等待 ReceiveBatch 对象析构。所有 view 都必须遵守第 5.3 节有效期；取消/关闭过程中仍被发送操作或 OS 借用的内存需要保留到确认完成，不能因为公共 view 已失效就提前销毁 UdpSocket 或释放发送存储。

### 5.5 共用选项与能力

`SocketOptions` 按值保存在 Socket 内部。以下为当前默认值与适用范围，完整字段见 [socket_types.h](../network/socket_types.h)：

| 选项 | 默认值 | 作用 |
| --- | --- | --- |
| `address_family / ipv6_only` | `AF_INET / true` | 地址族与 IPv6-only 策略 |
| `native_completion` | `SocketFeature::kAuto` | Windows 可用时采用 IOCP；Disabled 选择 readiness，Required 不可用时报错；不区分回调/协程 |
| `receive_buffer_size / send_buffer_size` | 各 1 MiB | 请求内核队列大小，实际值写入 capabilities，与用户态固定数组无关 |
| `max_pending_send_batches / max_pending_send_bytes` | 128 / 4 MiB | 两协议共用准入限制；TCP 一次 Send 也计为一个 operation，包含原生在途和未交付完成 |
| `receive_budget` | 64 | 单轮接收处理预算；超预算推迟继续，避免饿死其它工作 |
| `max_receive_packet_size / receive_batch_size` | 65535 / 16 | UDP 单报文容量和最多原生接收槽数；默认整块数组实际只有一个槽 |
| `receive_destination` | Auto | UDP 目的 IP/网卡元数据 |
| `receive_tos / receive_hop_limit / receive_timestamp / receive_drop_counter` | Disabled | 按需请求 UDP 接收元数据 |
| `send_segmentation / receive_coalescing` | Disabled | 按需开启 UDP GSO/GRO 或 USO/URO |
| `tcp_no_delay / keep_alive` | true / false | TCP_NODELAY 与系统 keepalive；当前不提供 keepalive 周期配置 |

TCP 不使用 UDP 专属元数据和卸载选项，对应 capabilities 保持 false。`SocketFeature::kRequired` 要求设施可用，并不保证任意目的地址、报文形状或批次都满足卸载条件。

## 6. UDP API 与并发约定

以下按 [UdpSocket](../network/udp_socket.h) 与 [Socket](../network/socket.h) 列出公开接口节选；继承接口单独注明，不重复声明成派生类成员。错误分类采用 base 的 Status；公开的 `base::MoveOnlyCallback` 支持 move-only callable，小回调内联存储，较大回调按需分配。

```cpp
namespace base {

struct SocketTransferResult {
  Status status;
  size_t bytes = 0;
  int native_error = 0;  // 无原生调用的错误为 0。
};

using DatagramSendResult = SocketTransferResult;

struct SendBatchResult {
  // 批次准入失败或首个发送错误；空批次被拒绝时也能表达错误。
  Status status;
  // 与输入顺序一一对应，能表达 Windows 多操作的非连续成功。
  std::vector<DatagramSendResult> packets;
};

class UdpSocket final : public Socket {
 public:
  ~UdpSocket() noexcept;
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;
  UdpSocket(UdpSocket&&) = delete;
  UdpSocket& operator=(UdpSocket&&) = delete;

  static StatusOr<std::unique_ptr<UdpSocket>> Open(
      Executor& executor, const SocketOptions& options = {});

  Status Bind(const SocketAddress& address) override;
  // 继承 Socket::LocalAddress()、capabilities()、WaitClosed()、closed()。
  // capabilities() 返回 const SocketCapabilities&，只能在所属线程访问。

  // 立即尝试一次非阻塞发送，不排队、不保留 payload。
  DatagramSendResult Send(const Datagram& packet);

  // 回调式提交。返回值只表示是否接受操作，不表示已发送成功。
  Status Send(const Datagram& packet, SendCallback completion);
  Status SendBatch(std::span<const Datagram> packets,
                   SendBatchCallback completion);
  Status StartReceive(ReceiveCallback on_receive_batch,
                      ReceiveErrorCallback on_error);
  void StopReceive();

#if BASE_ENABLE_COROUTINES
  // 协程接口。与回调接口共享同一套操作和结果，无需选择模式。
  coro::UdpSendAwaiter async_send(const Datagram& packet);
  coro::UdpSendBatchAwaiter async_send_batch(std::span<const Datagram> packets);
  coro::UdpReceiveAwaiter async_receive_batch();
  // 发起 Close 并等待安全排空；取消不能使它提前退出。
  coro::UdpCloseAwaiter async_close();
#endif

  // 幂等、非阻塞，开始关闭而非同步排空。
  void Close() override;
};

}  // namespace base
```

图中的 `OnReceiveBatch` 表示 `StartReceive` 注册的批量接收回调，不是当前公开方法名。`capabilities()` 返回所属线程上的实时 const 引用，运行降级会更新其中字段；需保留快照时按值复制。

`UdpSendAwaiter` 返回内联 `DatagramSendResult`，`UdpSendBatchAwaiter` 返回拥有 vector 的 `SendBatchResult`；单包不再构造单元素结果 vector。`UdpReceiveAwaiter` 返回 `StatusOr<ReceiveBatch>`，`UdpCloseAwaiter` 返回 Status。UDP Open 只创建并初始化 socket，Bind 成功后才允许收发，避免不同平台隐式绑定行为带来差异。重复 Bind 或关闭后调用收发返回 FailedPrecondition。TCP Connect 的隐式绑定见第 7 节。

### 6.1 同一 socket 同时提供回调与协程 API

不定义 `SocketMode`，不在 Open 时选择回调或协程，也不沿用 Timer 的固定模式限制。启用协程构建后，两套 API 同时可用；关闭协程构建时保留回调 API。

发送允许混用：同一 socket 可以先调用 Send，再调用 async_send，也可以由不同业务协程提交发送。所有发送操作进入同一条有界队列，每项只通知它自己的回调或 continuation，入队顺序由所属线程串行确定，不保证网络到达顺序。

接收限制针对**正在进行的操作**：同一时刻只允许一个业务接收者，避免多个消费者争抢 UDP 报文。StartReceive 的持续订阅有效期间，再启动另一个订阅或 async_receive_batch 返回 FailedPrecondition；async_receive_batch 尚未完成时，再启动接收操作也返回 FailedPrecondition。这不是对象的固定模式：StopReceive 移除订阅、当前回调退出且旧原生请求退休后，即可使用 async_receive_batch；一次协程接收完成或取消确认后也可 StartReceive，无需重建 socket。

已交付的 ReceiveBatch 是借用 view；更换接收方式并启动新接收同样会使旧 view 失效。旧订阅代次的迟到完成按取消规则处理，不误派给新消费者。Windows 当前只允许一个在途 receive，不在业务处理数据时自动预投递下一次接收。

接收和发送相互独立，允许“回调接收 + 协程发送”和“协程接收 + 回调发送”。调用时仍须遵守所属线程、发送缓冲区借用和有界队列契约。

没有同步阻塞 Receive。`Send(packet)` 是立即非阻塞发送：返回实际本地结果，函数返回后不再借用 payload；已有排队发送时返回 Unavailable，避免插队。`Send(packet, completion)` 是排队接口：返回值只表示准入，payload 保留到完成。两者语义由重载区分，各平台一致。

### 6.2 完成与错误约定

- Send/SendBatch 接受成功：每项最终结果可见，批次完成通知恰好一次；关闭时尚未完成的项以 Cancelled 结束。
- 完成表示本地发送操作结束、payload 可以复用，不表示对端收到或确认。错误不能一律自动重发。
- SendBatch 不用一个 `StatusOr<size_t>` 掩盖部分成功。Linux 的成功前缀、Windows 顺序发送/卸载组的结果映射到同一份按输入索引排列的结果。
- 参数验证和队列容量检查先于入队；入队拒绝整个批次。入队后发生的部分发送保留成功结果，未完成项继续等待或按错误策略终止，不重复已成功项。
- 回调不会在提交函数内调用。原生完成时可在所属线程直接派发；每轮有预算，避免无限递归。回调期间允许 Close，但销毁前仍须遵守关闭/借用约定。
- 接收错误回调区分终止错误与可恢复网络错误；UDP ICMP、PMTU 等信息不能一律变成“连接断开”。无包可收不是错误；payload/control 截断是逐包结果。
- `StopReceive()` 停止持续订阅，不关闭 socket。已完成但未派发的结果按订阅代次丢弃；正在执行的回调可继续读取当前数据至返回。Windows 在途接收取消后，调用方仍须保留 socket 至请求退休，期间不能启动新接收，也不能把旧完成误派给新订阅。

显式 Close 使仍在等待的接收返回 Cancelled；corral 父取消则遵循第 11 节的取消协议，可能直接传播取消而不进入 await_resume。WaitClosed 在当前已有业务完成通知退出、I/O 全部退休后通知一次；对已经 Closed 的对象注册也延后通知。当前限制一个关闭等待者，重复注册返回 FailedPrecondition。成功发送项不会因为后续 Close 被改写为 Cancelled。

## 7. TCP 支持与字节流语义

### 7.1 对象与连接建立

[TcpSocket](../network/tcp_socket.h) 是 `Socket` 的 final 派生类。同一种对象可用于未连接客户端、监听器或已连接字节流，不再增加另一套 Executor、线程或原生句柄包装。监听器与 Accept 返回的连接是两个独立对象；关闭监听器不会替应用关闭已交付连接。

- 客户端：Open 后可选 Bind 指定本地地址，再 Connect/async_connect。readiness 路径未显式绑定时由 OS 自动选择地址；Windows ConnectEx 所需的 wildcard/端口 0 绑定由实现完成。连接成功后更新 LocalAddress。
- 服务端：Open、Bind、Listen，随后一次 Accept/async_accept 接受一个连接。backlog 默认 128，必须为正数。一个监听器同时最多有一个接受操作，可以在上次完成后再次发起。
- Accept 成功转交 `unique_ptr<TcpSocket>`，已应用公共句柄选项并记录本地/远端地址；接收者负责它的 Close/WaitClosed 或 async_close。接受操作被取消、初始化失败或尚未交付就关闭时，内部负责回收相应原生句柄。
- 一个对象只允许一次有效连接尝试；原生连接失败或取消会关闭该尝试，重试应创建新对象。成功已被确认时保留可观察结果，不能把已连接状态当作未发起操作静默撤销。

### 7.2 公开 API

| API | 当前行为和结果 |
| --- | --- |
| `Open(executor, options = {})` | 返回 `StatusOr<unique_ptr<TcpSocket>>`；必须在 Executor 所属线程调用，创建后尚未绑定/连接/监听 |
| `Bind(address)` / `LocalAddress()` | 继承 Socket；设置本地端点及查询实际端口 |
| `PeerAddress()` | 查询成功连接的远端地址；未建立连接时报错 |
| `Connect(peer, completion)` | 返回准入 Status；完成回调接收最终 Status，拒绝时不调用回调 |
| `Listen(backlog = 128)` | 将已绑定、未连接对象设为监听器 |
| `Accept(completion)` | 单次接受；回调结果是 `StatusOr<unique_ptr<TcpSocket>>` |
| `Send(ConstBuffer, completion)` | 排队发送整个字节范围，回调接收 `SocketTransferResult`；返回值仅表示准入 |
| `Receive(completion)` | 单次读取，回调接收 `StatusOr<ConstBuffer>` |
| `StartReceive(receive, error)` | 持续接收字节块；成功和错误分别交付，空成功块代表 EOF |
| `StopReceive()` | 停止持续订阅，不等于关闭 TCP 连接，也不取消独立的单次接收 |
| `ShutdownWrite()` | 本地发送 FIN、保留读方向；仍有发送或完成待交付时返回 FailedPrecondition，不替调用者排空 |
| `Close()` / `WaitClosed()` / `closed()` | 复用第 10 节契约，停止操作并等待原生 I/O、用户完成和内部派发退休 |
| `capabilities()` | 所属线程上的 const 引用；TCP 的 UDP 专属能力为 false |

启用 `BASE_ENABLE_COROUTINES` 后额外提供：

```cpp
coro::TcpConnectAwaiter async_connect(const SocketAddress& peer);
coro::TcpAcceptAwaiter async_accept();
coro::TcpSendAwaiter async_send(ConstBuffer bytes);
coro::TcpReceiveAwaiter async_receive();
coro::SocketCloseAwaiter<TcpSocket> async_close();
```

对应 await 结果依次是 `Status`、`StatusOr<unique_ptr<TcpSocket>>`、`SocketTransferResult`、`StatusOr<ConstBuffer>` 和 `Status`。它们与回调共用操作管理和背压；构造 awaiter 不启动 I/O。TCP 当前没有 UDP 那样的立即 Send 重载，也没有 SendBatch、ReadExact 或应用消息 API。

### 7.3 部分发送、EOF 与半关闭

TCP Send 的一次调用表达“发送这段字节”，不是一个网络包，也不承诺对端一次 Receive 就读完。内部按序推进队列、处理原生短写，每次原生写入最多 64 KiB，并限制每轮推进量。正常完成时 bytes 为整个输入长度；错误或取消时 bytes 保留已经确认的前缀。该字段是本地确认进度，不是对端应用 ACK；原生取消也不保证撤回已送出的字节，业务重试不能盲目重发整个范围。

payload 始终借用至完成或取消确认，队列不复制数据。计数包含原生在途与尚未交付的完成，受共用的发送数量/字节上限约束；过量提交立即返回 ResourceExhausted，不增加无界挂起队列。已退役操作进入有界缓存，完成派发只处理进入时的有限快照，避免用户回调持续入队导致无限派发。

每个 TCP socket 的接收存储是一块 65535 字节数组，没有 UDP 的 PacketInfo/Storage。一次 Receive 可能得到半个消息或多个消息；单次回调与协程收到的 view 有效到下一次被接受的接收或 Close，持续订阅 view 只在当前回调内有效。读取方向同时只允许一个单次接收或一个持续订阅；切换前需确认旧原生请求已退休。

成功结果中的空 view 是 TCP EOF，含义与合法的零长度 UDP 报文不同。持续订阅只交付一次 EOF 后停止；单次接收可以观察已缓存的 EOF。读到 EOF 不自动关闭写方向，仍可发送响应。ShutdownWrite 成功后不再接受发送，但仍能读取对端剩余数据；完整析构仍必须 Close 并排空。

### 7.4 粘包、拆包属于应用协议

TcpSocket 提供真实字节流，不把一次 send 与一次 receive 强行配对，也不在通用库中猜测消息边界。当前 TCP 示例已通过 [MessageFramer](../examples/network/message_framer.h) 处理应用层分帧：4 字节大端长度头，后接最多 65536 字节正文。

`Feed()` 允许长度头分多次到达、正文分段到达，以及一次读取中包含多个消息；完整消息的 callback view 仅在回调期间有效。超长长度被拒绝，空消息可以表示，EOF 时 `Finish()` 检查是否残留不完整头部或正文。解析器可按需持有未完整正文，其分配属于应用分帧成本，不应误归为 TcpSocket 原生接收分配。

客户端把已编码消息拆成不同大小的写入，服务端解析收到的块并回显，客户端再校验消息内容。回调服务端采用单次 Receive，等借用收到的字节发送完成后才读取下一块；协程同样先 await 发送再继续读取，从而避免覆盖 echo payload。持续订阅若要保留字节到回调之外，必须另行复制或改用单次接收。

### 7.5 平台实现与取消

| 平台 | 连接与接受 | 收发与关闭 |
| --- | --- | --- |
| Linux / macOS | 非阻塞 connect；可写后检查 SO_ERROR 及连接状态；accept 后统一接管和初始化句柄 | 非阻塞 send/recv，EAGAIN 等待真实 readiness；Linux MSG_NOSIGNAL/macOS SO_NOSIGPIPE 防止写失败终止进程 |
| Windows IOCP | ConnectEx / AcceptEx；AcceptEx 初始接收长度为 0，不依赖对端先发数据；完成后更新对应 socket context | WSASend/WSARecv 与稳定原生操作记录；同步成功仍等待完成包，Close/取消后等待退休 |
| Windows WFMO | 非阻塞 connect/accept 与已有 readiness 分发 | 普通 Winsock send/recv，保持相同部分读写、EOF 和关闭契约 |

TCP Platform 独立保存 connect、accept、send、receive 的原生操作，不复用 UDP 的消息控制缓冲区。公共 Windows 完成保护复用 `socket_completion.h`，避免派发尚未退出就宣布可析构。

取消 Connect 会结束未完成的连接尝试；取消 Accept 保留监听器供后续使用；取消 Send 必须等待原生写入退休并保留确认字节数；接收成功/EOF 已被消费时结果必须交付，不能因取消丢掉字节。`TcpSendAwaiter::await_must_resume()` 对已确认非零前缀或非取消错误保留结果，Accept/Receive 对成功结果保留交付。关闭与 finally 使用第 10、11 节的公共机制，不另建同步等待或超时强制析构。

### 7.6 示例、日志与验证边界

TCP/UDP 客户端与服务端已各自拆为 `.h/.cc`，共同有限示例生命周期由 `examples/network/socket_owner.h` 管理。独立程序为 `base_tcp_server_example/base_tcp_client_example` 和 `base_udp_server_example/base_udp_client_example`；参数是端口，第二个参数可选 `--coroutine`。服务端处理一个连接或一次数据报交换后退出，不是长期运行的生产服务。客户端/服务端可分别选择回调或协程，关闭协程构建时不接受该参数。

示例启动、绑定/监听、连接、关闭与一次交换结束用 INFO；逐块/逐包字节数和解析细节用 DEBUG；操作失败用 ERROR；只有可恢复异常才用 WARN，不为凑级别而把正常事件标成警告。调试日志用于观察示例，CPU 基准必须关闭逐包打印；服务端 stdout 的 `LISTEN <port>` 就绪行与 stderr 日志分开。

TCP 功能与竞态检查包括：连接成功/拒绝/取消，接受与关闭竞争，IPv4/IPv6，大块短写、部分发送后取消、背压、EOF/半关闭、接收模式互斥、关闭回调中销毁、协程 finally，以及 IOCP/WFMO/POSIX 后端。分帧单测另覆盖拆头、拆正文、合并消息、空消息、过长正文和半消息 EOF，避免把网络传输正确性等同于消息协议正确性。

TCP 基准比较本库回调/协程及修改前后的同条件字节流收发；UDP QUICHE/MsQuic 参考结果不能作为 TCP 性能基线。多平台历史验证与 CPU 限制见 [TCP 实现记录](008-TCP实现与Socket公共层.md)、[CPU 与多平台验证](009-Socket-CPU与多平台验证.md)、[公共层与示例重构](011-Socket公共层与示例重构.md)。本次文档同步不产生新的性能达标结论。
## 8. 平台收发实现

### 8.1 Linux / Android

默认收包使用 `recvmsg` 写入整块固定数组，一次交付后才允许再次覆盖。明确配置数组分区且运行探测成功时使用 `recvmmsg(MSG_DONTWAIT)`；没有此配置就保持单消息接收。单包直接 `sendmsg`，多个兼容报文按能力使用 `sendmmsg` 或分段卸载，不可用时逐包发送。使用非阻塞 fd、close-on-exec 配置，不在 EventLoop 线程调用带阻塞等待的 recvmmsg。

打开时用零消息、非阻塞 mmsg 调用探测，不收发测试数据。接收还要求有效槽数大于 1。即使探测通过，实际调用遇到 ENOSYS/EOPNOTSUPP 等明确不支持错误仍禁用对应能力并回退；暂时阻塞不等于能力缺失。

`sendmmsg` 可只发送输入的前一部分；返回正数时后续错误可能没有一起返回。因此仅推进已确认的前缀，重试从尚未发送的项开始，不能重新提交整个批次。[sendmmsg 手册](https://man7.org/linux/man-pages/man2/sendmmsg.2.html)

ET 读就绪通常需要读到 EAGAIN，但不能为了 drain 一个繁忙 socket 饿死任务与定时器。回调路径在每次回调返回后才复用数组继续读，并设置处理预算；预算耗尽且可能仍可读时，用合并的 `EventLoop::PostTask` 安排下一轮继续。协程交付当前数据后暂停读取，下一次等待登记时可以继续尝试读取；只有已经读到 EAGAIN 后才等待真实可读事件，发送完成通知不重置这个等待状态。

可写事件只在发送遇到 EAGAIN 后用于恢复；LT/WFMO 按契约 rearm，ET 保留兴趣但无阻塞发送时忽略写通知。当前 API 没有通用的“取消某一 interest bit”公共函数，不假设已经存在；先使用现有 ET/LT 契约，只有测量发现必要时再补接口。

GSO/GRO 已有实现但默认关闭：Linux `UDP_SEGMENT` 与 `UDP_GRO` 分别对应发送分段和接收合并，是否可用不能只按 OS 名称判断；按配置、平台选项和实际发送反馈决定。批量与卸载是不同能力。[UDP 手册](https://man7.org/linux/man-pages/man7/udp.7.html)

### 8.2 Windows IOCP

通过 `WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER)` 获得扩展函数，socket 以 overlapped 方式创建并关联现有 `IocpEventLoop`。`WSARecvMsg` 能带回目的地址等控制信息；查询扩展失败必须进入明确的降级或报错路径。[WSARecvMsg 文档](https://learn.microsoft.com/en-us/windows/win32/api/mswsock/nc-mswsock-lpfn_wsarecvmsg)

每个在途请求都有地址稳定的原生完成记录、WSAMSG、地址和控制缓冲区。当前 UDP Platform 分别只有一个原生 receive 和一个原生 send，两个方向可以并行；用户提交的多项发送在共同队列中推进，不为每个批次成员并行创建 OVERLAPPED。接收 payload 直接指向固定数组。完成回调只进入所属 EventLoop，不引入额外 IOCP consumer；原生完成路径不再同时注册 readiness，避免两套消费者争用。

当前不启用“同步成功不投递完成包”的优化。对请求发起结果区分：同步成功、IO_PENDING、未发起失败；前两者按 IOCP 通知完成一次，后者不等待不会到来的完成包。不得同步成功时手动完成一次，又在 IOCP 包到达时完成第二次。

Windows 的 `WSARecvMsg/WSASendMsg` 不是 recvmmsg/sendmmsg：没有 USO 时，批量发送按顺序推进各数据报；有卸载能力时才按分段规则合并。没有 URO 时，每次接收交付一个数据报；有 URO 时，一次原生接收可以解析成多个 view，但总字节数与描述符数量都必须受第 5.3 节约束。

接收完成即可交付，不等待凑批，不通过再次接收覆盖同一数组来聚合多个完成。回调返回后才可补投；协程必须等新的接收调用。需要推迟 continuation 分发或原生节点复用时走内部通知路径，不为每个包 Spawn 一个协程，也不增加一个定时凑批窗口。

USO 使用 `UDP_SEND_MSG_SIZE`，URO 使用 `UDP_RECV_MAX_COALESCED_SIZE` 并解析 `UDP_COALESCED_INFO`。这些是 OS 能力，能启用不等于一定走网卡硬件卸载。[Windows UDP 选项](https://learn.microsoft.com/en-us/windows/win32/winsock/ipproto-udp-socket-options)

### 8.3 macOS / 通用回退 / WFMO

macOS 当前使用 kqueue + 非阻塞 recvmsg/sendmsg。接收使用整块数组，每次交付处理后才可再次接收；公共 SendBatch 仍有效，但当前不使用 Apple 专用批量系统调用。通过普通发送保持统一批次结果语义。

Windows WFMO 使用现有 readiness 支持及非重叠 Winsock 收发，遵守后端的 socket 数量限制。WSARecvMsg 不可用时可退到 WSARecvFrom，但会丢失部分控制信息；若用户将目的 IP/ECN 等声明为必需，Open 应失败，不静默伪造。

Windows WSAENOBUFS 不能依赖下一次 FD_WRITE 自动恢复。UDP 使用 `EventLoop::PostDelayedTask` 安排一个可取消的重试任务，退避从 1 ms 增至最多 32 ms；队列排空/关闭时取消。普通 would-block 使用相应 readiness 或原生完成恢复，不能立即反复 Post 形成忙循环。

## 9. 能力探测、GSO/GRO 与回退

`SocketCapabilities` 记录当前 socket 实际启用的能力，区分 `native_batch_send/receive`、分段发送、合并接收、接收元数据、`native_completion` 和实际内核缓冲区大小。`capabilities()` 返回内部 const 引用，运行回退会更新它，并非不可变快照。请求策略保存在 SocketOptions，不另设 requested/enabled 包装结构。native_batch 表示原生多消息 I/O，未配置多个接收槽时 native_batch_receive 为 false。SendBatch 可逐包实现；async_receive_batch 不承诺凑满，GRO/URO 返回多项也不表示使用了 recvmmsg。

探测包括编译分支、socket/provider 查询与配置、运行失败反馈。配置为 `SocketFeature::kDisabled/kAuto/kRequired`。Auto 在不支持时回退；Required 不能悄悄隐藏设施不可用或卸载发送错误。热路径不逐包输出能力日志；能力变化可通过当前 capabilities 观察。

### 9.1 分段发送

SendBatch 的每项仍是独立 UDP 报文。仅将**相邻且兼容**的项合成一个卸载组：源/目的地址、接口、DSCP/ECN、TTL 等元数据一致；除最后一项外长度相同，最后一项允许较短；还要满足平台段数、总长度和路径限制。零长度项独立发送。

不为合组重排数据报，不把“一个超大 UDP 报文”自动拆成几个业务报文，也不通过 GSO 绕过 PMTU/EMSGSIZE。若将来支持发送时间，发送时间也必须进入分组键。

不是每组都天然有连续存储。优先使用能表达该组的 scatter/gather；超出平台 iovec/缓冲区限制时，选择不合组，或显式测量拷贝合并是否值得。不能为了 GSO 默认多拷贝一次再宣称降 CPU。

卸载失败仅对未成功发送的组执行降级重试，成功前缀不得重发。当前 POSIX Auto 分段发送在已完成输入校验后，对 EINVAL、ENOPROTOOPT、EOPNOTSUPP、EIO 停用该 socket 的分段能力并回退普通发送；Required 保留错误，EMSGSIZE 不当作普通能力降级。Windows 使用对应 Winsock 错误分类。能力更新限于当前 socket，不影响其它 socket。

### 9.2 合并接收

解析 GRO/URO 的段大小，将固定 receive_buffer 中的有效区间切成多个 payload 视图；最后一段可以较短。检查控制消息长度、对齐、段大小、总长、描述符上限和截断，异常时不能访问越界或把整个合并结果误当一个 UDP 报文。没有合并标记时，一次消息就是一个数据报。启用合并接收前检查它与 65535 字节容量的兼容性，不为卸载自动分配更大接收块。

合并后的元数据和时间可能只对应整块，不承诺每个逻辑数据报都有独立内核时间戳。必须在 PacketInfo 的来源/时钟域标记中保留这一事实。

## 10. 线程、关闭与生命周期

### 10.1 单一归属

Open、Bind、Send、接收订阅、所有 `async_*`、Close 及 view 的访问均在 socket 所属 Executor 的线程执行；ReceiveBatch 没有归还操作。检查实际所属线程和 loop，不能在 resume 时用 `Current()` 把原 socket 自动迁移到另一个 Executor。

外部线程使用 `executor.Post/Invoke/Spawn` 调用，并保证捕获对象的生命周期。Socket 不再增加一把常规收发锁；本次不修改 Executor 外层锁、Start 行为或 pre-start 队列。高频跨线程生产者应按批提交，避免每个 UDP 包一个 Post。

### 10.2 Close 分为请求与完成

```text
Open / Bound
    → Close 请求：禁止新操作，停止接收补投，取消重试
    → Closing：注销 readiness / 请求取消 native I/O
    → 收回全部在途完成，结束操作通知
    → Closed：WaitClosed / async_close 完成，才允许销毁 UdpSocket
```

**关闭完成后才能析构是强制契约。** Close 本身只发起关闭，不阻塞 EventLoop；调用方必须通过 WaitClosed/async_close 得到完成，再销毁 socket。即使 Bind 失败，只要 Open 已成功返回对象，也应进入同一清理流程。Open 自身失败则由内部在返回错误前完成初始化回滚，不交付半初始化对象。

Socket 基类持有 fd、线程归属和共同关闭状态；UdpSocket/TcpSocket 分别持有自己的接收数组与原生操作，UDP 另有 Storage。析构不发起异步清理、不等待条件变量、不递归驱动 EventLoop，也不把这些成员转交给延迟释放对象。析构使用 `BASE_CHECK` 验证所属线程及“已关闭、无在途请求、无借用本对象的待分发通知/执行中回调”等不变量；Release 构建同样检查，违反契约终止执行，不能只用 BASE_DCHECK 然后继续释放仍被 OS 使用的内存。

调用 Close 不立即释放用户回调、发送内存或原生请求：此前已接受的操作仍须完成其通知。对象所有者必须覆盖这段生命周期；回调捕获的业务对象、借用的发送内存也保留到相应操作结束。

Closed 的判定至少包含：停止接收补投与重试、socket 句柄已关闭、readiness 已注销、原生请求已全部确认完成、相关普通完成回调已退出、内部借用 socket 的延迟通知已撤销或消费。不能仅凭 pending I/O 计数为零，忽略当前仍在执行的完成入口。

最终关闭通知应在原生完成分发退出后通过一个独立存储的内部通知交付。交付前从 socket 摘除关闭等待者，将结果和回调/continuation 移到不依赖 socket 的存储；用户在该通知中或 async_close 返回后可以销毁 socket，通知尾部及已完成 awaiter 的析构都不能再解引用 socket。此处只保存通知本身，不延长 socket 或其 buffer 的生命周期，也不是恢复一个独立 Context。

POSIX readiness 的注销不代表当前批次所有回调都已退出，需要结合已有 registration ID 过滤及本层操作代次；Windows close/cancel 更不能立刻释放 OVERLAPPED。`CancelIoEx` 是取消请求，不等待操作完成；ERROR_NOT_FOUND 也不能证明完成包已经被消费。[CancelIoEx 文档](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)

### 10.3 Executor 的退出顺序与对象所有者

当前 Executor 在关闭时会驱动 corral nursery 取消并等待它结束，然后销毁 EventLoop。本方案复用这一流程，**不新增 socket 关闭登记表，不让 Executor 自动接管 socket，也不修改其外层锁或生命周期模型**。

| 使用方式 | 谁保证关闭完成 | Executor 何时可以退出 |
| --- | --- | --- |
| 协程作用域拥有 socket | 外层 corral try_/finally 在正常、异常、取消时 await async_close | finally 完成、使用 socket 的子任务结束后，root 才能结束 |
| 普通回调对象拥有 socket | 所有者保留对象，Close 后等待 WaitClosed 通知，再销毁 | 所有 callback socket 都已关闭并销毁后再 Stop/Shutdown |
| 混合使用 | 同一个所有者统一关闭，并覆盖所有操作及其借用内存的生命周期 | 两套 API 的在途操作和通知均排空后 |

回调方式的推荐顺序是：停止外部生产者 → 在所属线程登记 WaitClosed 并调用 Close → 等关闭通知 → 在所属线程销毁 socket → 再停止/Join Executor。登记失败必须处理，不能把未登记成功误当作已有关闭通知保证。WaitClosed 不隐式 Close，异步接口 async_close 则同时执行发起与等待。

回调对象可以用对象所有者的稳定 unique_ptr 或其它业务生命周期机制保活，无需强制 socket 本身 shared_ptr 化。回调中允许请求 Close，不能立即 reset/delete socket；最终关闭通知则按第 10.2 节允许销毁。异常处理同样必须进入这个异步关闭流程，不能让栈展开先析构仍打开的对象。

协程方式可以使用 Executor::Shutdown 触发 root 取消，由 finally 执行关闭；必须保证每个拥有 socket 的 root 都安装了清理逻辑，并且所有借用 socket 的子任务都受同一结构化作用域管理。`Stop()` 仍然等待 root 自然结束，不会自动取消无限接收循环。普通 callback socket 不在 nursery 中，不能把 Shutdown 当作它们的自动清理入口。

finally 期间 Executor 普通 Post/Invoke/Spawn 可能已拒绝新任务。socket 的取消及关闭完成需要复用 EventLoop 原生分发和仍可执行的内部通知路径，不能经过受 run_callbacks_ 控制的普通 Executor Post。等待关闭期间不得提前停止或销毁 EventLoop。

成功登记的 async_close 在关闭排空后完成；最终关闭错误也在排空后交付。**登记失败不等于已经关闭**：当前 SocketCloseAwaiter 先调用 WaitClosed，若已有关闭等待者等原因导致拒绝，会直接返回错误，且不会再调用 Close。调用方必须处理该错误并保留对象，不能据此析构。每个 socket 应由一个所有者统一关闭，避免重复等待。若无法继续排空，应明确报告，不能用超时跳过安全清理。

## 11. corral 协程适配

### 11.1 薄 awaiter，共用操作对象

UDP awaiter 放在 `coroutine/udp_awaiter.h/.cc`：接收 `UdpReceiveAwaiter`、单包发送 `UdpSendAwaiter`、批量发送 `UdpSendBatchAwaiter`。`UdpCloseAwaiter` 是公共 `SocketCloseAwaiter<UdpSocket>` 的别名，实现在 `coroutine/socket_awaiter.h`。这些类型保留独立的操作语义，不通过运行时枚举切换不同返回类型。

这些 `base::coro` awaiter 注册到与回调相同的操作管理逻辑。构造 awaiter 不启动 I/O；在 await_suspend 注册操作。当前公共 `SocketAwaiter<Result>` 的 `await_ready()` 返回 false，操作准入失败可由 await_suspend 直接返回结果。已接受操作的完成与协程恢复遵守延迟交付契约。

完成入口遵循：先从 socket 的 pending 集合摘除、保存结果并结束 OS 对接收区域的写入，再恢复 continuation。恢复之后协程可能立即发起下一次接收或请求 Close，完成入口不能再访问上一轮 Storage。普通完成回调仍在执行时不能宣告安全关闭；只有最终关闭通知允许所有者销毁 socket，且通知本身不得再访问 socket。ReceiveBatch 不拥有 socket，不每包增减 shared_ptr。

不使用每包 `std::promise/std::future`，不把回调转换成额外的 Post，不为每个包 Spawn 一个 root。一个长期接收协程反复 await 一个批次，在同一批次内处理多个数据报。

#### TCP 与 UDP 已实现的复用边界

没有名为 `SocketWaiter` 的统一就绪等待 API。当前表达的是操作完成，不只是 socket 可读/可写：POSIX 就绪通知只允许再次尝试 I/O，Windows IOCP 则通知已提交操作完成。`SocketAwaiter<Result>` 仅复用结果、continuation、完成前摘除和取消确认后的清理，不把两者混成“可读即成功”。

| 层次 | UDP / TCP 可复用的内容 | 保持操作独立的内容 |
| --- | --- | --- |
| 线程与事件 | Executor 归属检查、EventLoop 分发、关闭完成后才能析构的契约 | 不重新建立 TCP 线程或事件循环 |
| 操作生命周期 | 操作登记/摘除、完成一次、取消确认、迟到完成保护 | 具体 OS 请求及其内存借用 |
| 协程通知 | continuation 保存与恢复、取消请求记录 | await_resume 的结果类型，以及 await_must_resume 的判断 |
| 数据语义 | 地址转换、可复用的缓冲区管理工具 | UDP 报文边界/批次；TCP 部分读写、EOF、半关闭、连接与接受连接 |

TCP 已在 `coroutine/tcp_awaiter.h/.cc` 提供 `TcpConnectAwaiter/TcpAcceptAwaiter/TcpSendAwaiter/TcpReceiveAwaiter`，与 UDP 一样继承轻量模板 `SocketAwaiter<Result>`。这里没有虚函数、堆分配或额外引用计数；具体 await_suspend、取消和 await_must_resume 保持在各操作中。Socket 自身仍由外部所有者保持存活。

`SocketCloseAwaiter<SocketType>` 已共享先登记 WaitClosed、再 Close、最后等排空的实现。它不拥有 socket；TCP 的 ShutdownWrite 仍独立，不等于 Close。数据操作不统一规定取消总是同步成功，结果类型和已完成数据的交付规则仍分别定义。

### 11.2 取消必须按 corral 契约实现

参考当前下载的 [corral 自定义 awaitable 文档](../coroutine/corral/doc/02_adapting.md)。不能照搬 TimerAwaiter 的“始终同步取消成功”到所有 socket 操作。

| 情况 | awaiter 行为 |
| --- | --- |
| 尚未提交操作 | `await_early_cancel()` 可同步成功，不启动系统调用 |
| POSIX 等待 readiness，尚未消费数据/发送 | 摘除等待者和相应订阅后可同步取消 |
| Windows I/O 已提交且仍借用内存 | `await_cancel()` 发起取消并返回 false；等原生完成后恢复取消 continuation |
| 接收成功先于取消，数据已消费 | 由 `await_must_resume()` 返回 true 交付该批，避免取消竞态吞掉已消费数据 |
| 发送已有部分成功或其它必须观察的结果 | 保留逐项结果并完成交付；取消无法撤回已发送 UDP 包 |
| 所有操作都取消确认且无必须交付结果 | `await_must_resume()` 返回 false，让 corral 继续取消传播 |

上述“同步成功”只有在该 awaiter 对应的操作没有任何迟到访问时成立。当前取消当前 native receive 后等它退休，不把仍在写固定数组的旧请求直接交给下一个等待者；确认安全前拒绝新接收，由所有者保持整个 socket 存活。

`async_close()` 是清理等待：即使父协程请求取消，也必须等已经开始的 Close 完成，不能取消等待后提前释放借用内存。它是有意延迟取消的操作；不得在无法继续驱动完成的已销毁 loop 上启动。

其 early-cancel 不使用默认的“跳过启动”：`await_early_cancel()` 返回 false，保证后续 await_suspend 登记关闭。`await_cancel()` 也返回 false，继续等待关闭通知；成功结果允许父取消传播，错误结果由 await_must_resume 保证可见。即便已关闭，WaitClosed 仍延后通知，不把取消请求当作跳过结果交付的捷径。

超时复用 `coro::anyOf(socket.async_receive_batch(), executor.WaitFor(...))`，不为普通收发默认创建定时器。超时分支胜出仍需等待失败分支的取消确认，因此 Windows 上超时不是“时刻一到立刻释放缓冲区”。同时到达时按实际操作结果决定是否必须交付成功数据。

### 11.3 使用示意

必须使用 corral 的异步 finally 覆盖正常返回、异常与父取消。socket 建立在 try_ 外，Bind 和业务收发放在 try_ 内；清理完成后才能离开外层作用域。corral 取消不是 C++ 异常，普通 catch (...) 不能代替这项保证。[当前 corral 的异步清理说明](../coroutine/corral/doc/01_getting_started.md)

```cpp
// 位于 namespace base 内；辅助函数省略，完整示例见 examples/network/udp_server.cc。
coro::Task<void> Echo(std::size_t max_batches) {
  auto& executor = co_await base::this_coro::executor;

  base::SocketOptions options;
  auto opened = base::UdpSocket::Open(executor, options);
  if (!opened.ok()) {
    co_return;
  }
  auto socket = std::move(opened).value();

  co_await coro::try_([&]() -> coro::Task<void> {
    auto bound = socket->Bind({base::IpAddress::Any4(), 9000});
    if (!bound.ok()) {
      co_return;  // finally 仍然执行。
    }

    for (std::size_t n = 0; n < max_batches; ++n) {
      auto received = co_await socket->async_receive_batch();
      if (!received.ok()) {
        break;
      }
      auto batch = received.value();  // 仅复制 view。
      // 辅助对象拥有发送描述符数组，payload 继续借用 receive_buffer。
      auto replies = MakeEchoDatagrams(batch);
      auto sent = co_await socket->async_send_batch(replies);
      HandleSendResults(sent);  // 示例辅助函数，逐项检查错误。
      // 发送完成/取消确认前，不能启动其它接收来覆盖借用字节。
    }
  }).finally([&]() -> coro::Task<void> {
    auto closed = co_await socket->async_close();
    // 此作用域是唯一关闭所有者；登记失败不能被当作排空成功。
    BASE_CHECK(closed.ok());
  });

  // 正常、异常或取消退出外层作用域前，finally 均已完成。
  // socket 的析构仅检查已关闭和已排空，不再发起 I/O。
}
```

try_ 内局部变量会先于 finally 销毁，所以不能在其中提交一个尚未完成的回调式发送，再期望 finally 替局部 payload 保活。已 await 的操作必须在取消确认后才释放其借用；回调式发送的 payload 则由业务对象或外层作用域保留至完成。所有使用 socket 的子任务必须纳入嵌套 nursery/结构化等待，不能留下独立 root 在 socket 关闭后继续访问它。

corral 的 finally 会在外部取消下执行，且不会直接继承该取消；async_close 本身仍按第 11.2 节完成安全清理。这里没有“析构后延迟保活”的后备路径，遗漏 finally 或提前销毁是契约错误，应由测试和 BASE_CHECK 暴露。[当前 corral 的 finally 契约](../coroutine/corral/doc/05_reference.md)

实际 demo 同时提供回调版和协程版：回调版先复制 echo payload，并在发送完成通知前保持该副本；只把 ReceiveBatch 捕获进完成回调不能保活数据。回调所有者登记 WaitClosed 后调用 Close，在关闭完成通知中销毁 socket；协程版按上例用 finally 关闭。MakeEchoDatagrams 应返回持有 ConstBuffer 描述符数组且能转换为 Datagram span 的辅助对象，避免返回指向辅助函数栈内数组的 span。

## 12. 与 QUICHE / MsQuic 的集成边界

QUICHE 适配层留在上层集成模块，而非 base。接收把 PacketInfo 转为 QUICHE 地址/ECN/时间信息，再调用 packet processor；在回调返回或下一次协程接收前完成消费，协议层需要长期保留时必须复制。不能把 ReceiveBatch 当作可延长 payload 生命周期的租约。

写入不能把回调式 Send 的“已接受”直接冒充 QUICHE 的“已写入 OS”。当前立即 `Send(packet)` 可直接返回本地非阻塞结果；使用排队版本时，适配层需明确管理 writer buffer 和 WRITE_STATUS_BLOCKED/缓冲状态、Flush、完成错误及容量恢复通知。只有接管了 payload 生命周期并满足 QUICHE writer 契约时，才能报告相应的已缓冲结果。pacing 与发包预算仍由协议层决定。

MsQuic 保留自己的 datapath 与执行设施。base 的 UdpSocket 可供新的协议/业务使用，并吸收 MsQuic 的平台实现经验；若未来必须由 MsQuic 使用它，需要专门的 datapath adapter，不以“接口看起来相似”推断零改动接入。

实际移植非平凡代码时保留来源、版本和原许可证，新增相应 NOTICE。优先移植独立的平台辅助逻辑，不能把 MsQuic/QUICHE 整个内部依赖链带进 base。

## 13. CPU 目标与验证方法

主要节省来源是每批少做系统调用、少分配、少唤醒、少跨线程 Post；协程只改变操作完成的表达方式，不能承诺一定比回调更省 CPU。

性能预算从基础回调实现阶段开始检查，协程接入及批量优化各自做增量对比，不能等全部实现后才发现每包分配或额外调度。当前不引入另一套内存池、线程池或忙轮询来追求吞吐；优先消除已有路径上的重复工作。

当前实现及后续优化遵守以下原则；计数、采样等属于验证要求，不表示库已内置全部统计设施：

- 一个 socket 一个所属线程，普通收发不增加锁。
- 一次接收使用固定数组与预分配描述符，没有接收池及批次分配；后台没有流量时等待 OS，不轮询。
- 按需启用 writable，合并人工通知；有限预算下继续读写，兼顾定时器和其它 socket。
- GSO/GRO 与 batch 分别计数，报告 syscall 次数、实际组大小、拷贝字节、截断、内核丢包、唤醒和错误，避免只看吞吐。
- 关闭保护不为每个报文引入一个原子引用计数；操作级保护仍需保留，先正确再测量优化。

对两种 API 的具体约束如下：

| 路径 | CPU 约束与实现目标 | 验证重点 |
| --- | --- | --- |
| 接收共同路径 | 固定 payload 数组和 Storage 复用；不整块清零 65535 字节；控制信息仅按需解析 | 稳态接收描述符/payload 零堆分配，交付长度正确，未请求元数据不做昂贵转换 |
| 回调 | 直接使用共同操作完成入口，不先创建 corral Task 再转成回调；回调只在注册时存储 | BASE_ENABLE_COROUTINES=ON/OFF 的回调路径对比，检查隐藏包装和重复通知 |
| 协程 | 一个长期接收协程重复等待，awaiter 不另起线程、不创建 promise/future、不为每包 Spawn Task | 协程帧创建次数、恢复次数、取消检查与等待者登记成本 |
| 发送 | 立即 UDP Send 不创建队列操作；排队发送仍保留操作节点以满足延迟完成与取消，优先复用已退役节点 | 普通 Send、SendBatch、async_send 都计入分配与拷贝成本；成功项不重复提交 |
| 完成通知 | 同一轮能合并的通知合并，所属线程不为每个报文额外经过 Executor::Post | 回调非内联提交契约仍保持；必要延迟通知应避免逐包新建任务节点 |
| 跨线程入口 | 继续通过 Executor 的现有锁和生命周期保护，允许调用方把多项发送集中到一次 Post | 单/多生产者分别测量，不以所属线程收益推断外部线程同样获益 |
| 等待与重试 | 无数据时阻塞于 OS；无业务接收等待者时不反复读；仅阻塞发送需要可写恢复 | idle、稀疏流量、接收暂停、EAGAIN/ENOBUFS 场景均不得形成自投递空转 |
| 关闭与异常 | 冷路径允许必要的独立关闭通知；不把析构安全检查变成每包原子引用操作 | 关闭及时性、取消可推进；不能为省 CPU 提前释放在途内存 |

这里的零堆分配目标针对预分配完成后的接收基础设施，不代表整个业务或每种发送操作天然零分配。当前 UDP 单包操作内联一个结果和最多 4 个 buffer 描述符，超过 4 个描述符使用动态存储，不会截断；小操作最多缓存 16 个已退役节点。单包 async_send 直接返回 DatagramSendResult；SendBatchResult 仍有 vector，批量结果分配应计入测量。TCP 同样使用稳定操作节点与有界缓存，借用发送字节而不复制 payload。

立即完成优化也需要单独评估：减少协程挂起可能省 CPU，但长期有数据时连续立即完成可能饿死其它 socket。若以后启用，必须同时保留每轮处理预算，并验证多 socket 的进展及收发延迟；当前不以忙等换取低延迟。

### 13.1 功能与竞态矩阵

| 类别 | 必测内容 |
| --- | --- |
| 地址与基础 I/O | IPv4/IPv6、scope ID、wildcard 目的 IP、端口 0、零长度报文、大报文/截断、ECN/DSCP、双栈策略 |
| 批次 | 空/单/多项、sendmmsg 部分成功、Windows 顺序/卸载组部分完成、无重复发送、无凑批延迟 |
| 后端 | Linux mmsg 与禁用 mmsg；Windows IOCP/WFMO；macOS kqueue；Android 单独构建/设备验证 |
| 能力 | Auto/Disabled/Required、缺少扩展函数、缺少 pktinfo、GSO 失败回退、GRO/URO 异常 cmsg |
| 背压 | 发送队列满、业务暂停接收时不忙等、持续大流量下其它 UDP socket 仍有进展、idle CPU |
| 固定 buffer / view | 回调返回后覆盖、协程下次接收前不覆盖、复制/移动 view 不保活、回调重入拒绝、取消未退休时不能复用数组 |
| 回调 | Close 在回调中执行、StopReceive/重启代次、提交失败无回调、成功提交恰好一次完成 |
| 混合使用 | 同一 socket 混用两种发送接口、回调接收配合协程发送及反向组合、重复接收拒绝、接收结束后更换调用方式 |
| 协程 | 父取消、anyOf 同时完成、重复接收等待者、取消与成功竞争、部分发送后取消、async_close 延迟取消 |
| 生命周期 | 未绑定关闭、重复关闭、fd 复用、Close 后晚到 IOCP、关闭通知中销毁、通知尾部/awaiter 析构无悬空访问 |
| 关闭契约 | Debug/Release 均拒绝未关闭析构、finally 覆盖异常/取消、协程 Shutdown 清理、回调 socket 在 Executor 停止前显式关闭 |
| 配置 | BASE_ENABLE_COROUTINES=ON/OFF 均构建并运行非协程测试 |

注入 partial send、ENOBUFS、取消失败/迟到完成等确定性场景，再做真实系统压力测试；不能只靠 loopback echo 覆盖生命周期。

### 13.2 性能对比

**本轮只测 UDP socket/datapath 收发。主要参照是 Google QUICHE 和 MsQuic UDP 实现，分别与 base 回调、base 协程比较。** 原生 recvmsg/sendmsg 可作定位开销的辅助基线，不能代替用户指定的参考实现。

| 对比对象 | 实际测量入口/范围 | 不包含 |
| --- | --- | --- |
| base 回调 | UdpSocket 的 Send/SendBatch 与接收回调，包含必需的 EventLoop 驱动 | 独立的普通任务/Timer 压测负载 |
| base 协程 | 同一 UdpSocket 实现的 async_send/async_receive_batch，包含 corral 等待与恢复 | 额外的每包 Spawn 或模拟业务任务 |
| 本地 QUICHE | 实际调用 QuicUdpSocketApi，按用例使用本地 reader/writer；必要的事件适配保持可审计 | QUIC connection、stream、TLS、加密、ACK、重传、拥塞控制 |
| 本地 MsQuic | 实际调用 CxPlatSocketCreateUdp/CxPlatSocketSend 与 UDP 接收回调，按契约归还 CxPlatRecvData；包含驱动该 datapath 所必需的 execution 开销 | MsQuic 公共连接/流协议栈、QUIC 握手与完整传输性能测试 |

参考代码使用第 2 节的本地快照，运行时记录实际提交和验证补丁。benchmark 适配层只统一输入、结果及计数，不能自己重写 sendmsg/recvmsg 冒充 QUICHE/MsQuic。若某平台尚不能单独构建对应 UDP datapath，就标记该组未完成，不能用完整 QUIC 吞吐或另一个库代替。

流量生成及计量方法可以复用已有基准经验，但相同 UDP 路径下的 eventloop 测试、普通任务和 Timer 混合负载，以及未复用完整 QUICHE ancillary metadata 解析的结果，都不能直接充当本轮 QUICHE/MsQuic UDP socket CPU 对比。

本轮不加入 TCP、DNS、TLS、QUIC 协议或独立 Executor Post/Invoke、Timer 压测。发送速率控制及 UDP 所需的唤醒/重试是测试必需工作，要在各实现采用一致策略；不能为了“只测 UDP”排除其中一方必需的事件循环、worker 或完成分发 CPU。

#### 必须对齐的条件

| 条件 | 统一要求 |
| --- | --- |
| 设备与网络 | 在同一台待测设备上轮流跑各实现；固定对端、方向、网卡、链路、MTU、地址族与路由。Windows/Linux/macOS 各自比较，不能跨机器直接排名 |
| 编译 | 同平台采用一致工具链、目标架构、优化级别、运行库及 LTO/调试检查策略；MsQuic 的 C 与其它模块的 C++ 分别记录编译命令。统一关闭逐包日志、采样器等额外开销 |
| 线程 | 相同 UDP socket 数、实际处理线程数、生产者数及绑核/调度策略；单 worker 主对比中限制 MsQuic 的分区/RSS 并行度，不能拿它的多 worker 默认设置对比 base 单线程 |
| 流量 | 相同 payload 内容/大小、pps、有效字节率、突发分布、方向、测量时长和对端能力；诊断头包含在同一 payload 预算内 |
| 批量和在途量 | 相同请求 batch、接收布局、最大在途发送数及接收数，并记录实际系统调用/完成批量。首组使用 batch=1、单在途接收；不得把 base 单 buffer 与参考多预投递配置当成严格等条件比较 |
| 卸载 | GSO/GRO/USO/URO 的实际启用状态一致；先测全部关闭，再测共同支持的能力交集。不支持的组合不参与同条件排名 |
| socket 选项 | 对齐 SO_RCVBUF/SO_SNDBUF 的实际生效值、bind/connect 方式、双栈策略、ECN/DSCP、目的 IP、时间戳等元数据获取与解析工作；记录 OS 对请求值的调整 |
| 数据处理 | 相同校验、序号统计、拷贝策略、缓冲区大小/上限和发送内存持有规则；不能一方逐包复制、另一方直接借用却把差异归因于接口形式 |
| 驱动与计量 | 相同持续时间/预热/排空、CPU 计量窗口和统计归一化方式；计入待测侧全部必要线程，分别记录对端 CPU，不把单个 worker CPU 与另一方进程总 CPU 相比 |

有些能力或内存所有权接口无法完全对齐。优先用原有配置在公共能力交集内比较；确需验证专用参数补丁时只修改独立副本中的控制项，保留差异，不重写参考收发核心。仍无法对齐的实现组合明确标为“原生配置参考”，列出差异，不纳入严格同条件 CPU 结论。特别是 QUICHE Windows readiness 与 MsQuic IOCP 的原生机制差异，需要分别归因；不能为统一名称把它们改写成同一条收发路径。

首先在上述共同配置中测试纯发送、纯接收、UDP echo，以及 idle/稀疏/固定速率/饱和负载。基础组统一 batch=1、关闭卸载、一个 UDP worker、一个在途接收。随后仅在实际支持且可对齐时扩展发送 batch=8/32/64、收包分区、卸载及多 socket/生产者；报文覆盖 64/256/1200 字节和较大 payload。未实现的接收分区不能通过额外分配多个完整 buffer 补齐测试配置。

固定数组方案下，回调 echo 往往需要复制发送数据，协程串行 echo 可以借用到发送完成，这会影响 CPU 和并发度。主结论必须来自包括 QUICHE/MsQuic 在内的相同拷贝策略/相同在途数量配置。各自自然用法可作为独立补充，分别记录拷贝字节数与在途量，不能混入同条件结论。

同时提供固定速率和饱和吞吐两类结果。记录进程 user+system CPU、CPU 时间/成功收发逻辑数据报、pps、带宽、P50/P99 延迟、丢包、系统调用与内存；不要把 GSO 聚合块当一个包计算成本。排除日志、校验工作差异，使用校验序号确认实际完成量，说明回环/真实网卡以及双方 CPU。

随机或 ABBA 顺序交替运行，预热后至少 8 轮；报告中位数和分布/置信区间。吞吐提升同时 CPU 上升不叫降 CPU，任何单平台/单负载的回退都单独说明。性能目标在基线测得后量化，不预设协程一定优于回调。

**验收时同时检查以下条件：**

- 固定发送速率、相同有效完成量、报文大小和拷贝策略下，分别报告 base 回调、base 协程相对本地 QUICHE/MsQuic UDP 的 CPU 时间/逻辑数据报及相对差值；优化前后自比作为辅助结果。发送和接收分别统计，echo 不把两个方向混成一个未说明的包数。
- CPU 占用率统一说明按单个逻辑 CPU 归一化还是整机归一化；同时记录 user/system CPU。条件允许时补充整机中断、软中断或 Windows DPC 开销，避免把处理工作移出进程后误认为系统总成本降低。
- 丢包率、正确性、P99 延迟、队列长度和内存占用不能因优化明显恶化；用收发序号验证有效完成量，不能因漏包、少处理或延迟积压而出现“CPU 更低”。
- 单独测空闲与稀疏流量：没有为性能新增周期轮询/唤醒，协程等待和回调订阅都应让 loop 正常休眠。关闭期间只处理必要完成，不自旋等待。
- 回调构建 ON/OFF、协程开启后的自身基线、两套 API 混用均要覆盖。所有支持的平台都执行对应组合，不能只给一个平台或一个模式的最优结果。
- 每项优化保留前后数据；稳定回退应定位到分配、系统调用、调度、唤醒或拷贝等具体来源，并修正或回退。不同平台表现不一致时允许保留不同的平台实现，不能宣称统一优化对所有场景有效。
- 每组报告附实际生效配置、参考提交/补丁和原始计量数据。条件不一致或参考 UDP 实现未实际运行，就不能给出“比 QUICHE/MsQuic 更省 CPU”的结论；缺失的组合明确列出。

以上是验证准则，不是已经达到的性能结论。固定单接收数组减少管理成本，也限制接收并行度；如果压力测试暴露性能瓶颈，应先给出数据及最小改动建议，不能未经评估自动恢复多缓冲池设计。

验证环境与覆盖边界如下；具体已完成轮次见关联验证记录：

- Windows：当前电脑，IOCP/WFMO，两种协程构建配置。
- Linux：`10.86.32.209` 交叉编译，使用指定 OpenWrt GCC 12.3 工具链及对应目标架构的链接参数。通过 adb 连接 `10.86.32.40` 部署与测量。
- macOS：`10.86.36.5`，kqueue 与 callback/coroutine 对比。
- Android：上述 Linux 验证不等于 Android 验证；需单独选择 NDK/API level 和设备，未验证时明确标注。

本节保留完整验收目标；已实现的功能、实际完成的验证和 UDP CPU 对比见 [实现与验证记录](004-udp-socket实现与验证.md)。未在验证记录中列出的场景，不视为已经验证。

## 14. 实施阶段与当前边界

下表保留原有分阶段标准，作为后续修改的检查依据。阶段 1～4 已有对应实现，TCP 也已落地；是否完成全部平台/边界验证，以第 13 节引用的记录为准，不能把“代码存在”视为全部验收达标。

| 阶段 | 内容 | 完成标准 |
| --- | --- | --- |
| 1：契约与地址 | Datagram/结果/view 有效期、固定数组与 Storage、地址转换、能力表示、错误与发送队列上限 | API 契约测试；没有 QUICHE/MsQuic 公共依赖 |
| 2：基础回调收发 | POSIX recvmsg/sendmsg、Windows IOCP、显式关闭与排空、WFMO 回退 | 三平台 ON/OFF 基础测试，契约检查有效，正确关闭无 UAF |
| 3：协程 | 三类 awaiter、corral finally 清理、回调/协程混用、接收操作并发检查、anyOf 与异步取消、两种 echo demo | 正常/异常/取消均先关闭再析构，完成次数与内存生命周期可验证 |
| 4：批量与卸载 | sendmmsg、可选接收数组分区/recvmmsg、GSO/GRO、USO/URO、故障降级 | 每项结果与报文边界保持正确，固定容量与 view 有效期不变 |
| 5：UDP 压测与对比 | 同条件下比较 base 回调/协程与本地 QUICHE/MsQuic UDP，输出多平台 CPU/延迟/吞吐报告 | 实际参考路径、参数和原始数据可核对；不扩展为完整 QUIC 或任务/Timer 混合压测 |

复杂度主要集中在 Windows 取消后退休、部分发送结果、固定数组的安全复用和 Executor 退出协调；POSIX 普通收发本身相对直接。不要第一步把所有卸载和调度优化同时引入，否则难以识别 CPU 收益来源。

当前地址与 socket 实现已集中到 `network/`，CMake 已纳入 TCP/UDP 与条件编译的 awaiter。继续复用 EventLoop 分发和 Executor 的 nursery 关闭流程，不新增 UdpSocketContext、自动关闭登记表或 Executor 退出条件。后续性能调整须单独说明最小改动及实测收益，不能为减少重复代码随意合并协议热路径。

## 15. 参考索引

以下链接提供本库文件与外部公开源码入口；上游链接不代表本次设计所检查快照的版本标识。

- [当前 EventLoop](../event_loop.h)：readiness、ET/LT、人工通知及 owner-thread 契约。
- [当前 IOCP 后端](../iocp_event_loop.h)：NativeCompletion、AssociateHandle、禁止同 socket 混用 readiness。
- [当前 Executor](../executor.cc)：Run 退出、nursery 清理、loop 销毁顺序。
- [当前 BufferPool](../buffer_pool.h)：所属线程与字节对齐限制。
- [当前 TimerAwaiter](../coroutine/timer_awaiter.h)：awaiter 组织方式；同步取消能力不能直接套用至 IOCP。
- [QUICHE UDP API](https://github.com/google/quiche)：PacketInfo 与批量 read 结果。
- [QUICHE PacketReader](https://github.com/google/quiche)：缓冲区复用与时间采样。
- [QUICHE GSO writer](https://github.com/google/quiche)：CanBatch 分组约束。
- [MsQuic datapath 类型](https://github.com/microsoft/msquic/blob/main/src/inc/quic_datapath.h)：接收链与 route/metadata。
- [MsQuic Linux 能力探测](https://github.com/microsoft/msquic/blob/main/src/platform/datapath_linux.c)：GSO/GRO 探测。
- [MsQuic epoll datapath](https://github.com/microsoft/msquic/blob/main/src/platform/datapath_epoll.c)：mmsg、缓冲区与卸载失败处理。
- [MsQuic Windows datapath](https://github.com/microsoft/msquic/blob/main/src/platform/datapath_winuser.c)：USO/URO、WSA 扩展函数、完成和引用释放。
- [MsQuic kqueue datapath](https://github.com/microsoft/msquic/blob/main/src/platform/datapath_kqueue.c)：非 Linux 平台实现参考。
