# EventLoop 独立样例与对照验证

基础库、样例和新实现基准使用 C++20。样例不需要 QUICHE/MsQuic；真实旧实现对照是单独的可选目标。编译要求见上级 README；下文历史性能记录保留当时的工具链条件。

生产接入更新（2026-11-17）：rquic 已直接使用 base EventLoop/Clock，QUICHE 适配位于 `rquic/quiche/`。旧 loop 源码已删除；开启 `BASE_COMPARE_RQUIC` 时必须额外设置 `-DBASE_LEGACY_RQUIC_ROOT=<冻结源码绝对路径>`，例如检出 `c08d12a04` 的独立工作树。该基线为“旧 EventLoop + base Clock”，不能用于冒充更早的完整旧时钟基线；历史报告保持原测试口径。

## 日志

EventLoop 使用 `base/logging.h`：系统调用/清理失败和无效完成项为 Error，非法参数及负 execution 等待时间修正为 Warning；可能重复触发的异常按日志点限流 5 秒。停止后的拒绝、ET 重臂拒绝、撤销不存在的注册等诊断使用 Debug，迟到 socket 通知使用 Trace。正常超时、EINTR 重试和任务执行不打印默认日志。Linux 的 epoll_pwait2 运行时探测回退打印一次 Info。

宿主通过 `base::SetLogger()` 注入 sink，未安装时不输出日志；注册操作应在工作线程启动前或完全停止后执行。测试和示例安装只输出 Warning/Error 的控制台 sink。日志不改变 Status 返回、取消或清理顺序；系统错误码在打印前保存。CHECK/FATAL 不依赖日志是否启用，始终保留终止语义。

## 构建与运行

CMake 库目标为 `base`，链接别名为 `base::base`，Windows 静态库为
`base.lib`（Linux/macOS 为 `libbase.a`）。Visual Studio 解决方案中的库、测试、
样例和基准项目统一显示在 `base` 逻辑分组下；磁盘构建目录仍由 `-B` 指定。

```powershell
cmake -S base -B build-base -G "Visual Studio 17 2022" -A x64 `
  -DBASE_BUILD_TESTS=ON -DBASE_BUILD_EXAMPLES=ON
cmake --build build-base --config Release --parallel 6
ctest --test-dir build-base -C Release --output-on-failure
.\build-base\examples\Release\base_event_loop_example.exe 500
```

Linux/macOS 使用对应单配置 CMake 构建目录，并去掉可执行文件路径中的 `Release` 和 `.exe`。Linux 的历史执行入口及实测记录见下文；macOS 仍无本地运行结果。当前 Clock 固定使用 steady clock，无需模式开关。

`event_loop_example.cc` 直接使用 base API，实现 UDP 回环 echo，默认 500 轮：每轮 16 个普通任务发送数据，同时触发一个 250μs 延迟任务、一个 Timer，并取消一个延迟任务、取消再重设 Timer。最终核对包序号、回包数、普通/延迟/Timer 回调数，输出 RTT 与延迟任务的超期分布。超时、丢包、重复、取消回调误执行均使程序失败，不静默跳过。

socket 路径参考 `rquic/quiche/socket.cc` 的 EnsureRegistered、OnReadable、OnWritable：

- 使用非阻塞 socket；readable 回调持续读取至 WOULDBLOCK。
- 当前三个后端都宣告支持 ET 使用契约，保持 writable 兴趣；发送到 WOULDBLOCK 后等待 writable 再恢复，不反复注册/撤销。
- `RearmSocket` 在当前 ET 后端应返回 FailedPrecondition，样例检查这个结果。非 ET readable 的逐位重臂由独立测试后端验证，未宣称当前已有真实 LT 后端。
- Windows 的 WSAENOBUFS 另走延迟重试，避免误以为它一定会收到 FD_WRITE。本机正常 UDP 样例没有强制制造 ENOBUFS。
- `base_socket_event_loop` 使用 TCP 回环夹具稳定制造两次发送阻塞，检查 writable 恢复；这补充了通常难以稳定制造背压的回环 UDP 场景，不代表运行完整 QUICHE 协议栈。

## 顺序、取消和精度测试

`base_task_stability` 覆盖 600 个延迟任务/Timer 的精确同 deadline 顺序、取消跳过、相同 deadline 不变更顺序、取消后重设获得新顺序。为排除真实时钟读数差异，调度器层测试通过 SetDeadline 统一测试期限并更新堆位置；不直接修改已经入堆的条目。真实 loop 的精度单独测量。

该测试显式启用 steady clock；另以 owner 和四个并发生产者混合投递 20,000 个普通任务与 20,000 个延迟任务（100μs/1ms/5ms）。每个任务有独立 ID，逐项检查恰好一次执行、owner 回调线程、普通任务的生产者内 FIFO，以及延迟任务不早于投递前采样时间加 delay；全部完成后再等待一轮检查残留回调。这个公开 API 时间检查是实际内部 deadline 的下界，不能替代上述精确同 deadline 测试。输出 `accuracy,clock_mode=steady,...` 供验证报告保存；普通任务没有预约 deadline，其排队时延单独由基准测量。

同 deadline 的延迟任务与 Timer 按调度序号先后执行，没有 Timer 类型优先级。普通任务与延迟任务独立管理：一轮先执行完整普通任务快照，再执行到期定时快照，I/O 分发后再次处理 cutoff 内新到期的定时条目。取消固定 128 项任务上限，不承诺所有类别全局 FIFO。Timer 改期会更新调度序号，相同 deadline 的无变化 SetDeadline 是例外；取消再设置则获得新序号。

owner 和跨线程普通任务分别使用可复用 vector，swap 快照后按共同提交序号直接归并执行；owner 延迟任务直接入堆，跨线程延迟任务使用独立提交缓冲。`base_task_stability` 验证两条路径的顺序、取消、cutoff，以及 4096 项快照一次执行完成而新增任务留到下一轮。socket 测试另将两轮各 4096 项普通任务与 96 个 socket、延迟任务及 execution 混跑。快照限制本轮集合，不限制已有任务的耗时，因此不能据此保证大批量下的定时/I/O p99。

首次定时就绪检查在普通任务批次结束后取时；批次中到期的旧任务在原生等待/I/O 分发前执行。`TimersDueDuringTaskBatch` 用耗时普通任务验证这一顺序，同时验证批次内取消的 Timer 不执行、重设的 Timer 留到下一轮。没有新增固定 tick、忙等或额外定时堆扫描。

取消压力包含 2,000 个延迟任务和 2,000 个 Timer、重复取消、取消后重设、RAII 取消、就绪批次提取后的取消、较早回调取消后续回调，以及捕获对象释放。普通任务取消即释放回调捕获；可复用 Timer 取消后保留回调，析构时才释放捕获，这两种寿命分别验证。现有 `base_event_loop` 还验证多生产者任务、嵌套投递、Timer 自重设/自销毁和模型对照。

`base_task_storage` 验证具体 callable 合并分配后的空回调、std::function/AnyInvocable 兼容、move-only、大捕获和 64 字节对齐、取消即时析构捕获、自取消期间的资源存活、loop 析构后句柄跨线程销毁，以及停止后拒绝右值回调仍释放其捕获。具体 callable 走转发重载；显式传入 Task 时保留原类型擦除路径。

精度测试分别收集 100μs、1ms、5ms 的延迟任务及 Timer 样本，验证不早于请求期限执行，并报告超期 p50/p99/max。延迟任务期限在 API 调用前采样，因此超期包含调用开销；Timer 使用明确的绝对 deadline。测试不使用易受开发机调度噪声影响的固定 p99 阈值；功能通过不等于精度预算通过。

Windows 的 `base_iocp_wait` 使用 steady clock 验证有限空等待、IOCP 完成项打断后的提早/推迟改期、取消后 poll、无限等待的跨线程唤醒，以及内核可能已投递通知时销毁 loop。当前 timer 和 socket WSAEVENT 均通过 wait completion packet 直接进入 IOCP，不使用 threadpool wait 转发。测试另外反复验证原生批次内撤销 socket、同 fd 重注册、出队前取消及句柄数量无持续增长；ASan 补充检查旧 CQE 的借用指针寿命。

一次性任务使用单个函数指针分派执行/清理，具体捕获继续由 `std::optional` 管理；可复用 Timer 单独保留回调。共享生命周期中的 owner 元数据与引用计数、高频序号与接收标志分别隔开，减少跨线程写入干扰；任务仍持有共享生命周期，不借用裸指针代替所有权。

正延迟任务和 owner 大节点普通任务（节点至少 512 字节）尝试复用内存。每个 scheduler 仅缓存 owner 首次选择的一种分配形状，单块不超过 1024 字节、保留上限 1 MiB；其他形状直接分配。只有 owner 访问空闲链表，其他线程直接分配/释放，最后一个控制块释放后销毁缓存。普通 owner 快照执行后及时释放槽位，生产者快照仍批量释放。`base_task_storage` 验证重复使用 64 字节对齐的任务、捕获内容不串用、owner/其他线程并发分配释放，以及 scheduler 销毁后的跨线程最终释放。缓存不推迟捕获资源析构，也不改变取消契约。

期限堆全部到期时可按 deadline/sequence 整批排序并转移到就绪快照，避免逐个出堆修复索引；有未来任务时仍走原堆路径。cutoff、就绪 generation、无限期限及回调内取消/改期规则保持一致。`base_task_stability` 覆盖这些边界和普通快照执行到中途 Stop。

Linux eventfd（非 semaphore）一次成功读取即清空计数，不再额外读取 EAGAIN；一次性 timerfd 将到期确认合并到下一次等待的设定/解除中。socket 仍必须读取到 WOULDBLOCK。`base_event_loop` 在无限等待下反复交接唤醒，避免有限等待掩盖通知丢失。时间戳换算测试覆盖正负四分之一纳秒、微秒边界和饱和，仍向未来取整。

Linux 64 位目标在 glibc 没有 `epoll_pwait2` 封装、目标 UAPI 头文件提供 `__NR_epoll_pwait2` 时，可直接调用内核接口，显式使用 `__kernel_timespec`，不硬编码调用号。CMake 编译检测与运行时探测都通过后才使用；旧头文件、32 位目标及运行时 ENOSYS 仍回退。不要为交叉编译混入宿主头文件；`BASE_FORCE_TIMERFD=ON` 可单独验证回退路径。

Linux 等待路径直接把剩余微秒转换为 `timespec`，避免重复经过 Duration；`Wait` 内的零期限轮询和无限等待不读取当前时间，有限等待在 EINTR 后仍重新计算。窄 `time_t` 保留饱和处理，epoch 同步不会改变相对等待。`base_event_loop` 与 `base_clock_sync` 覆盖微秒边界、到期后零轮询、超长有限等待被唤醒。单次空等待的 CPU 只有数十微秒，需保留首次调用成本、交替顺序和逐轮数据，不能通过预热或只选较好的轮次宣称没有开销。

IOCP 常规批量出队容量为 16，与内置 MsQuic worker 一致；这不是普通任务快照上限。前一批出现真实 socket 就绪时，下一次正的有限等待先用 NtRemoveIoCompletion 尝试取一个完成项，命中后省去本轮 timer 设置；未命中则重读 Clock 后进入原高精度等待。没有新就绪事件就停止预查询，避免空闲 socket 给每次定时唤醒增加查询。`base_iocp_wait` 一次提交 257 个完成项，并混入普通/延迟任务，检查跨多个原生批次的 FIFO、payload、owner 线程、准确执行及继续推进。未出队的完成项仍留在 port，测试不依赖具体批次容量。

该测试另覆盖 socket 活跃后的原生完成项突发、Timer 改期/取消、有限/无限等待及不同 loop 切换；用独立 wait packet 投递非零 key/字节数及成功/失败状态，并故意让上下文的 OVERLAPPED.Internal 与完成状态不同，检查原始完成字段被正确转发。这里验证原生接口契约，不等于已完成真实 MsQuic runtime 接入。

## Windows WFMO 可选后端

默认 `base::CreateEventLoop()` 仍创建 IOCP。显式选择 readiness 后端：

```cpp
auto loop = base::CreateEventLoop(base::EventLoopType::kWfmo);
// 检查 StatusOr，在工作线程调用 (*loop)->Bind() 并检查结果后，
// 使用同一套 PostTask / PostDelayedTask / Timer / socket API。
// 结束生产者和 I/O 后，在工作线程调用 (*loop)->Close()；随后可异线程析构。
```

WFMO 直接等待 WSAEVENT 和一次性高分辨率 timer，不需要 wait completion packet 或辅助线程；共享现有任务、取消和 RegisterExecution 调度逻辑。最多注册 62 个 socket，超出返回 ResourceExhausted；`native_handle()` 返回 nullptr，不支持 IOCP 原生完成项接入。需要 MsQuic Windows 原生完成模型时仍使用 IOCP。此后端保持 ET 使用契约，读到 WOULDBLOCK、写阻塞后等待 writable；不用毫秒取整或忙等换取基准成绩。

Windows 新增 8 项 CTest：公共 EventLoop、steady/sync clock、任务稳定性、任务存储、execution、socket 复用测试及 WFMO 专项测试。原通用 socket 压力的 IOCP 路径仍使用 96 个注册，WFMO 路径使用其上限 62 个；专项额外验证第 63 个注册失败、撤销后恢复、持续唤醒下的 socket 轮转和句柄清理。

`base_wfmo_event_loop_benchmark` 使用相同测量源码，仅显式选择 WFMO。脚本支持独立选择待测可执行文件，并可增加当前 IOCP 为第三方参照：

```powershell
python base/benchmarks/run_comparison.py --bin-dir build-base/benchmarks/Release `
  --base-executable build-base/benchmarks/Release/base_wfmo_event_loop_benchmark.exe `
  --compare-iocp --output base/benchmarks/results/wfmo-standard --repeats 5
python base/benchmarks/run_media_comparison.py --bin-dir build-base/benchmarks/Release `
  --base-executable build-base/benchmarks/Release/base_wfmo_event_loop_benchmark.exe `
  --compare-iocp --profile workload --output base/benchmarks/results/wfmo-media --repeats 5
```

捕获场景和 5ms 精度分别追加 `--suite owner-captures`、`--suite precision-5ms`，使用新的输出目录。三方结果中的 base 表示所选 WFMO，base-iocp / base_iocp 表示本次同代码的 IOCP，不是历史版本；日志保留可执行文件路径和哈希。`--compare-iocp` 的媒体入口目前限定 Windows workload；600 秒长稳不自动运行。

## 与当前 rquic 对照

默认对比统一使用 **steady 调度时钟**：测量主程序在创建 loop 前分别调用 `base::EnableSteadyClock()` / `rquic::EnableSteadyClock()`，不依赖两侧默认开关，也不执行 epoch 同步。每个 RESULT 输出 `clock_mode=steady`；脚本校验该字段，并写入 metadata、CSV 和逐轮报告。用于统计 wall time 的 `std::chrono::steady_clock` 不代替这项配置。两侧程序都必须重新构建；`--base-before` 也只能使用明确记录相同 steady 模式的版本，缺少字段的历史程序会被拒绝，不能与本轮混用。

```powershell
cmake -S base -B build-base -DBASE_COMPARE_RQUIC=ON
cmake --build build-base --config Release --parallel 6
cmake --build build-base --config Release --target rquic_event_loop_benchmark --parallel 6
python base/benchmarks/run_comparison.py `
  --bin-dir build-base/benchmarks/Release `
  --output build-base/comparison-results --repeats 5
```

旧实现目标默认不参与 ALL 构建，须显式构建 Release：当前 vendored QUICHE 的 Debug 匿名联合在本机 MSVC 上报 C2926，不为基准改写上游源码。旧实现头本身要求 C++20，所以只有旧对照程序用 C++20；不会提升 base 的标准。

优化前后复测可先保存改动前的 Release base 可执行文件，再给脚本追加 `--base-before <保存的可执行文件路径>`。脚本将其标记为 `base-before`，与当前 base 和旧 rquic 串行交替运行相同负载，记录三个文件的 SHA-256；逐轮报告同时列出优化前后的 cycles、循环次数及定时 p99。应使用新的输出目录保留历史测量，避免拿不同日期、不同日志配置的两组样本直接归因于某项优化。

回调捕获大小的补充对照使用 `--suite owner-captures --repeats 5`，分别运行 16、48、128、512 字节 callable，每项 200 万次、批量 1024，校验完成量、FIFO 和捕获内容。两侧程序需先编译包含 `tasks_16` 等场景的新测量主程序；旧版本可执行文件不支持这些新增场景。该套件单独输出，不改变默认 12 场景，不能替换原 `tasks` 基线来选择更好看的结果。

Windows CPU 计数校准使用 `--suite accounting --repeats 5`，两侧须重新构建支持该场景的程序。`accounting_dense 1000` 连续执行 1000 份计算；`accounting_intermittent 1000 1000` 将相同份数放在 1ms Timer 回调中。每份执行至实测 thread cycles 至少增加 1,000,000，输出 `work_cycles` 与包含等待/计数开销的总 `cpu_cycles`。这用于核对 CPU 时间计数对间歇负载的可靠性，不用于证明某侧性能更好，不改变正式工作量，也不将 cycles 换算为秒。若大量可观测计算仍被记作 0 或很低的 CPU ms，应保留原值、单独报告 cycles，不能按该时间比值判断 CPU 回退。当前 Windows 实测见验证报告第 23 节；其他平台需按其计数工具另行校准。

两个程序编译同一个 `event_loop_benchmark.cc`，使用薄的测量适配器调用各自真实 API。Windows 旧目标直接编译本分支的 Win32WfmoLoop、ScopedDelayedTask、RquicClock 和必要 QUICHE 支持源码；通过 `Win32WfmoLoopWithOwnership::Create` 保留正式入口的 timeBeginPeriod(1)。Linux 使用本分支 LibeventQuicEventLoopWithOwnership 正式入口和仓库内 libevent，保留 precise timer 配置。不使用旧实现的模拟替身，不把 std::map 微基准当作旧 EventLoop。

每个场景、每轮、每个后端均启动独立进程，串行执行并交替后端顺序，避免旧计时配置和同时跑压测相互干扰。保留原始 JSONL、环境元数据及汇总 CSV。普通任务以 FIFO 和完成数量校验；跨线程负载验证每个生产者顺序；网络负载核对每个包的序号和数量。

对齐后的连续复验使用 `--repeats 5`。每完成一轮，脚本生成独立的 `round-01.zh-CN.md` 至 `round-05.zh-CN.md`，记录所有场景的 CPU 时间、cycles、wall time、RunOnce 和延迟指标，以及该轮 owner 普通任务是否同时达到 CPU 时间和 cycles 不高于当前 rquic。每项是该轮的单次样本，跨轮中位数仍见 `summary.csv`；原始记录保留每个进程的起止 UTC。五轮全部保留，不删除或重跑替换不利样本。

Windows 可追加 `--affinity-mask <掩码>` 做固定核心的补充对照，两个脚本均支持；未传参数保持系统默认调度。先用 GetLogicalProcessorInformationEx 查询目标机拓扑，再选择相同类型、不同物理核心的逻辑 CPU。例如本次机器的 `0x14` 对应 CPU 2、4，不能直接套到其他机器。脚本只限制自身及继承掩码的测试子进程，记录原始/实际掩码，不设置系统优先级、频率或电源策略。固定核心结果与默认调度结果分别保存，不能选择性替换较差的数据。

需要定位 Windows 原生等待、线程调度或中断成本时，可在管理员 PowerShell 的仓库根目录执行 `./base/benchmarks/record_windows_cpu_profile.ps1`。它使用随附 WPR 配置分别采集两侧的短 Timer、1ms 延迟任务和 socket，输出到新的本地 results 目录；仅停止/取消自己成功启动的唯一命名录制实例，不自动提权或修改安全策略，也不运行 600 秒长稳。所有采集完成后才生成 `complete.json`。当前脚本已通过语法及 WPR 配置解析，管理员实际采集链尚待验证。跟踪会扰动负载，不能用带跟踪数据代替正式五轮对照，详见验证报告第 27.4 节。

| 场景参数 | 意义 |
| --- | --- |
| `tasks 2000000` | owner 分批投递并完成 200 万普通任务 |
| `cross_thread 1000000` | 4 个生产者总计投递 100 万普通任务 |
| `delayed 500000` | 1ms 延迟任务，分批投递并完成 50 万个 |
| `cancel 1000000` | 100 万延迟任务在到期前全部取消，清理提交队列 |
| `timer_cancel 1000000` | 同一个可复用 Timer/Alarm 设置、取消 100 万次 |
| `socket 20000` | 每轮 32 个 256 字节 UDP 包，共 64 万包，读到 WOULDBLOCK |
| `mixed 3000` | 9.6 万 UDP 包、9.6 万普通任务、3,000 延迟任务、3,000 Timer、3,000 次任务取消 |
| `precision 2000 100/1000` | 串行延迟任务精度，分别请求 100μs、1ms |
| `timer 2000 100/1000` | 相同期限的可复用 Timer/Alarm 精度 |
| `idle 3000` | 空闲阻塞约 3 秒 |

比较主指标是**相同完成工作量的进程 CPU 时间与 CPU cycles**，辅助观察 wall time、任务延迟、Timer 超期与网络延迟；不能只看 CPU%。GetProcessTimes 对短突发负载可能显示 0 或明显量化跳变，因此补充 [QueryProcessCycleTime](https://learn.microsoft.com/en-us/windows/win32/api/realtimeapiset/nf-realtimeapiset-queryprocesscycletime)，包含进程内生产者和辅助线程。cycles 不换算成秒；频率、混合核心调度和后台负载仍会影响数据。报告的是各次 p99 的中位数，不是将所有样本混成一个总体 p99。

## 持续媒体与 execution 验证

合并后保留两套历史负载：`run_media_comparison.py --profile workload` 使用 `media_workload.cc` 的 `media` / `media_execution`，`--profile window` 使用 `media_benchmark.cc` 的 `media_10mbps_60fps_v1` / `media_execution_v1`。Windows 默认 workload，Linux 默认 window；两侧对照必须选择同一 profile。两套增强负载的计算预算、统计格式不同，不能跨 profile 比较 CPU。脚本元数据分别记录 implementation_profile。下文先描述 workload，再描述 Linux 历史 window 入口。

`base_execution` 是独立的 API 契约测试：可控 Wait 后端核对有限提示以回调入口计时、多个提示和 Timer 取最早期限，并验证零/负/无限提示及撤销；真实平台验证有限推进和跨线程任务唤醒。它与既有快照、自撤销、停止及捕获寿命测试共同覆盖 RegisterExecution。启用现有 MsQuic ABI 检查后，当前 Windows CTest 共 21 项（含 8 项 WFMO 验证）。

两个对照程序共用 `media_workload.cc`，`media 20` 对应验证规范的 `media_10mbps_60fps_v1`：预热 2 秒并排空后，测量单向 UDP payload 10Mbps@60fps 共 20 秒，混入每帧 18 个普通任务、100μs/1ms/5ms 延迟任务、独立 5ms Timer 和两类取消。帧期限按绝对时间推进，不以接收完成作为下一帧的前提；测量窗口后最多排空 5 秒。完整核对序号、payload、线程、执行次数及取消项零回调。

`media_execution 20` 仅用于 base，在相同负载上增加模拟协议推进：每帧一个 32 次整数运算的工作项，每次回调至多处理其中 16 次；另有 5ms 协议期限及每秒一个自撤销 observer，验证捕获寿命。覆盖零、有限、无限等待提示及动态注册；它不是实际 MsQuic 集成，也不能把额外工作成本当成新旧同工作量对照。

```powershell
# 先完成构建与功能测试，再串行运行以下套件。
python base/benchmarks/run_comparison.py `
  --bin-dir build-base/benchmarks/Release `
  --output build-base/comparison-standard --repeats 5
python base/benchmarks/run_comparison.py `
  --bin-dir build-base/benchmarks/Release --suite owner-captures `
  --output build-base/comparison-captures --repeats 5
python base/benchmarks/run_media_comparison.py `
  --bin-dir build-base/benchmarks/Release `
  --output build-base/comparison-media --repeats 5
```

持续场景脚本依次运行 base 公共负载、旧 rquic 公共负载及 base execution 增强负载，偶数轮反向，合计 15 个独立进程。保存每秒进度、资源和码率/帧率、逐轮报告、原始日志、CPU user/kernel 时间与 cycles，以及超期 p50/p99/max；校验 steady 模式、固定完成量、实际收发跨度超过 10 秒及平均码率/帧率 ±1%。失败轮次保留并使脚本失败，不用低完成量参与性能排名。

单侧 `media_execution 1` 可用于 Debug/ASan 快速校验，但其 `load_ok=0` 是因为收发跨度不足 10 秒，不能代替正式对照。workload 入口只接受 1–30 秒；**600 秒长稳使用下文独立 window 入口，需先输出常规报告并获得用户确认，不加入默认脚本或 CTest**。20 秒内的资源观测不代表长期无泄漏。

当前真实旧对照支持 Windows WFMO 和 Linux libevent。sunxi GCC/sysroot 和目标板测试、macOS 本地运行仍待补齐。这里也没有测 QUIC 编解码、加密、FEC、SCC、完整 Socket reader 批收发或整个业务系统的能耗。

## Linux V1–V8 入口

使用独立 base CMake 是为了验证该库可脱离生产工程构建；这里不调用顶层 `build-linux64.sh`，也不切换生产后端。以下历史数据采集时旧对照使用 C++20、base 使用 C++17，工具链为仓库旁置 GCC 10；CMake 4 配置旧 libevent 时另加 `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`。当前 base 已要求 C++20，复跑时需按上级 README 选择支持的标准库或 fmt 后端。

```sh
cmake -S base -B build-base-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$PWD/toolchains/gcc10-focal/root/usr/bin/gcc-10" \
  -DCMAKE_CXX_COMPILER="$PWD/toolchains/gcc10-focal/root/usr/bin/g++-10" \
  -DCMAKE_CXX_STANDARD=17 -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DBASE_BUILD_TESTS=ON -DBASE_TEST_MSQUIC_ABI=ON \
  -DBASE_BUILD_EXAMPLES=ON -DBASE_BUILD_BENCHMARKS=ON -DBASE_COMPARE_RQUIC=ON
cmake --build build-base-linux --parallel 6
cmake --build build-base-linux --target rquic_event_loop_benchmark --parallel 6
ctest --test-dir build-base-linux --output-on-failure
ctest --test-dir build-base-linux --output-on-failure --repeat until-fail:10 \
  -R 'base_(event_loop|execution|task_stability|task_storage|socket_event_loop|mixed_example)'
python3 base/benchmarks/run_comparison.py --bin-dir build-base-linux/benchmarks \
  --output base/benchmarks/results/linux-standard --repeats 5
python3 base/benchmarks/run_comparison.py --bin-dir build-base-linux/benchmarks \
  --output base/benchmarks/results/linux-captures --suite owner-captures --repeats 5
python3 base/benchmarks/run_comparison.py --bin-dir build-base-linux/benchmarks \
  --output base/benchmarks/results/linux-5ms --suite precision-5ms --repeats 5
python3 base/benchmarks/run_media_comparison.py --bin-dir build-base-linux/benchmarks \
  --output base/benchmarks/results/linux-media --repeats 5
```

输出目录必须是新目录，脚本不覆盖已有原始数据。Debug、`BASE_FORCE_TIMERFD=ON`、ASan 功能验证使用各自独立目录；不把这些配置的数字混入正式 CPU 排名。POSIX CPU 使用 `getrusage(RUSAGE_SELF)`，包含进程全部线程的 user/kernel 时间；cycles 未采集，输出 unavailable/null。记录的 RunOnce 次数不是系统唤醒数。

要求 CPU 不高于旧侧时，媒体脚本追加 `--cpu-target-overhead-pct 0`，将本轮阈值写入 metadata；该参数不改变负载，也不以 CPU 结果中止后续样本。功能校验通过仍需另行审阅 CPU 对照，不等于性能验收通过。

`base_execution` 是新增的专项契约测试：用记录 Wait deadline 的后端核对有限/零/负/无限提示、回调耗时扣除和最早期限；另在真实平台验证唤醒、快照增删、自撤销捕获寿命及停止后已有 execution 的推进。负提示日志属于此功能测试的故意注入，不进入正式性能样本。

V7/V8 还可单独运行以下诊断命令；正式结果仍由上述五轮脚本收集：

```sh
build-base-linux/benchmarks/base_event_loop_benchmark media_10mbps_60fps_v1 20
build-base-linux/benchmarks/rquic_event_loop_benchmark media_10mbps_60fps_v1 20
build-base-linux/benchmarks/base_event_loop_benchmark media_execution_v1 20
```

三种进程均预热 2 秒、排空预热工作后测量 20 秒，最多再排空 5 秒。公共场景每秒 60 帧、payload 10Mbps，按累计整数预算生成每帧 20,833/20,834 字节并拆成 18 包；全部帧按原绝对期限推进，不跳帧、不等待收完上一帧。每轮核对 1,200 帧、21,600 包、25,000,000 字节、21,600 普通任务、各 1,200 个 100μs/1ms/5ms 延迟任务、4,000 次业务 Timer，以及各 1,200 次任务/Timer 取消。reader 排空至 WOULDBLOCK，永久 writable 兴趣负责背压恢复；ENOBUFS 单独使用 1ms 重试。正常回环未产生背压不等于此错误路径已验收。

增强场景保留全部公共工作，每帧另提交一个唯一协议工作项：8 块/帧、256 次整数哈希/块、每次 execution 最多处理 2 块；使用固定 checksum 校验完整工作。积压时返回零，空队列按下一帧期限返回有限提示，结束后返回无限。另有返回无限提示的 observer，每 60 帧撤销/重注册并检查捕获释放。公共场景比较新旧，增强场景仅与 base 公共场景比较新增成本，不给旧侧虚构此 API。

`MEDIA` JSON 保存逐秒进度、实际窗口和收发跨度、窗口内与最终完成量、排空/清理/退出 CPU、user/kernel、延迟 p50/p99/max、各类最长进展间隔、队列峰值/最终值、Linux RSS/fd。销毁 loop 后 fd 必须回到创建前；RSS 包含尚未输出的统计缓存，20 秒观测不是长期泄漏证明。平均码率/帧率筛选为目标 ±1%；未通过的样本保留，但不用于 CPU 排名。业务尾延迟预算尚未指定。

上述普通入口只接受 20 秒，脚本不启动 V9。获得[验证文档第 0.9 节](../../docs/rquic-dual-kernel-phase1-validation.zh-CN.md)规定的授权后，可显式运行独立长稳脚本：

```bash
python3 base/benchmarks/run_media_soak.py \
  --bin-dir build-base-linux/benchmarks \
  --output base/benchmarks/results/linux-v9
```

脚本串行运行新旧 `media_soak_v1 600` 及 base `media_execution_soak_v1 600`，各预热 2 秒，再连续测量 600 秒，合计至少 30 分钟。统计缓冲在计时前预分配并触碰内存页，保存逐秒进度、RSS/fd、排空与退出数据；资源趋势仍须检查，不能只凭进程正常退出判断通过。
