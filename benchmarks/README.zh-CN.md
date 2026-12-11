# 功能与性能验证记录

2026-12-10，Windows x64，MSVC 19.44.35222，Ninja Release，C++20。

## 功能验证

- 补齐哈希表通用 API 后，Debug、Release、Release + AddressSanitizer 各 30 项通过，包含 SSE2 与 portable 的新增 API 测试。
- 上一轮 `BASE_USE_FMT=ON` 使用本机 fmt 10.2.1 的 header-only target，28 项通过；本轮未改动日志后端，未重跑该配置。
- 覆盖 IOCP、WFMO、UDP 回环、取消/自取消、timer 重用、execution 注销、move-only/大对象/过度对齐回调。
- 新增状态不变量、日志过滤/并发限频，以及无 sink、禁用 sink、FATAL 参数抛异常、非法 StatusOr 解引用时的终止测试。
- 哈希表通过 SSE2 与 portable 两种实现的 25 万次随机差分操作，以及碰撞、环绕、删除、扩容、分配失败、对象析构和对齐测试。
- 新增字符串随机差分、透明查询、复制/移动、allocator 传播和资源归属、PMR、node handle/merge、异常注入测试。接口契约见[容器说明](../FLAT_HASH_MAP.md)。
- Linux/macOS 后端已迁移并清理遗留的 clock 模式查询；本机无对应环境，未编译或实测。NEON 路径尚未在 ARM64 验证。

## 性能记录

每项运行 7 轮，下表为 base 的 ns/op 中位数。未固定 CPU 核或频率，结果不能外推为所有平台/业务负载的 CPU 保证。每项另跑一遍统计普通及过度对齐 new 分配，计数阶段不计入计时。CSV 同时包含进程 CPU 时间和周期；短用例的 CPU 时间分辨率不足，主要记录耗时及分配数。

### 整数 socket 注册表

键为打乱的 `i * 64 + 4`，值为 `unique_ptr<uint64_t>`；预先 reserve。命中/未命中各 400 万次，删除同一键再插入 25 万次。此分布接近对齐的 Windows 句柄，不代表所有整数分布。

| 操作 | 元素数 | base ns/op |
|---|---:|---:|
| erase_insert | 16 | 41.58 |
| erase_insert | 256 | 39.88 |
| erase_insert | 4096 | 40.22 |
| erase_insert | 65536 | 61.36 |
| lookup_hit | 16 | 2.40 |
| lookup_hit | 256 | 2.08 |
| lookup_hit | 4096 | 2.34 |
| lookup_hit | 65536 | 4.17 |
| lookup_miss | 16 | 2.29 |
| lookup_miss | 256 | 2.23 |
| lookup_miss | 4096 | 4.17 |
| lookup_miss | 65536 | 7.84 |

上表已更新为补齐通用 API 后的复测数据。查询不分配；删除再插入的分配来自测试值的 `make_unique`。reserve 时 base 的控制字节和槽位已经合并为一次整表分配；普通元素没有逐元素节点分配。

### 直接保存回调

本节及下方 UDP 数据保留上一轮的 base 测量结果；本轮主要扩展哈希表 API，未重跑这两组性能数据。

捕获大小 520 字节，每项 20 万次；task 每 1024 个调用一次 RunOnce。

| 操作 | base ns/op | 分配次数/操作 |
|---|---:|---:|
| execution_register | 52.53 | 1 |
| execution_run | 203.57 | 0 |
| task_post_run | 67.89 | 0 |
| timer_create | 88.81 | 2 |
| timer_rearm | 23.35 | 0 |

task 的零分配指缓存预热后的统计阶段，首次创建节点仍分配。Timer 的 2 次分配分别是 Timer 对象和包含回调的共享节点；execution 合并为一个共享节点。独立测试确认右值回调在 task/delayed task/timer/execution 中均为 0 次拷贝、1 次移动，可复制左值复制 1 次。

### UDP 混合示例

base 跑 7 轮，每轮 1000 次迭代，均成功回显 16000 个包，并执行 1000 个 delayed task 和 1000 次 timer。各轮统计值的中位数：RTT p50 为 122 μs，p99 为 756 μs；delayed lateness p50 为 416 μs，p99 为 999 μs。尾延迟受系统调度影响。

## 复跑

```sh
cmake -S base -B build -DCMAKE_BUILD_TYPE=Release -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON -DBASE_BUILD_BENCHMARKS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
./build/benchmarks/base_hash_map_benchmark
./build/benchmarks/base_callback_benchmark
./build/examples/base_event_loop_example 1000
```

多配置生成器在可执行文件目录下追加 `Release`，Windows 可执行文件追加 `.exe`。基准目标默认关闭。
