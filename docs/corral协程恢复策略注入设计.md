# corral 协程恢复策略注入设计

**实施记录 · 2026-12-14 · 已接入 base 工作树。第 6 节保留历史原型，第 9 节记录实际接入结果**

**恢复模式在创建 `base::Executor` 时确定。** 启用协程时，无参构造和仅传线程名的构造默认选择 `kBaseChained`。需要原生队列时显式传入 `kCorralFifo`。两个模式可以在同一进程内共存。关闭协程时，省略模式使用 FIFO，显式选择链式会抛出 `std::invalid_argument`。没有单独控制策略的全局开关。

**Executor 构造时决定模式，SpawnScope 构造时落实该选择。** 调用方读取配置并按值传入，Executor 将模式保存为常量。SpawnScope 创建完成后，是否绑定、策略对象及其所属执行器均不可更改，直到作用域销毁。单次恢复走普通队列不会改变实例模式。策略实现在 `base/coroutine`，corral 补丁只提供接入点。

**性能验收仍在进行。** Windows x64 的显式 FIFO 路径改为分别读取回调和参数后，`await_task` 比接入前少用 29.27% 的周期，原有 2.09% 回退已消除。第 9.3 节的链式差距 18.56% 属于早期测量。后续数据见[跨平台对比](boost-asio-comparison.zh-CN.md)和[子协程等待与 Yield 专项复测](coroutine-resume-p0.zh-CN.md)。专项复测仅覆盖两项负载，第 8.3 节的完整验收仍需单独进行。

### ARM32 与 Linux x86-64 的单层父子交接

以下是对首版“所有恢复都先返回调度循环”规则的局部调整。[0007 补丁](../cmake/patches/corral/0007-corral_arm_resume.patch)用于 Android armeabi-v7a，以及 Linux ARM32 和 x86-64 上的 GCC、Clang。保留第 5 节的单槽循环。ARM 使用 `adr`、x86-64 使用 RIP 相对寻址记录挂起位置。分项对照见 [Linux x86-64 专项报告](linux-x86-resume.zh-CN.md)。

1. 只有原生 `TaskAwaiter<T>` 且父协程正在最外层主队列运行时，才允许父协程的 `await_suspend` 执行子协程的第一步。Linux x86-64 GCC 的 `Task<void>` 保留原有等待方式，避免批量启动时频繁走慢路径。入场前检查取消请求、活动帧、主队列、待恢复槽与策略接收状态。调试等待器检查器开启时走原路径。
2. 进入前登记父协程的取消代理和子协程的活动帧。`inChild_` 阻止再嵌套一层直接调用。子协程真正挂起或更换父对象时清除 `inlineCaller_`，后续按原代理交付。子协程执行返回后先查执行器存活标记，不再解引用子帧。
3. 同步完成时再次检查父协程代理、队列、槽及接收状态。只有当前父协程可以继续且没有其他任务在前时，才由子协程的最终挂起清除 `inChild_`，使父协程的 `await_suspend` 返回 `false`。已排队任务仍优先。取消、异常、实际挂起与普通值均保留原有可观察结果。标量结果单独保存值或异常，非标量仍用原有 `Result<T>`。
4. 在 Android armeabi-v7a 和 Linux ARM32 Clang 上，事件循环唤醒一个空闲且没有外层执行器的链式实例时，可先填入唯一恢复槽，再启动调度循环。Linux GCC 和 Linux x86-64 Clang 继续从普通队列进入。显式 FIFO 不进行直接交接或空闲入槽。

各平台的 `Yield` 仍然通过 EventLoop 的下一轮任务恢复。它只在所属线程投递，复用原有队列、序号和 `ScopedTask` 取消机制，省去跨线程投递判断和唤醒。

### 设计约束与发布条件

| 约束 | 实现承诺 | 如何验收 |
| --- | --- | --- |
| 稳定性优先 | 不改变任务顺序、取消、异常、线程归属、对象生命周期和关闭行为 | 第 7 节的功能、压力与故障测试全部通过。任何正确性失败都阻止发布，性能收益不能抵消 |
| 保持现有优势，落后项接近 Boost.Asio | 对 [boost-asio-comparison.md](boost-asio-comparison.md) 的每个平台、每项负载同时比较当前 base 和 Boost，禁止用总平均数掩盖单项退化 | 第 8 节逐项验收 80 个可比负载、定时器精度及额外 24 个相对延迟负载。尚无证据的项目标记为待验证 |
| 独立可选功能 | Executor 构造参数是唯一的模式选择入口。协程构建默认注入，可显式选用 FIFO | 同一进程并存原流程和注入流程，分别与接入 0006 前的版本对照。未注入的实例不得调用策略 |

**升级影响。** 旧调用点省略模式时会随新库使用链式恢复。需要保持原生入队行为的调用点应显式传入 `kCorralFifo`。发布前要验证通用入口覆盖的所有负载，并确保调用方能与库统一重编。

| 有待回答的问题 | 阅读位置 |
| --- | --- |
| 每次等待的两次调度从哪里来，Boost 如何处理 | 第 1 节，调用链、计数与拆分实验 |
| 哪一层持有策略，何时绑定，失败如何处理 | 第 2、3 节，依赖关系与生命周期 |
| 怎样接入现有状态机，如何保证 FIFO 和取消 | 第 4 节，参考实现与执行时序 |
| 如何组装补丁，如何关闭 | 第 5 节，构建与回退 |
| 已验证了什么，后续如何验收 | 第 6、7 节，实测数据、用例和复测流程 |
| 如何用压力测试发现低概率故障 | 第 7.4–7.8 节，压力场景、运行周期、断言、失败回放与实测范围 |
| 相对当前 base 是否劣化，距 Boost 还有多远 | 第 8 节，对照矩阵、计算方式与逐项判定 |

## 1. 问题定位

### 1.1 一次等待究竟做了什么

[基准中的 Value](../benchmarks/io_compare/coroutine_extra.h#L43) 只执行 `co_return value`。调用方每批连续执行 256 次 `co_await Value(next_++)`，再校验结果之和。子协程开始执行后立即结束，但在调用方发起等待时，结果尚未就绪。

[base::coro::Task](../coroutine/coroutine.h#L22) 直接使用 corral 的 Task。其 `initial_suspend()` 初始挂起，父协程等待时启动子协程。子协程完成后，父协程通过保存的代理句柄恢复。两次交接都会经过 `BasePromise::doResume()`，由 `corral::Executor::runSoon()` 提交通用回调。这里发生的是同线程调度，不涉及两次操作系统线程切换。

```text
现有路径    父挂起 → 子回调入队 → 取出并执行子 → 父回调入队 → 取出并恢复父
优化路径    父挂起 → 暂存子     → 循环取出并执行子 → 暂存父 → 循环取出并恢复父
```

下面是与原基准等价的核心循环。每批从 `first` 开始，按顺序取回 256 个连续整数。结果校验能发现漏恢复或返回值损坏，执行顺序还需由专门用例验证。

```cpp
using base::coro::Task;

Task<uint64_t> Value(uint64_t value) {
  co_return value;
}

Task<void> RunBatch(uint64_t first) {
  uint64_t sum = 0;
  for (unsigned i = 0; i != 256; ++i) {
    sum += co_await Value(first + i);
  }
  BASE_CHECK(sum == 256 * first + 255 * 256 / 2);
}
```

以父协程 P 在运行中调用子协程 C 为例，按正常、无取消路径逐步展开。下文的“主队列”均指 corral 执行器的 `buffer_`，与 base 的普通任务队列相互独立。

| 步骤 | 源码入口 | 该步产生的状态或开销 |
| --- | --- | --- |
| 1. 创建 C | [Promise::get_return_object](../coroutine/corral/corral/Task.h#L86)、[initial_suspend](../coroutine/corral/corral/detail/Promise.h#L439) | Task 持有 Promise，C 尚未执行函数体。帧可能来自线程缓存 |
| 2. P 判断是否已就绪 | [TaskAwaiter](../coroutine/corral/corral/detail/TaskAwaiter.h#L214)、[AwaitProxy](../coroutine/corral/corral/detail/Promise.h#L415) | 检查待处理取消和结果状态。此时 C 尚未生成结果，P 需要挂起 |
| 3. P 挂起 | [hookAwaitSuspend](../coroutine/corral/corral/detail/Promise.h#L309) | 保存类型擦除的等待器供取消使用，给 C 传递执行器，登记 P 的代理句柄 |
| 4. 启动 C | [TaskAwaiter::await_suspend](../coroutine/corral/corral/detail/TaskAwaiter.h#L238)、[BasePromise::start](../coroutine/corral/corral/detail/Promise.h#L222) | 建立父子关系，返回 C 的代理句柄。代理恢复触发第一次 doResume |
| 5. 运行 C | [runSoon 和 schedule](../coroutine/corral/corral/Executor.h#L181)、[drain](../coroutine/corral/corral/Executor.h#L301) | 将回调和上下文写入队列。外层 drain 取出回调，设 Running，登记活动帧，再恢复真实句柄 |
| 6. 返回结果 | [return_value](../coroutine/corral/corral/detail/Promise.h#L463)、[continuation](../coroutine/corral/corral/detail/TaskAwaiter.h#L274) | C 通过父端存储值，在最终挂起时取回 P 的代理句柄。代理恢复触发第二次 doResume |
| 7. P 继续 | [await_resume](../coroutine/corral/corral/detail/TaskAwaiter.h#L254) | 外层 drain 再处理一次回调。P 取回结果，临时 Task 生命周期结束时销毁已完成的 C |

**代理句柄与真实句柄必须区分。** 恢复代理句柄让 corral 决定下一步是安排执行、处理取消还是忽略重复恢复。恢复真实句柄才会进入用户函数体。优化放在代理已做出“可以安排执行”的决定之后，不能把传给等待器的代理句柄全换成真实句柄。

```mermaid
sequenceDiagram
    participant P as 父协程 P
    participant X as corral 执行器
    participant C as 子协程 C
    P->>C: 构造 Task，初始挂起
    P->>X: C 的代理请求恢复，登记 C
    P-->>X: P 本次执行结束
    X->>C: 取出 C，markActive，恢复真实句柄
    C->>P: 将值写入 P 的等待器
    C->>X: 最终挂起，P 的代理请求恢复，登记 P
    C-->>X: C 本次执行结束
    X->>P: 取出 P，markActive，恢复真实句柄
    Note over P: await_resume 取值，释放子任务
```

图中的“写入等待器”只传递结果，P 此时仍挂起。Windows 的 MSVC 适配通过单独的 `finish()` 调用 continuation，避免把临时值写回可能已销毁的帧。参考实现保持该补丁不变。

### 1.2 Boost.Asio 如何完成同一次交接

项目的 [base 适配器](../benchmarks/io_compare/base_coroutine_extra.cc) 和 [Boost 适配器](../benchmarks/io_compare/boost_coroutine_extra.cc) 共享同一份循环。Boost 1.93.0 在 `boost/asio/impl/awaitable.hpp` 中用 `awaitable_thread` 驱动一条逻辑协程栈。这里的“栈”由协程帧之间的指针连接，不要求每层父子调用占用一个原生调用栈帧。

```text
进入前        top = P
push_frame    C.caller = P；C 接过执行上下文；top = C
pump          恢复 top，即 C
pop_frame     结果已写入 C；执行上下文交还 P；top = P
pump          恢复 top，即 P；P 从 C 取回结果
```

| 对比项 | 当前 corral | 本次对照的 Boost.Asio |
| --- | --- | --- |
| 下一步由谁执行 | 代理句柄把一次恢复转成执行器回调 | pump 循环读取当前栈顶 |
| 父子切换 | 先登记 C，再登记 P，各走一次通用调度 | push_frame / pop_frame 修改栈顶与执行上下文 |
| 取消 | 等待器可接收早期取消、取消传播及必须恢复的判定 | 在嵌套 awaitable 的 await_transform 中也会检查取消状态 |
| 帧内存 | 项目补丁提供有界线程缓存 | awaitable 帧默认支持回收 |
| 真正等待外部事件 | 等待器接收完成通知，通过代理恢复 | 等待异步操作完成后再驱动 pump |

可借鉴的是在一次执行器驱动中迭代交接下一项。直接复制栈顶优先规则会让新子任务越过已经排队的任务，无法保留当前执行器顺序。设计因此只在主队列为空时暂存一项。

### 1.3 计数验证与拆分实验

| 独立诊断结果 | 对设计的影响 |
| --- | --- |
| 4,036,096 次子调用触发 8,072,193 次 doResume，含一次根启动，就绪队列峰值为 1 | 优先优化父子协程交接时反复进入通用回调队列的成本 |
| 4,036,097 次帧申请中有 4,036,095 次命中缓存 | 保留现有帧缓存 |
| 仅将队列存储替换为单槽，周期减少约 4.7% | 让连续恢复共用一个循环，减少逐次构造和调用通用回调 |
| 完整 base 和隔离 corral 分别为 122.78 和 122.63 周期/次 | 首期不调整 TaskProcessor、TaskScheduler 或平台事件循环 |

以上为前期拆分实验，和第 6 节的注入版实验分开统计。原基准继续使用真正的子协程；改成 `corral::just(value)` 会绕过子协程创建，改变测量对象。

计数版的 Recorder 在建立首个采样边界前已经执行一批。打印的 4,035,840 次加上这 256 次，共 4,036,096 次子调用。于是 `2 × 4,036,096 + 1 = 8,072,193`，最后一次额外计数来自根协程启动。128 字节是该构建中最后一个子帧的大小，不能据此推断所有任务的帧大小。

下表为 Windows x64、MSVC Release 五轮拆分实验。每轮按随机顺序执行，先预热 200 ms，再采集三个 400 ms 窗口。按每轮累计周期除以累计操作数，表中取五轮中位数。除完整 base 和 Boost 外，其他变体使用相同的独立 corral 入口，外部事件循环一旦被调用即终止试验。

| 变体 | 周期/次 | 五轮范围 | CPU ns/次 | 这个对照能说明什么 |
| --- | ---: | ---: | ---: | --- |
| 完整 base | 122.78 | 120.36–123.24 | 35.03 | 原项目入口 |
| Boost.Asio 单 runner | 62.90 | 61.10–66.08 | 17.96 | 同一基准的对照值 |
| 独立 corral | 122.63 | 121.49–125.30 | 34.61 | 下面各变体的比较基线 |
| 仅把队列存储换成单槽 | 116.81 | 115.89–117.91 | 32.50 | 保留通用回调，减少约 4.7% |
| 直接启动 uint64_t 子任务 | 90.32 | 89.37–92.03 | 25.74 | 跳过子端代理调度及其活动帧登记，减少约 26.3% |
| 连续恢复，保留 markActive | 72.72 | 72.32–73.21 | 20.52 | 限定为单链后，减少约 40.7% |
| 连续恢复，再移除 markActive | 67.07 | 66.80–68.40 | 19.40 | 改变异步栈行为，仅估算上限 |
| 原路径只移除 markActive | 120.58 | 119.03–122.66 | 34.44 | 单独移除收益有限 |
| 改为已就绪的值 | 11.44 | 11.43–12.20 | 3.27 | 不再创建子协程，改变了测试语义 |
| 禁用帧缓存 | 216.01 | 213.29–221.43 | 60.96 | 恢复全局分配与释放后成本显著增加 |

相对 Boost 的 59.73 周期差距，简化连续恢复减少了 49.91 周期，约占差距的 83.6%。这个比例衡量的是**整条路径一起改变后的效果**。不同变体同时改变了内联、分支和状态维护，收益不能相加，也无法单独给取消检查分摊百分比。早期连续恢复变体使用单链假设，跳过部分状态保护，只用于定位。第 6 节单独报告恢复保护后、按实例绑定的原型数据。

### 1.4 同步结果与真实挂起的边界

```cpp
// 真实子协程。调用时只创建 Task，执行时才进入函数体。
corral::Task<uint64_t> LazyValue(uint64_t v) { co_return v; }

// 普通函数。调用时就构造带有结果的 Task。
corral::Task<uint64_t> ReadyValue(uint64_t v) { return corral::just(v); }
```

[ReadyAwaiter](../coroutine/corral/corral/Task.h#L90) 适用于结果已产生、允许立即交付的接口。调用时机、取消观察点和调度顺序都可能变化。尤其在 32 位平台，64 位整数也未必能内联保存。首期不批量替换业务接口。

真实 I/O 中，若 C 在等待网络时没有后继，连续恢复循环立即结束，执行器继续处理已有任务或返回事件循环。完成通知稍后到达时，仍从原代理恢复入口重新判断。微基准的 40.7% 不能折算成 TCP、UDP 的吞吐提升。

## 2. 注入方式与改造边界

### 2.1 在 Executor 构造时选模式，在所属线程绑定策略

`corral::UnsafeNursery` 内部拥有自己的 Executor，并提供 `executor()` 访问入口。[base::Executor](../executor.cc#L108) 在事件循环绑定成功后创建 [SpawnScope](../coroutine/spawn_scope.h)。此时执行器已经可用，业务任务尚未启动，适合完成一次性绑定。

| 方案 | 评估 |
| --- | --- |
| 只在 SpawnScope 包装 Spawn | 可以控制根任务入口，无法截获嵌套 Task 的两次恢复 |
| 每次恢复调用虚接口 | 支持任意运行时实现，但逐次间接调用会限制内联，该方案尚未实测 |
| 将整个 corral Executor 模板化 | 可静态分派，改动会扩展到依赖具体 Executor 类型的 Promise、Nursery 和等待器 |
| **构造参数按值传入，按实例绑定** | 保持 Task 和 Nursery 类型。旧调用点兼容原签名，协程构建下需要原生队列的调用点显式指定 FIFO |

选择强类型枚举可以让调用点清楚表达意图，并避免业务层持有 corral 内部指针。首版由调用方选择内置策略，策略实例由库创建和销毁。没有外部对象的生命周期或跨线程共享问题。将来如需注入自定义算法，可另行设计创建策略对象的工厂接口。当前无需给每次恢复增加一次虚函数分派。

### 2.2 文件与职责

| 位置 | 建议改动 |
| --- | --- |
| `base/coroutine/resume_policy.h` | 新增策略类，管理一个待恢复项、接收状态和连续恢复循环 |
| [spawn_scope.h](../coroutine/spawn_scope.h) 与 [spawn_scope.cc](../coroutine/spawn_scope.cc) | 持有策略，在首次启动任务前绑定，负责关闭和析构顺序 |
| [executor.h](../executor.h) 与 [executor.cc](../executor.cc) | 保留现有构造入口，增加按实例选择策略的构造重载，将配置传给 SpawnScope |
| `base/cmake/patches/corral/0006-corral_resume_policy.patch` | 沿用现有编号，只修改工作副本中的 `Executor.h` 和 `detail/Promise.h` |
| [corral.cmake](../cmake/corral.cmake) | 沿用既有协程构建流程统一应用 0006 并发布策略头，不选择实例模式 |
| `base/tests/executor_resume_mode_test.cc` | 在启用和禁用协程的构建中验证构造接口、默认值及非法模式 |
| `base/tests/coroutine_resume_policy_test.cc` | 新增原路径和优化路径的调度序列对照测试 |
| `base/tests/coroutine_resume_stress_test.cc` | 新增可按种子复现的压力测试，覆盖原流程、注入、混合模式及失败回放 |

补丁不改上游检出目录。沿用 [frame_cache.h](../coroutine/frame_cache.h) 的发布方式，将策略头复制到生成目录的 `corral/detail/ResumePolicy.h`。策略头前置声明 `BasePromise`，由构造函数固定唯一的连续恢复入口。生成头提供 corral 内部类型别名，无需反向包含 `base/executor.h`。

### 2.3 所有权和调用方向

```text
base::Executor::Drive                       所属事件循环线程
 ├─ EventLoop                              驱动平台 I/O，负责 Bind / RunOnce / Close
 └─ unique_ptr<SpawnScope>                 仅对本次 Drive 有效
      ├─ optional<ResumePolicy>            仅注入时构造，持有一个借用的 BasePromise*
      └─ corral::UnsafeNursery             持有根任务，私有继承 corral::Executor
           └─ corral::Executor
                ├─ policy_ ──────────────→ 上面的 ResumePolicy（借用）
                ├─ buffer_                 原主队列
                └─ ready_ ───────────────→ buffer_ 或 capture 的临时队列
```

[EventLoopTraits](../coroutine/event_loop_adapter.h) 只提供事件循环身份。不要在 base 里再启动 `corral::run()` 或第二套消费线程。已有 [RunRoot](../coroutine/spawn_scope.h#L46) 继续捕获根任务异常并通知 base。新策略只对“已决定恢复的下一步”负责，不持有 Task、等待器、Socket 或线程对象。

| 约束 | 设计结果 |
| --- | --- |
| 每条恢复链只需要一个待执行项 | 策略持有一个待恢复指针、一个固定驱动函数指针和接收状态，执行器多一个借用指针。精确大小以各 ABI 的 sizeof 为准 |
| 多个执行器可能运行在同一线程 | 每个作用域独占策略，绑定后禁止复制、移动、复用和跨线程写入 |
| 不能延长协程帧生命期 | 待执行项的有效期遵循原 runSoon 的就绪项约定，取出前由 corral 保证有效，调用后不再读该项 |
| 无需每次将 Promise 的完整定义引入 Executor.h | 用前置声明保存指针，具体恢复动作在 Promise.h 中实例化 |

## 3. 初始化与生命周期

### 3.1 构造与发布顺序

建议新增构造重载 `Executor(std::string thread_name, CoroutineResumeMode mode)`。`kCorralFifo` 是 base 对 corral 原生 `runSoon()` 就绪队列路径的简称，FIFO 表示先进先出（First In, First Out）。`kBaseChained` 允许同一执行器在当前任务交还控制权后连续恢复就绪协程。两种模式都保持 FIFO 顺序，区别在于是否允许省去逐次入队。

| 模式 | 注入行为 | 恢复规则 |
| --- | --- | --- |
| `kCorralFifo` | 不注入 | 所有经过 doResume 的请求都走原有 runSoon 队列 |
| `kBaseChained`（协程构建默认） | 在所属线程绑定策略 | 允许连续恢复。若已有任务排队或处于重入等不满足条件的状态，本次仍走原队列 |

```cpp
// 配置由上层传入，可以来自启动参数、租户或业务配置。
void RunWorkers(bool use_chained_resume) {
  using Mode = base::CoroutineResumeMode;
  const auto mode = use_chained_resume ? Mode::kBaseChained : Mode::kCorralFifo;
  base::Executor control("control", Mode::kCorralFifo);
  base::Executor network("network", mode); // 每次创建时独立决定
  control.Start();
  network.Start();
  // 此处提交工作。停止前先让生产者结束提交。
  network.Stop();
  control.Stop();
  network.Join();
  control.Join();
}
```

**构造时只保存模式。** 调用构造函数的线程可能与 Start 创建的工作线程不同，而且此时 Nursery 尚未创建。Start 和 Run 都经过 Drive，在 EventLoop::Bind 成功后由 SpawnScope 完成注入。未注入实例的 optional 为空，不构造策略对象。内嵌存储避免单独堆分配，代价是每个作用域都会预留这部分空间。

```cpp
// 在命名空间作用域前置声明 base::Executor。以下为 SpawnScope 类内增量。
private:
friend class ::base::Executor;
SpawnScope(EventLoop& loop, CoroutineResumeMode mode);
// 私有成员按声明的逆序析构。析构函数仍为 public。
EventLoop& loop_;
std::optional<detail::ResumePolicy> resume_policy_;
corral::UnsafeNursery nursery_;

// spawn_scope.cc
SpawnScope::SpawnScope(EventLoop& loop, CoroutineResumeMode mode)
    : loop_(loop), nursery_(loop) {
  if (mode == CoroutineResumeMode::kBaseChained) {
    auto* executor = nursery_.executor();
    auto& policy = resume_policy_.emplace(
        ::corral::detail::BasePromise::driveChained);
    if (!executor || !executor->bindResumePolicy(policy)) {
      throw std::logic_error("corral resume policy binding failed");
    }
  }
}
```

- **绑定。** 只有 SpawnScope 构造函数把自己刚构造的私有策略绑定给自己的 Nursery。禁止传入外部策略、导出可写引用或在构造后调用 `emplace/reset`。显式选择 kCorralFifo 的实例终身不绑定。绑定检查在 Release 下仍有效，失败时不发布作用域。
- **运行。** 仅所属事件循环线程访问策略。跨线程调用仍经 base 的投递机制进入所属线程。策略借用 Promise，不增加引用计数，不负责销毁协程帧。
- **关闭。** 沿用 [关闭流程](../executor.cc#L191)，先调用 `Close()`，持续驱动事件循环直到 `closed()`，再析构 SpawnScope。策略必须覆盖 Nursery 的完整析构过程。禁止在 `asyncClose` 回调中直接释放作用域，也不能在关闭后依赖 `nursery_.executor()` 仍然有效。
- **销毁。** 待恢复槽必须为空。恢复回调可能使执行器失效，回调返回后先检查原有 drain 栈上的存活标记，再访问策略和执行器。禁止继续访问刚刚恢复过的 Promise。

### 3.2 对现有构造函数的兼容

模式声明放在 `base/coroutine/resume_mode.h`，不依赖 corral。`executor.h` 在协程条件分支外包含它，确保 OFF 构建也能编译构造重载。`spawn_scope.h` 直接包含该模式头、`<optional>` 和发布后的 `<corral/detail/ResumePolicy.h>`。保留旧的默认构造与线程名构造，双参数重载不设置默认参数。以下是对 [Executor 构造](../executor.cc#L23) 和 [Drive](../executor.cc#L88) 的增量示意。

```cpp
namespace base {
enum class CoroutineResumeMode : unsigned char {
  kCorralFifo,   // 使用 corral 原生就绪队列
  kBaseChained,  // 启用协程时的默认模式，条件不满足时回退到队列
};
}  // namespace base

// base::Executor 类内
public:
  explicit Executor(std::string thread_name = {});
  Executor(std::string thread_name, CoroutineResumeMode mode);
private:
#if BASE_ENABLE_COROUTINES
  const CoroutineResumeMode resume_mode_;
#endif
```

```cpp
Executor::Executor(std::string name)
    : Executor(std::move(name),
               BASE_ENABLE_COROUTINES ? CoroutineResumeMode::kBaseChained
                                      : CoroutineResumeMode::kCorralFifo) {}

Executor::Executor(std::string name, CoroutineResumeMode mode)
    : thread_name_(std::move(name))
#if BASE_ENABLE_COROUTINES
    , resume_mode_(mode)
#endif
{
  if (mode != CoroutineResumeMode::kCorralFifo &&
      mode != CoroutineResumeMode::kBaseChained) {
    throw std::invalid_argument("invalid coroutine resume mode");
  }
#if !BASE_ENABLE_COROUTINES
  if (mode == CoroutineResumeMode::kBaseChained) {
    throw std::invalid_argument("base was built without coroutines");
  }
#endif
  // 这里继续执行原构造函数的 CreateEventLoop、错误传播和日志逻辑。
}

// Drive 内，Bind 成功之后，发布 ready_ 和投递入口任务之前。
#if BASE_ENABLE_COROUTINES
owned_spawn_scope.reset(new coro::SpawnScope(*owned_loop, resume_mode_));
spawn_scope_ = owned_spawn_scope.get();
#endif
```

`BASE_ENABLE_COROUTINES` 是项目已有的协程子系统开关。开启时默认选择链式，两种模式均可用。关闭时不创建 SpawnScope，无参和仅传线程名的构造均可用，显式 kBaseChained 必须报错。模式字段放在 thread_name_ 之后并与其余成员保持声明、初始化顺序一致。

调用方改变配置后，后续新建的实例读取新值。已经构造的实例即使尚未 Start，也不重读配置。运行期间不提供 setter 或解绑入口，因为槽里可能有待恢复的 Promise，且原有执行器设计只允许启动一次。需要改变现有工作负载的模式时，创建新实例、切换新任务的提交目标、按正常协议排空或关闭旧实例。禁止把进行中的协程帧或 Socket 直接迁移到新实例。

| 时点 | 成功路径 | 失败或边界行为 |
| --- | --- | --- |
| 创建 Executor | 确认模式可用，创建事件循环 | 不支持 kBaseChained 时在启动工作线程前拒绝构造 |
| Drive 绑定线程 | 先 Bind，再创建 Nursery。仅 kBaseChained 在 SpawnScope 构造函数体内构造策略 | Bind 失败时不创建策略 |
| 绑定策略 | 在构造函数体内完成，之后才发布 spawn_scope_ | 绑定失败抛出异常，已构造的成员逆序销毁。Start 通过 startup_failure_ 向调用方传播，Run 直接重新抛出 |
| 运行 | 策略绑定保持不变，业务代码通过原接口提交 | 不允许在任务执行期间修改模式；要求另一种模式时创建新实例 |
| 停止 | 先等待异步关闭回调，后清空借用指针并析构作用域 | 空 Nursery 可能同步完成关闭。回调只记录 closed_，不能释放当前栈仍会访问的对象 |

**独占性由对象构造关系保证。** `SpawnScope` 禁止复制和移动，私有构造入口只供 `base::Executor` 使用。由友元 `Executor::Drive` 直接构造并交给 `unique_ptr`，因为 `make_unique` 本身没有友元访问权限。corral 的绑定接口为私有，只有 SpawnScope 在构造期间调用。业务代码即使通过 `getExecutor()` 得到指针也不能绑定、替换或解绑。队列为空只用于检查初始化现场，不能证明从未启动过任务。无需增加运行时换绑状态机。

### 3.3 实例模式与失败处理

| 运行状态 | 请求的去向 | 禁止的行为 |
| --- | --- | --- |
| 显式 kCorralFifo | `policy_ == nullptr`，提交仍使用原来的句柄回调，消费进入原队列循环 | 不构造策略、不调用 enter/offer/drain、不维护新槽状态 |
| 已注入，满足接收条件 | 策略接收一次，主 drain 消费一次 | 不重复向 runSoon 提交 |
| 已注入，当前请求不适用 | 策略拒绝本次请求，仍在本实例原队列排队。下一次请求重新判断 | 不清空已有槽，不解绑，不跳过 FIFO |
| 显式要求注入但能力缺失或绑定失败 | 启动前明确报告错误，调用方可重新创建 kCorralFifo 实例 | 不静默降级，不发布半初始化实例 |
| 已接收，要求有序退出且槽内项仍可信 | 所属线程标记 `retiring_`，拒绝后续入槽，旧槽仍按队头消费一次，后续请求经原队列。完成当前驱动后按原协议关闭 | 不跳过旧槽，不为该项补投，不更换模式或绑定对象 |
| 已接收，无法证明槽内指针有效、归属正确或仅登记一次 | 判为不可恢复故障。保留已有诊断记录，Release 也立即终止故障进程，交由外部监控收集现场 | 不尝试解引用可疑指针、重投、抛出穿越 noexcept 边界的异常或无限等待关闭 |

有序退出只用于可信状态下的故障处理。由所属线程在检测点调用策略私有的 `retire()`，通过 SpawnScope 原有 `Fail` 记录首个错误并唤醒事件循环，由 Drive 在安全边界处理，最终由 Run 或 Join 报错。进入退出状态后，嵌套 drain 返回、下一轮 drain 及关闭期间的恢复都不能重新打开接收。正常 Stop、Shutdown 和单次回退不设置该标志。故障注入时先确保生产者已静默。不可恢复故障使用独立子进程验证，不能依赖只在 Debug 生效的断言。

建议启动诊断只记录一次请求模式、实际绑定结果和实例标识。调试测试另记录策略方法调用次数。未注入实例的策略调用次数必须为零。已注入实例至少要用一条可命中链和一条必须回退的链证明分流有效。kCorralFifo 仍会经过指针判空，其开销要和改造前的版本实测对比。

## 4. 调度协议

### 4.1 提交和消费

[BasePromise::doResume](../coroutine/corral/corral/detail/Promise.h#L265) 继续负责切换到 `Ready` 并安装 `doNothing` 防止重复提交。保留原回调及句柄捕获方式。策略的 `resumeOne` 也执行相同的 `Running`、`markActive` 和真实句柄恢复步骤。取消拦截、结果传递、异常传播及各平台 final_suspend 修复保持原样。

```text
doResume(p)
    维持原有 Ready 状态和防重复恢复逻辑
    若执行器允许且策略接收 p，立即返回
    否则用原来的 runSoon 提交 resumeOne(p)

外层主队列 drain
    未注入时直接执行原始循环并返回
    在执行器仍存活时循环
        有待恢复项时，先取出并清空槽，再调用 resumeOne
        否则按原顺序取出一个普通回调并执行
        两者都为空时退出
```

策略接收成功只代表已安排执行，当前调用栈必须先返回。原型通过一次间接调用进入一段连续恢复循环，循环内部使用模板传入的恢复操作。每次执行前先清槽，下一项可以在本次恢复中登记，无须递归调用下一个协程。

### 4.2 策略参考实现

下列代码为修订后的接入方案。相比第 6 节的历史原型，绑定和提交入口收为私有，驱动函数在策略构造时固定，增加有序退出状态，两个恢复路径共用单步实现。原型性能数据不能直接用于评价这些改动。

**策略头。** 文件放在 `base/coroutine/resume_policy.h`，由构建系统发布为 `corral/detail/ResumePolicy.h`。整个构建统一通过发布路径包含该头，避免同一翻译单元同时包含源文件和复制件。

```cpp
#pragma once

#include <exception>
#include <utility>

namespace base::coro { class SpawnScope; }
namespace corral { class Executor; }
namespace corral::detail { class BasePromise; }

namespace base::coro::detail {
class ResumePolicy final {
  using Promise = ::corral::detail::BasePromise;
  using Drive = void(ResumePolicy&, const bool*) noexcept;

 public:
  explicit ResumePolicy(Drive& drive) noexcept : drive_(&drive) {}
  ResumePolicy(const ResumePolicy&) = delete;
  ResumePolicy& operator=(const ResumePolicy&) = delete;

 private:
  friend class ::base::coro::SpawnScope;
  friend class ::corral::Executor;
  friend class ::corral::detail::BasePromise;

  void retire() noexcept {
    retiring_ = true;
    accepting_ = false;
  }

  bool enter(bool allow) noexcept {
    return std::exchange(accepting_, allow && !retiring_);
  }

  bool pending() const noexcept { return next_ != nullptr; }

  bool offer(Promise& p) noexcept {
    if (!accepting_ || next_) return false;
    next_ = &p;
    return true;
  }

  void drain(const bool* live) noexcept {
    if (!live || !*live || !next_) std::terminate();
    drive_(*this, live);
  }

  template<class Resume>
  void consume(const bool* live, Resume resume) noexcept {
    do {
      auto* item = std::exchange(next_, nullptr);
      resume(*item);
      // 先检查外层栈上的存活标记，不能再访问 item。
    } while (*live && next_);
  }

  Promise* next_ = nullptr;
  Drive* const drive_;
  bool accepting_ = false;
  bool retiring_ = false;
};
}  // namespace base::coro::detail

namespace corral::detail {
using BoundResumePolicy = ::base::coro::detail::ResumePolicy;
}
```

`next_` 是判断是否待恢复的唯一依据。`drive_` 固定指向 `BasePromise::driveChained`，只在每段连续恢复开始时调用一次。`offer` 只接收 Promise，无法给不同项登记不同的恢复动作。`retiring_` 只允许从 false 变为 true，保持旧槽的消费权。退出状态不会改写 `drive_` 或 `policy_`。

**执行器接入。** 在 `corral/Executor.h` 包含 `detail/ResumePolicy.h`，把下面的成员加入 Executor 的私有区。析构中在原有 `buffer_.empty()` 断言旁增加 `if (policy_ && policy_->pending()) std::terminate();`，避免 Release 静默丢弃已登记项。故障诊断只使用已经安全记录的信息。禁止为测试将下面的入口改成公开方法。

```cpp
// corral::Executor 类内
private:
    friend class ::base::coro::SpawnScope;
    friend class detail::BasePromise;
    detail::BoundResumePolicy* policy_ = nullptr;

    [[nodiscard]] bool bindResumePolicy(
            detail::BoundResumePolicy& policy) noexcept {
        if (policy_ || running_ || scheduled_ || ready_ != &buffer_ ||
            !buffer_.empty() || policy.pending()) {
            return false;
        }
        policy_ = &policy;
        return true;
    }

    bool offerResume(detail::BasePromise& p) noexcept {
        return policy_ && ready_ == &buffer_ && buffer_.empty() &&
               current() == this && policy_->offer(p);
    }
```

**单次恢复。** 在 `detail/Promise.h` 的 BasePromise 私有区加入以下成员并替换原 `doResume`。`offerResume` 的首项判空会短路，未注入时不调用策略。原路径继续在提交时捕获真实句柄，策略路径在消费时获取句柄。两者共用 `resumeOne`，统一维护 Running、活动帧和真实句柄恢复。

```cpp
    friend class ::base::coro::SpawnScope;

    static void resumeOne(CoroutineHandle<BasePromise> h) noexcept {
        BasePromise& self = h.promise();
        CORRAL_TRACE("pr %p resumed", &self);
        self.state_ = State::Running;
        auto guard = self.executor_->markActive(self.proxyHandle());
        h.resume();
    }

    static void driveChained(BoundResumePolicy& policy,
                             const bool* live) noexcept {
        policy.consume(live, [](BasePromise& p) noexcept {
            resumeOne(p.realHandle());
        });
    }

    void doResume() {
        CORRAL_TRACE("pr %p scheduled", this);
        state_ = State::Ready;
        onResume<&BasePromise::doNothing>();

        if (executor_->offerResume(*this)) return;
        executor_->runSoon([h = realHandle()]() noexcept {
            resumeOne(h);
        });
    }
```

**消费循环。** 替换 `corral/Executor.h` 的私有 `drain(Tasks&)`。保留原来的当前执行器恢复、栈上存活标志和递归调用约定。最外层主 drain 允许接收和消费；嵌套主 drain 只消费；临时 drain 两者都不做。

```cpp
    void drain(Tasks& tasks) noexcept {
        Executor* prev = current();
        current() = this;
        detail::ScopeGuard currentGuard([&] { current() = prev; });

        bool b = true;
        if (!running_) running_ = &b;
        bool* running = running_;
        detail::ScopeGuard runningGuard([&] {
            if (*running && running_ == &b) running_ = nullptr;
        });

        auto* pol = policy_;
        if (!pol) {
            // 出队前分别复制回调和参数，避免持有已出队元素的引用。
            while (*running && !tasks.empty()) {
                auto fn = tasks.front().first;
                auto arg = tasks.front().second;
                tasks.pop_front();
                fn(arg);
            }
            return;
        }
        const bool main = &tasks == &buffer_;
        const bool previous = pol->enter(main && running == &b);
        while (*running) {
            if (main && pol->pending()) {
                pol->drain(running);
                continue;
            }
            if (tasks.empty()) break;
            auto [fn, arg] = tasks.front();
            tasks.pop_front();
            fn(arg);
        }
        if (*running) pol->enter(previous);
    }
```

这里的两个判断必须分开。查 `ready_` 能回答“新任务要写到哪里”，查 `&tasks` 能回答“本轮正在消费哪条队列”。[capture](../coroutine/corral/corral/Executor.h#L234) 在消费临时队列前已经恢复旧的 `ready_`，只查其中一个会把任务送错队列。

`running == &b` 表示本层拥有存活标记。递归 drain 借用外层标记，暂时关闭接收。返回时通过 `enter(previous)` 恢复接收状态，若已进入故障退出则继续拒绝新项。执行器销毁时会把存活标记改为 false。`*running` 必须位于短路表达式的左侧，原有 ScopeGuard 也必须保留同样顺序。即使策略循环刚刚执行完一项，也不能再通过该 Promise 找回执行器。

### 4.3 接收条件与 FIFO

以下条件必须同时成立。任一条件失败时，原 `runSoon` 路径负责调度，策略不得持有该项。

- 已绑定策略，且 `current() == this`。
- 当前处于最外层主队列 `drain`，且未进入有序故障退出状态。
- `ready_ == &buffer_`，没有切换到 `capture()` 的临时队列。
- 主队列为空，待恢复槽也为空。

**待恢复槽在逻辑上是主队列的队头。** 下面的序列应作为回归测试的判据。

| 事件 | 待恢复槽 | 普通队列 | 说明 |
| --- | --- | --- | --- |
| 空队列收到 A | A | 空 | A 占用槽位 |
| A 执行前又收到 B | A | B | B 不能覆盖 A |
| 开始执行 A | 空 | B | 调用恢复操作前清槽 |
| A 提交后继 C | 空 | B、C | B 已在等待，C 走普通队列 |
| 继续驱动 | 空 | 依次取出 B、C | 最终执行顺序为 A、B、C |

### 4.4 重入、取消和公平性

| 场景 | 处理要求 |
| --- | --- |
| `capture()` 临时队列 | 保持独立，不能消费主槽。退出后恢复原接收状态 |
| 嵌套主队列 `drain()` | 必须能消费已有主槽以维护 FIFO，嵌套期间暂停接收新槽 |
| 同一线程的其他 Executor | 以实际执行器身份判断，保留原跨执行器调度，不依据线程 ID 放行 |
| 已进入 Ready 后请求取消 | 沿用 Promise 的取消状态机，不丢弃槽中的 Promise，不清除待处理取消标记 |
| 异常和异步栈 | 两条路径均保留活动帧登记、异常交付和作用域清理，按相同输入比对结果 |
| 长时间连续完成 | 首版保持原有排空语义，测量混合负载下的 I/O 与定时器尾延迟。若出现饥饿，另行评估执行预算 |

**跨执行器回调的生存期。** A 在 `capture(fn)` 的 fn 中调度同事件循环的 B 时，B 的 `runOnce` 通过 A 的 `ready_` 写入临时队列。[当前析构逻辑](../coroutine/corral/corral/Executor.h#L150) 只扫描 `scheduled_->buffer_`。若 B 在临时队列排空前已自行 drain 并析构，仍可能留下指向 B 的登记。这是上游代码的静态风险，尚未动态复现。单槽的存活标记无法保护另一个执行器的回调。

首版要求 B 在所有引用它的调度回调消费或确认撤销前保持存活。受控关闭先记录关闭意图，等最外层相关 capture 返回后再释放 B，不能只看 B 的 Nursery 是否为空。测试要覆盖 B 已排空但调度回调尚未消费的区间，并在析构前核对登记。若生产路径无法保证该顺序，先补齐对实际登记队列的撤销机制并回归，禁止带着未决登记析构。

**影响范围需要特别评审。** 接入点位于通用 `doResume()`，符合条件的 Spawn、I/O 完成和取消后恢复也可能进入优化路径。队列为空只能说明此刻没有更早的普通任务。如果上线范围限定为直接父子 Task，需另外传递恢复来源并重新测量，不能沿用当前原型数据。

### 4.5 三个容易出错的时序

**情形一，主槽有 A，同时执行 capture。** 外层任务登记 A，随后调用 `capture(fn)`。fn 内的回调 T 被写入临时队列。临时队列执行 T 时，如果 T 又提交 B，此时写入目标已恢复为主队列。临时 drain 不接受连续恢复，B 应排到 A 后面。最后的可观测顺序是 T、A、B。若临时 drain 无条件先消费主槽，A 会提前到 T 前面；若只判断 `ready_`，T 产生的新任务可能进入错误的恢复循环。

**情形二，C 已就绪，P 请求取消。** 取消分支仍由 [BasePromise::cancel](../coroutine/corral/corral/detail/Promise.h#L164) 和 [TaskAwaiter::await_cancel](../coroutine/corral/corral/detail/TaskAwaiter.h#L244) 驱动。

```text
P 等待 C，C 已登记到槽
  ├─ P 收到取消 → 安装 doResumeAfterCancel，向 C 转发取消
  ├─ C 处于 Ready → 记录 Requested，已登记项仍然有效
  └─ 执行 C 后由原等待器判断
       ├─ C 在可取消的挂起点取消成功 → 按原规则向上传播取消
       └─ C 已正常产出结果 → 根据 mustResume 交付结果，保留后续取消请求
```

不能把“取消已请求”解释成“可以直接清槽并销毁 C”。C 可能已经提交结果，或者正等待一个无法立即取消的操作。策略不读取或覆盖取消标志，不主动调用 `cancel()`。在真实 I/O 完成前取消时，复用原等待器的取消协议，测试必须检查回调次数和资源释放次数。

**情形三，C 真正挂起。** 以定时器为例，C 调用等待器后交还执行权。没有后继任务时，`next_` 为空，策略立即退出。corral 继续排空普通队列。定时器到期时若不在主 drain 内，`offer` 拒绝接收，`runSoon` 负责启动驱动；若已经在同一执行器的主 drain 内，再按队列顺序决定是否接收。不能让循环空转等待外部完成，也不能把尚未就绪的 C 留在槽里。

### 4.6 代码审查要逐项核对的条件

1. 每次有效的调度请求只能流向一个位置。接收成功后立即返回，接收失败时不改变槽内容。
2. 槽和普通队列同时非空时，槽中的项一定更早到达。只要普通队列非空，新提交就不能抢占队头。
3. 只在消费前清空槽，不在执行后清空。执行期间可能已登记下一个 Promise。
4. 不把 `h.resume()` 放进 `offer()`。直接递归恢复会改变析构时机，深层同步调用还会引入原生栈增长。
5. 不能移除 `markActive`、重复调度保护、MSVC 最终挂起修复或取消代理。异步栈可观测性和异常交付都是验收项。
6. 所有检查“主队列是否排空”的代码都要考虑待恢复槽。升级 corral 时重新检查析构、`drain`、`capture` 和调度到其他执行器的回调清理逻辑。

## 5. 统一构建、运行时选择与回退

### 5.1 同一份库中的实例行为

构建系统只负责准备 corral 及其补丁。所有使用协程的调用方共享同一套头、库、对象布局和代码。下表前三行必须在同一个可执行文件中验证，不允许通过切换构建参数模拟实例选择。

| 调用方式 | 策略绑定次数 | 执行流程 |
| --- | --- | --- |
| `Executor()` 或 `Executor("worker")` | 每个成功启动的实例 1 次 | 协程构建默认使用链式恢复 |
| `Executor("worker", Mode::kCorralFifo)` | 0 | 始终通过原生队列恢复 |
| `Executor("worker", Mode::kBaseChained)` | 每个成功启动的实例 1 次 | 策略处理符合条件的请求，其他请求走原队列 |
| 不含协程时省略模式或指定 kCorralFifo | 0 | 正常构造，无协程作用域 |
| 不含协程时显式请求 kBaseChained | 0 | 构造报错，禁止静默降级 |

引入 0006 和 Executor 模式字段可能改变对象布局。首次升级需要统一重编库和调用方，禁止混用不同版本的目标文件。此后按实例选择模式不改变 ABI，也不需要重编。

若问题只出现在 kBaseChained，后续新实例改用 kCorralFifo。存量实例保持原有绑定，健康时正常关闭，故障时按第 3.3 节处理。若 kCorralFifo 自身也受公共补丁影响，或遇到 ABI 问题，应回滚到接入前的完整库与应用版本。切换实例模式无法移除已编入二进制的公共改动。

### 5.2 与现有 corral 补丁共用一条构建流程

遵循 [corral 补丁约定](../coroutine/README.md#patches) 和 [base_prepare_corral_headers](../cmake/corral.cmake#L14)。新补丁沿用四位编号、原有目录、同一个补丁列表和同一个发布目录。原型的 Python 生成脚本仅用于隔离实验，不能作为产品构建步骤。

**所有进入 corral 构建流程的目标统一追加 0006。** 已有平台补丁的选择与顺序保持不变，不依据实例模式生成不同版本的头文件。

| 构建配置 | kCorralFifo 与 kBaseChained 共用的补丁序列 |
| --- | --- |
| Windows x64 / MSVC | 0002 → 0003 → 0006 |
| Linux ARM32 / GCC | 0003 → 0006 |
| macOS arm64 / AppleClang | 0001 → 0003 → 0004 → 0006 |
| Android armeabi-v7a / Clang | 0001 → 0003 → 0004 → 0005 → 0006 |

1. **补丁内容。** 以项目锁定的 corral 提交为基础，在相应已有补丁之后生成统一 diff，路径使用 `a/corral/…`、`b/corral/…`。只增加绑定、分流和消费接入点。策略实现与帧缓存一样放在 base 源文件中。不要将整份上游头、平台分支副本或策略类正文塞进补丁。
2. **准备工作副本。** 复用 `corral-patch-work`，按现有逻辑以 LF 规范化输入并生成发布排除列表。`detail/Promise.h` 已是固定输入；所有平台都追加 `Executor.h` 并去重，避免与 0004 的输入重复。
3. **应用与幂等。** 继续用原有的 Git 环境隔离、`CMAKE_CONFIGURE_DEPENDS` 和 `git apply --reverse --check`。反向检查成功表示本次选择的补丁已存在；否则正向应用。若只有一半改动、上下文不匹配或 Git 报错，终止配置并报告补丁名。不得忽略失败后继续发布。
4. **统一发布。** 所选补丁全部成功后，将未修改的头按排除列表复制，修改的头通过 `copy_if_different` 发布到唯一的 `corral-frames/`。沿用现有临时输入清理流程，保留生成目录供增量构建。策略头与 `FrameCache.h` 同样通过 `configure_file(COPYONLY)` 发布。禁止在上游检出目录或已发布头上直接执行 git apply。
5. **离线输入。** 离线源码已完整应用 0006 时，按原有反向检查跳过，仍从 base 发布策略头。只应用了一部分时应报错，两种模式都不允许残缺头文件进入构建。

#### CMake 改动位置

沿用 [主 CMakeLists.txt](../CMakeLists.txt) 已有的协程依赖入口，仅在 `base_prepare_corral_headers` 内增加以下两处。无需新增 option、缓存变量或目标编译定义。

```cmake
# base_prepare_corral_headers 内，已有平台补丁列表完成后、复制输入前
list(APPEND patches 0006-corral_resume_policy.patch)
list(APPEND headers Executor.h)
list(REMOVE_DUPLICATES headers)

# 同一函数发布阶段，紧邻现有 FrameCache.h 的 configure_file
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/coroutine/resume_policy.h"
               "${include_dir}/corral/detail/ResumePolicy.h" COPYONLY)
```

#### 补丁流程验收

| 检查 | 操作与判据 |
| --- | --- |
| 干净与增量构建 | 对同一构建目录重复配置，头文件清单、哈希和未变更文件时间戳保持一致。实例模式切换不触发配置、编译或链接 |
| 输入与依赖 | 检查上游头文件哈希不变，实际编译命令只使用这一套生成头。分别修改补丁和策略头的测试副本，验证触发重新配置与必要重编 |
| 离线与冲突 | 对未打补丁、完整预应用、只改一个文件和上下文冲突四类输入分别配置；验证跳过、失败和诊断，失败前后的已发布头保持一致 |
| 平台兼容 | 在对应真实工具链上编译已有测试，重点复测 MSVC 最终挂起、Android 执行器结果读取、AppleClang 队列提示和帧回收 |

**已有隔离检查。** 早期实验用[历史候选 0006](../../.validation/await-diagnosis-1214/patch-check/patches/corral/0006-corral_resume_policy.patch) 验证了四组模拟平台条件下补丁可应用，MSVC 条件下的故意冲突未改写已发布头。修订后的第 4.2 节需重新生成补丁并复跑，模拟检查不能代替实际平台编译和运行时选择测试。

### 5.3 测试注册与构建矩阵

[现有 add_base_test](../tests/CMakeLists.txt#L1) 适合不带参数的用例。构造接口测试放在协程条件分支外，压力快测单独传参注册。每种模式运行 60 秒并预留初始化、退出和采集时间。长稳单独调度，不占用快测超时。

```cmake
add_base_test(base_executor_resume_mode executor_resume_mode 30)
if(BASE_ENABLE_COROUTINES)
  add_base_test(base_coroutine_resume_policy coroutine_resume_policy 30)
  add_executable(base_coroutine_resume_stress_test coroutine_resume_stress_test.cc)
  target_link_libraries(base_coroutine_resume_stress_test PRIVATE base::base)
  foreach(mode IN ITEMS corral_fifo base_chained mixed)
    add_test(NAME base_resume_quick_${mode}
      COMMAND base_coroutine_resume_stress_test
        --mode=${mode} --scenario=quick --seed=314159 --producers=8 --seconds=60)
    set_tests_properties(base_resume_quick_${mode} PROPERTIES TIMEOUT 120)
  endforeach()
endif()
```

正式接入后，在 base 库根目录分别配置 ON/OFF 两个构建目录。ON 内的模式选择共用同一二进制。先检查各测试名，再运行完整套件，避免只有无关测试通过。命令假定本地已有指定版本的 corral。

```powershell
$corral = (Resolve-Path ./coroutine/corral).Path
foreach ($enabled in 'ON', 'OFF') {
  $build = "build-resume-$enabled"
  $options = @("-DBASE_ENABLE_COROUTINES=$enabled", "-DBASE_BUILD_TESTS=ON")
  $required = @('base_executor_resume_mode')
  if ($enabled -eq 'ON') {
    $options += "-DFETCHCONTENT_SOURCE_DIR_BASE_CORRAL=$corral"
    $required += @('base_coroutine_resume_policy', 'base_resume_quick_corral_fifo',
                   'base_resume_quick_base_chained', 'base_resume_quick_mixed')
  }
  cmake -S . -B $build -G "Visual Studio 17 2022" -A x64 @options
  if ($LASTEXITCODE -ne 0) { throw "Configure failed for $enabled" }
  foreach ($config in 'Debug', 'Release') {
    cmake --build $build --config $config --parallel 4
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $config" }
    $list = ctest --test-dir $build -C $config --show-only=json-v1
    if ($LASTEXITCODE -ne 0) { throw "CTest discovery failed" }
    $names = ($list -join [Environment]::NewLine | ConvertFrom-Json).tests.name
    foreach ($name in $required) {
      if ($name -notin $names) { throw "Missing test $name" }
    }
    ctest --test-dir $build -C $config --output-on-failure --no-tests=error
    if ($LASTEXITCODE -ne 0) { throw "Tests failed for $config" }
  }
}
```

ON 和 OFF 均验证旧构造、显式 kCorralFifo 及非法枚举值。OFF 构造 kBaseChained 必须抛出 `std::invalid_argument`，不参加协程性能对比。ON 验证同一进程内并存两种模式，按第 7.5 节反向启动并核对配置快照。

## 6. 原型证据与限制

### 6.1 早期注入原型的独立对照

独立原型在 Windows x64、MSVC 19.44、Release、C++20 下使用相同的 `UnsafeNursery` 适配器，绑定逻辑 CPU 1。每组跑 7 轮，轮内随机排列三种配置。每次预热 200 ms，采集 3 个 400 ms 窗口。每轮以总周期除以总操作数，再取 7 轮中位数。

| 配置 | 周期/次中位数 | 7 轮范围 | CPU ns/次中位数 |
| --- | ---: | ---: | ---: |
| 项目现有生成头 | 122.85 | 122.40–124.01 | 35.36 |
| 打补丁，未绑定 | 122.99 | 122.03–125.95 | 34.80 |
| 打补丁，已绑定 | 72.82 | 71.18–74.78 | 20.78 |

关闭策略时的周期中位数与原版相差约 0.1%，测量范围重叠。开启后周期减少约 40.7%。Debug 和 Release 下，原版与开启版均完成了队列顺序、capture、嵌套 drain、异常传递、一万层 Task 嵌套和挂起子任务取消关闭检查，四次重复的事件序列一致。

原型使用独立头文件副本，尚未接入完整 `base::Executor`。上述检查不能替代多执行器、真实 I/O、跨平台和生命周期压力测试。下列本地验证材料仅供复核，产品构建不依赖 `.validation`。

- [拆分实验记录](../../.validation/await-diagnosis-1214/README.md) · [原型补丁](../../.validation/await-diagnosis-1214/injection/prototype.patch) · [策略实现](../../.validation/await-diagnosis-1214/injection/base/coroutine/resume_policy.h)
- [事件序列测试](../../.validation/await-diagnosis-1214/injection/smoke.cc) · [测量脚本](../../.validation/await-diagnosis-1214/injection/run.py) · [七轮原始数据](../../.validation/await-diagnosis-1214/injection/results.json)

### 6.2 历史原型与修订方案的检查范围

以下事件序列来自[修订前生成头](../../.validation/await-diagnosis-1214/doc-check/include/corral/Executor.h)和[原型测试](../../.validation/await-diagnosis-1214/doc-check/check.cc)。MSVC 19.44 下分别编译 Debug 与 Release，对照原版执行器，每种配置重复四次，均得到 `PQLRqPLRCAPLRXEDBZ`。首次绑定成功，再次绑定同一执行器返回 false。历史测试直接调用原型的公开接口，正式实现应经 Executor 构造路径建立实例。

| 事件片段 | 操作安排 | 期望观察 |
| --- | --- | --- |
| `PQLR` | 在运行中的执行器先启动父任务，再排入 Q。父任务写 P，等待写 L 并返回 7 的子任务，取值后写 R | 子任务不得越过已排队的 Q，P 取到 7 |
| `qPLR` | 先排普通回调 q，再启动同一父任务 | 先前入队的 q 先执行 |
| `CAPLRX` | 登记父任务后，capture 内记录 C；退出 capture 记录 A；显式嵌套 drain；返回后记录 X | 临时队列独立，嵌套主 drain 可见待恢复项 |
| `E` | 子任务抛出整数 42；父任务校验异常值后记录 E | 异常只交付一次，未进入未处理根异常路径 |
| `D` | 递归构造一万层逐层等待的 Task，每层返回子结果加一 | 最终值为 10000，完成后记录 D |
| `BZ` | 子任务记录 B 后等待 suspendForever；外部调用 asyncClose，关闭回调记录 Z | 挂起点之后的用户语句未执行，关闭完成，Nursery 为空 |

**最小复现方式。** 使用只有 `eventLoopID` 的假事件循环构造 UnsafeNursery。上表前三组操作都从其执行器的 `runSoon` 回调内开始，这一点决定了提交时是否已处于 drain。下面用同一个父任务对照两种启动入口。测试在单线程中串行运行，`active` 仅用于让无参函数找到当前测试数据，生产策略不依赖这个静态指针。

```cpp
struct Case {
  corral::UnsafeNursery& nursery;
  std::string trace;
  inline static Case* active = nullptr;

  corral::Task<int> leaf() {
    trace += 'L';
    co_return 7;
  }

  corral::Task<void> parent() {
    trace += 'P';
    auto value = co_await leaf();
    BASE_CHECK(value == 7);
    trace += 'R';
  }

  static corral::Task<void> startParent() {
    return active->parent();
  }

  void run() {
    active = this;
    nursery.executor()->runSoon([this]() noexcept {
      nursery.start(&Case::startParent);
      nursery.executor()->schedule([this]() noexcept { trace += 'Q'; });
    });
    BASE_CHECK(trace == "PQLR");
    BASE_CHECK(nursery.empty());
    active = nullptr;

    trace.clear();
    nursery.executor()->runSoon([this]() noexcept {
      nursery.start(&Case::parent, this);
      nursery.executor()->schedule([this]() noexcept { trace += 'Q'; });
    });
    BASE_CHECK(trace == "QPLR");
    BASE_CHECK(nursery.empty());
  }
};
```

两种入口的区别在 [Nursery 的 makePromise](../coroutine/corral/corral/Nursery.h#L870)。无参静态函数直接返回父 Task，P 先进入队列。传入成员函数和对象时，corral 先调度一个保存调用参数的包装协程。包装协程开始等待真正的父任务时，Q 已在队列中，因此 Q 先于 P 执行。两种入口都应分别与自己的未绑定对照比较。完整 base 的 SpawnScope 还有 RunRoot 这一层，也要按相同入口对照。

以上两条顺序断言也已在 Windows x64 的原版、补丁未绑定、补丁已绑定三组独立副本上分别跑过 Debug 和 Release，六种组合均通过。测试用等价的失败即终止检查代替 base 日志依赖，未链接完整的 base 运行时。

**混合模式隔离检查。** 在同一线程为两个 Nursery 提供相同的事件循环标识，只给第一个绑定策略。每轮交替从两者之一启动父子任务，检查策略是否只在对应实例暂存任务；关闭第一个后继续在第二个启动任务。以两个均未绑定的执行序列为参照，Debug 和 Release 各 1,000 轮一致。这里使用假事件循环和独立头文件，只覆盖单线程交错、槽位隔离、关闭顺序，不能替代第 7.4 节的多线程长稳测试。

**修订后的隔离检查。** 用[提取脚本](../../.validation/review-resume-1214/revised/assemble.py)将第 3.1 节的构造成员和第 4.2 节的核心片段装入独立头副本，使用[最小测试驱动](../../.validation/review-resume-1214/revised/main.cc)和假事件循环。在 Windows x64、MSVC 19.44 下，Debug 和 Release 均通过以下检查。

| 检查 | 观察结果 |
| --- | --- |
| 接口可见性 | 编译期断言确认外部不能直接构造 SpawnScope 或调用绑定接口 |
| 两个实例、嵌套排空和一万层子任务 | 两种模式均得到 `12PQR`。只有链式模式登记主槽，B 的 drain 不提前执行 A 的任务，普通回调 Q 在父任务取得结果前执行 |
| 故障退出后的槽状态 | 链式模式得到 `PRXPRPR`。旧槽消费一次，嵌套返回后和下一轮提交都未重新入槽 |

测试驱动只验证隔离环境下的调度与退出状态。未链接生产 base，未验证 Drive、Run、Join 的故障交付或修订后的性能。第 6.4 和 7.8 节的数据仍属于历史原型。

### 6.3 性能复测协议

1. 在相同源码、编译器、优化参数和 CPU 亲和性下建立三组。A 使用现有无策略构建，B 使用补丁构建但实例为 kCorralFifo，C 使用与 B 相同的二进制并绑定 kBaseChained。先通过测试计数器确认 C 进入过策略、B 的命中数为 0，再关闭计数器正式计时。
2. 正式接入时在 [base 基准适配器](../benchmarks/io_compare/base_coroutine_extra.cc) 和 [网络基准适配器](../benchmarks/io_compare/base_driver.cc) 创建 Executor 前解析独立命名参数 `--resume-mode=corral_fifo|base_chained`，移除该参数后再调用 [Options::Parse](../benchmarks/io_compare/common.h#L124)。保留第七个位置参数为端口，不能沿用[原型入口](../../.validation/await-diagnosis-1214/injection/main.cc#L29)的复用方式。记录请求模式、实际绑定、二进制哈希，模式不符直接判失败。保持 Value、每批操作数和结果校验一致。B 和 C 的可执行文件与依赖库哈希必须相同。
3. 用 `await_task coroutine 1 3 400 200` 作为各组相同的基准参数。依次表示场景、协程模式、周期参数、三个采样窗口、每窗 400 ms、预热 200 ms。轮内将 A/B/C 顺序随机打乱，记录随机种子，至少复现原型的七轮。
4. 每轮计算 `sum(cycles) / sum(operations)` 和 `sum(cpu_ms) × 1,000,000 / sum(operations)`。不要先求各窗口比值再无权平均。按轮取中位数和范围。无可靠周期计数的平台使用 CPU ns/次。Windows 的周期与纳秒列不能互换。
5. 关闭开销用 `B / A - 1`，总体改善用 `1 - C / A`，绑定自身的收益用 `1 - C / B`。报告每轮操作数、错误、绑定状态和测量单位。校验失败、绑核失败、漏恢复或程序异常的轮次应标记失败并分析，不能只保留成功样本。
6. 混合负载独立跑真实定时器和 Socket。固定请求速率、包长、同时在途数及运行时间，分别报告吞吐、单位操作 CPU、定时器到期偏差和 I/O 提交至完成的 p50/p99。不要将立即完成的循环混入网络吞吐统计。

### 6.4 保留独立原循环后的 Windows 同轮复测

历史原型增加了未注入时的独立队列循环，并恢复原有的句柄捕获回调。先按第 6.3 节的工作负载复跑七轮，原版、未注入和注入三组中位数依次为 122.46、124.04、72.32 周期/次。未注入组出现约 1.3% 的增加，因此追加同轮 Boost 对照。

追加实验在 Windows x64、MSVC 19.44、Release、逻辑 CPU 1 上运行。A 为无新补丁的独立 Nursery，B 和 C 使用同一份带补丁的二进制，分别不绑定和绑定。D 为 Boost 1.93.0 的 boost_single_extra。四组共用原始 await_task 循环。按 ABDC、BCAD、CDBA、DACB 各三次打乱执行，共 12 轮、48 次运行。每次预热 400 ms，合并两个 800 ms 窗口后按操作数归一化。下表给出各轮等权平均值，独立原型使用 Nursery 直接绑定，未经过完整 base 构造接口。

| 组别 | 平均周期/次 | 相对 A | 对照观察 |
| --- | ---: | ---: | --- |
| A 原版 | 123.01 | 基准 | 保留现有平台补丁 |
| B 未注入 | 124.55 | +1.26% | 12 轮中 10 轮高于 A，存在可重复的回退信号 |
| C 已注入 | 72.46 | −41.09% | 12 轮均低于 A，但均高于 D |
| D Boost | 63.59 | — | C 比 D 高 13.94%，超过建议的 10% 目标 |

按第 8.3 节的均值之比从[各轮原始记录](../../.validation/await-diagnosis-1214/doc-check/paired.json)复算，B/A 增幅的 95% 区间约为 +0.56% 至 +1.89%，C/A 变化为 −41.57% 至 −40.55%，C/D 增幅为 +12.37% 至 +15.66%。用 Python `random.Random(1439)` 对每组比较独立初始化，每次 `choices(rows, k=12)` 整行有放回抽样，计算两列之和的比值再减一。20,000 次结果升序取第 500 和 19,500 项。[原脚本](../../.validation/await-diagnosis-1214/doc-check/paired.py#L24)当时对逐轮比值取平均，区间略有差异。两者都只反映本机轮次波动，不包含跨编译、代码布局和硬件差异。

**两个问题分开处理。**

1. **未注入成本。** 保留原调度行为不等于没有额外 CPU 开销。可在隔离实验中分别测量绑定字段、提交判空和 drain 入口分流，比较反汇编、内联和代码布局。不能直接把全部差值归因于一次判空。若未绑定实例仍有可重复回退，阻止新版本发布，继续使用改造前的稳定版本。不能通过提供另一套编译开关掩盖 kCorralFifo 的回退。
2. **已注入成本。** 以本轮 D 的未舍入均值计算，建议上限约为 69.95 周期/次，仍需减少约 2.51 周期/次。修订方案已将驱动函数固定在策略构造时，需分别测量这项改动、执行器身份检查及连续恢复段入口的成本。不得以取消、异步栈、FIFO 或防重入语义换取差值。

本轮只验证了独立 Nursery 中的立即完成子协程。按第 8 节建议规则，B 的回退和 C 对 Boost 的剩余差距均未通过。即使后续两个问题都解决，仍需完成第 7、8 节的完整验收。

## 7. 实施与验收

| 阶段 | 工作项 | 通过条件 |
| --- | --- | --- |
| 接入 | 提交策略、补丁和构造重载，协程构建默认链式 | 同一二进制覆盖旧接口、显式 kCorralFifo、kBaseChained 与混合实例，另验无协程构建兼容性 |
| 正确性 | 对照完整事件序列，补测 Ready 后取消、重复恢复、同事件循环多个执行器、组合等待、异步栈、关闭重入和真实挂起 | 事件顺序、结果、异常和取消语义一致。现有测试与适用的 ASan、UBSan 检查通过，无悬空访问、重复恢复或泄漏 |
| 性能 | Windows、Linux、macOS、Android 分别对比原版、未绑定和绑定，覆盖立即完成、真实挂起、多任务竞争、Spawn、Post、TCP、UDP、定时器 | 逐平台保存周期、CPU 时间、吞吐和 p99 延迟，单列 kCorralFifo 相对原版的成本 |
| 发布 | 验证省略模式的旧调用点，保留显式 FIFO 对照和回退路径 | 按第 8.3 节分别记录公共补丁合入、平台发布及全面对标结论 |

**稳定性是发布前置条件。** 第 7 节用例须先通过，再按第 8 节同时判断相对原实现的退化和相对 Boost 的差距。仅凭 `await_task` 降低某个百分比不能判定达标。实例未注入时的速度、顺序和资源消耗也要单独验收。

### 7.1 生产接入后必须补齐的用例

每个用例至少对比 kCorralFifo 和 kBaseChained，记录执行顺序、最终值或异常、完成次数、析构次数和关闭状态。异步场景优先用显式屏障控制事件顺序，不依赖固定延时碰运气。

| 场景 | 如何构造 | 判定失败的信号 |
| --- | --- | --- |
| 已就绪后取消 | P 等待 C，C 挂在 Event。所属线程同一次主回调内触发 Event，确认 C 已 Ready 且未消费，再请求取消。分别让 C 返回 7 或进入可取消挂起点 | 正常返回时 P 未取得 7 或后续取消丢失，取消成功时 P 仍取得值，或 Promise 被重复销毁 |
| 重复通知 | 在合法生命周期内连续两次通知同一代理，确保第一次尚未消费 | 同一步用户代码执行两次，或出现两份待恢复项 |
| 两个执行器共用事件循环 | 分别覆盖未绑定、混合、两者独占绑定。A 登记任务后写 1，调用 B 的 drain，写 2。另测 A 在 capture 中调度 B，B 提早排空并请求关闭，延迟到相关队列排空后析构 | 空闲 B 导致 A 的任务在 2 之前执行，跨实例消费、未撤销登记仍引用已析构对象或任一实例失去进度 |
| 有序故障退出 | 已登记 A 后触发 retire，嵌套排空并恢复外层，再提交 B。另以子进程模拟不可恢复状态 | A 漏执行或重复执行，B 又进槽，嵌套返回后重新接收，错误未交付或子进程未按预期终止 |
| 组合等待 | 用 anyOf 同时等待立即完成项和阻塞项，再用 allOf 混合成功项与抛异常项 | 失败分支未完成清理、取消传播缺失、关闭超时 |
| 关闭重入 | 分别在空 Nursery、子任务运行中、定时器挂起中调用 Close | 回调中提前释放作用域、关闭回调重复、析构时槽非空 |
| 真正的异步 I/O | 本地回环 Socket，先确认接收端挂起再由对端发送，另测关闭与完成相邻的两种顺序 | 空转等待、遗漏回调、重复交付或跨线程触碰策略 |
| 异步调用栈 | 在父、子和嵌套回调中采集异步栈，退出后再次检查当前活动帧 | 活动帧指向已销毁节点，或父节点未恢复 |
| 长链与竞争 | 连续短 Task 链与普通回调、定时器共同运行，逐步增加并发数 | 明显排队饥饿、尾延迟越界或原生栈随交接次数增长 |

### 7.2 建议的观测与排查

计数仅用于调试构建或专门诊断轮次。每个执行器独立记录，结束后汇总，不在每次恢复时打印日志或更新共享原子计数。建议记录 `offered`、`accepted`、`consumed`、`fallback`、连续恢复段数与最长段长。按第一个拒绝原因分类，如未绑定、队列已有任务、槽占用、临时队列、未进入外层主 drain 或执行器不匹配。

对于同一统计区间，若每个请求只归类一次，应满足 `offered = accepted + fallback`。从空槽开始计数时，`accepted - consumed` 只能为 0 或 1，执行器正常关闭后必须为 0。消费计数应在取出并清槽时更新，不能等到用户代码返回后再访问可能已销毁的策略。

诊断轮在 `doResume` 分流处统计请求，避免为未绑定实例调用策略。B 必须绑定次数、策略方法调用次数、accepted 均为 0。C 使用独立单链和已排队的竞争用例，分别断言 `accepted == consumed > 0`、最长连续段至少为 2，以及指定队列拒绝原因计数大于 0。M 按实例核对。纯回调及外部唤醒允许零命中，记录是否经过 doResume。计时轮关闭热路径计数，保留每实例一次的绑定结果。worker 的接收和完成数无法证明槽被使用。

| 现象 | 优先排查 |
| --- | --- |
| 请求 kBaseChained，命中数始终为零 | 检查构造参数、绑定返回值、是否进入最外层主 drain、队列是否持续非空 |
| 同一实例偶发乱序 | 核对主槽与普通队列先后关系、capture 恢复 ready_ 时机及嵌套 drain 的接收状态 |
| 停止时卡住 | 对照最后的登记和消费计数，检查取消代理、子任务析构、asyncClose 回调和事件循环是否继续驱动 |
| 仅 Release 或某个工具链崩溃 | 核对实际应用的 ABI 与 final_suspend 补丁、所有目标的头文件布局及回调后存活标记 |
| 短链更快但 I/O p99 上升 | 对照最长连续段、在途数和原版排空时间。先按实例关闭，单独评估执行预算及其对 FIFO 的影响 |

### 7.3 分步交付与回退决策

1. **先提交基准与行为测试。** 固化原始事件序列和失败判据，让不带补丁的构建先通过。
2. **再准备补丁和策略。** 在候选分支同时接入策略头和统一构建规则，以显式 kCorralFifo 测量未绑定成本。
3. **最后接入实例模式并复测。** 确认无参、仅传线程名和显式 kBaseChained 都绑定策略，并与显式 kCorralFifo 对比恢复顺序。在完整 base 路径上覆盖 Start、Run、Spawn、停止、异常和真实挂起，按第 8.3 节决定合入及发布范围。
4. **回退优先保证正确性。** 一旦出现重复恢复、乱序、关闭超时或悬空访问，停止扩大启用范围。按第 3.3 节区分可有序退出和不可恢复故障。仅新建实例可改用 kCorralFifo。涉及 ABI 或公共补丁兼容性时，整体回滚至改造前的稳定版本。

### 7.4 稳定性放行条件

建议将以下测试列为正式接入的发布检查。这里的时长和次数是建议下限，尚未实际跑完。

| 检查 | 操作 | 通过条件 |
| --- | --- | --- |
| 隔离与开关 | 同进程同时运行至少一组 kCorralFifo 和 kBaseChained，在不同线程及共享事件循环的独立 Nursery 中交错提交并分别关闭 | 未绑定实例策略调用次数为 0，绑定实例既有接收也有正常回退，关闭一个实例不影响另一个 |
| 反复启停 | 每个模式至少 1,000 次新建、启动、提交、取消、停止、Join、销毁，覆盖 Start 和 Run 两种入口，切换模式时新建实例 | 不复用单次运行的 Executor，无超时、崩溃、重复回调、悬空指针、遗留工作线程或句柄持续增长 |
| 竞争与长稳 | 每个目标平台持续运行混合负载至少 2 小时，交错短链、真实挂起、跨线程提交、定时器、TCP/UDP、断开与重连。每轮记录随机种子并设置进度看门狗 | 正常运行有持续进度，停止能在测试规定的超时内完成。无漏唤醒、死锁、数据错乱、越界和持续内存增长 |
| 内存与竞态 | 在工具链支持的平台分别使用 ASan、UBSan 和 TSan，覆盖帧复用、取消与恢复相邻、关闭期间重入。记录不支持项及替代检查 | 无未解释的内存或竞态报告。不能将未执行的检查标成通过 |
| 故障与回退 | 注入绑定失败、启动异常、子任务抛错、在途 I/O 取消及关闭期间回调，随后使用 kCorralFifo 实例重跑同一用例 | 失败可观察，错误只交付一次，已接收任务有且只有一个终态，原流程可独立启动和退出 |

审查证据包括平台、编译选项、二进制标识、实例模式、种子、最后进度时间、事件序列和资源变化。对内存按预热后的稳定区间与停机清理结果判断，区分正常的有界帧缓存和持续泄漏。任何正确性失败都保留最小复现，先修复并复跑，再进入性能评审。

### 7.5 压力测试分层与运行方式

**稳定性必须以压力测试结果作为放行依据。** 单元测试固定关键语义，压力测试在不同交错、负载和资源状态下反复验证这些语义。第 6 节的单链微基准、独立头文件测试以及第 8 节的吞吐数据均不能替代本节。首期建议按下面的规模建立可重复的测试任务，所有时长和数量都属于拟议的验收要求。

| 层次 | 运行条件与规模 | 退出条件 |
| --- | --- | --- |
| 合并前快测 | 固定种子，Debug 和 Release 各一轮；每种模式 60 秒，覆盖关键边界及确定性交错 | 每个指定场景实际命中，断言全部通过 |
| 每夜并发与随机压力 | 每个平台用至少 10 个记录在案的种子，每个种子每种模式持续 10 分钟；轮换负载与执行器数量 | 既达到时长，又达到各场景的最少事件数；随机未覆盖的分支追加定向用例 |
| 发布前长稳 | 每个目标平台分别对未注入、注入、混合实例连续运行至少 2 小时，另以接入 0006 前的冻结版本重跑相同负载作参照 | 单次连续存活达到时长，检查停机后资源和全部任务终态；不能拼接多个短进程冒充长稳 |
| 生命周期专项 | 每模式每平台至少 1,000 个完整的创建至销毁周期，两种启动入口与两种停止方式均覆盖 | 每轮完成 Join 或 Run 返回并释放本轮资源；不因总时长达到而提前结束 |
| 失败回放 | 保留首个失败种子、命令、构建和事件记录；修复后重复触发同一交错至少 100 次，再跑所属层次的全套测试 | 原失败点有可执行的回归断言，完整复测通过，先前失败保留在报告中 |

**模式选择。** 分别跑 A 改造前的冻结版本、B 显式选择 FIFO、C 使用链式恢复，以及 M 同一进程同时运行 B 和 C 的组合。B/C/M 必须使用同一二进制。M 要交换实例的创建、提交和关闭顺序。`--scenario=quick` 在每种模式的 60 秒内先执行第 7.1 节适用的确定性用例，再循环运行队列、取消及关闭交错，逐项报告实际命中。

**Windows 后端。** [Executor 构造](../executor.cc#L23)调用[默认工厂](../event_loop.cc#L568)，完整 Executor 在 Windows 默认验证 IOCP。仅定义 `BASE_TEST_WFMO` 无法改变库内的创建路径。WFMO 先通过显式 `CreateEventLoop(EventLoopType::kWfmo)` 做事件循环层测试。要计入完整 Executor 覆盖，需另用测试专用工厂为新实例提供对应循环，保留同一 Drive、SpawnScope 和构造模式选择。运行中核对 `wait_mechanism()`，后端不符判失败。未提供该工厂时标记完整 WFMO 路径待验证。

**配置快照测试。** 将业务配置设为 kCorralFifo，构造 X 但不启动；再将配置改为 kBaseChained，构造 Y；随后反向启动 Y 和 X。确认 X 的策略绑定次数为 0，Y 为 1。保持两者运行时将配置改回 kCorralFifo，创建 Z，验证 Z 不绑定、X 与 Y 行为不变。另用 Run 重复同一组断言，验证绑定发生在各自的所属线程。测试还要覆盖未知模式、显式绑定失败和启动失败后的资源释放。

**接入现有测试。** 在 [coroutine_test.cc](../tests/coroutine_test.cc)、[coroutine_timer_test.cc](../tests/coroutine_timer_test.cc)、[coroutine_finally_test.cc](../tests/coroutine_finally_test.cc) 和 [executor_stability_test.cc](../tests/executor_stability_test.cc) 的现有语义上扩展，不删除原始断言。新目标 `base_coroutine_resume_stress_test` 单独接收场景、模式、种子、生产者数量、操作数与时长。短测试注册到 CTest；长稳通过独立作业调用同一可执行文件，外部超时应包含预热、退出、采集与清理时间。

现有 `base_executor_stability_test` 的三个参数依次为秒数、生产者数、每生产者任务数，当前上限分别为 3,600 秒、32、16,384，且没有策略选择参数。不能直接给它传 7,200 秒，也不能用单一模式的结果替代两种模式的对照。以下命令使用新增的压力测试目标。

```text
base_coroutine_resume_stress_test --mode=corral_fifo --scenario=queue    --seed=314159 --producers=8 --seconds=60
base_coroutine_resume_stress_test --mode=base_chained --scenario=queue   --seed=314159 --producers=8 --seconds=60
base_coroutine_resume_stress_test --mode=mixed       --scenario=shutdown --seed=314159 --iterations=1000
base_coroutine_resume_stress_test --mode=mixed       --scenario=soak     --seed=314159 --producers=8 --seconds=7200
```

### 7.6 压力场景矩阵

每个场景均要记录实际发生的次数、最大并发、接收与回退次数和终态。以下边界值用于驱动特定分支，不要求对全部参数做笛卡尔积。先跑每个边界，再按种子选取跨场景组合。遇到设备资源上限应记录未覆盖项，不能把降低负载的结果当成原规格通过。

| 场景 | 压力与触发方法 | 必须满足的断言 |
| --- | --- | --- |
| S01 连续恢复与深栈 | 深度 1、2、32、256、1,024、10,000；混入 void、整数、移动对象与抛异常子任务，交替立即返回和每 N 层真实挂起 | 返回值、析构数和异常传播一致；连续恢复循环不随链长递归增长，退出后无残留槽 |
| S02 队列容量与 FIFO | 批量提交 1、3、4、5、7、8、9、127、128、129、1,024 项。重复填充、部分出队、环绕、扩容；分别安排槽先占用与普通队列先非空 | 每个已接收项恰好一次。受控顺序为 A、B、C；扩容和环绕不改变顺序。记录实际扩容次数，不能只用提交数推断 |
| S03 临时队列与重入 | 槽非空时嵌套 1、2、8 层 capture。由 capture 的函数体登记回调后抛出，在外层捕获，队列回调遵守 noexcept。交替嵌套主 drain，并与 S05、S13 组合 | 临时队列不消费主槽。异常展开恢复 ready_，临时回调提交到原队列。嵌套主 drain 能消费旧槽，退出恢复活动帧和允许的接收状态 |
| S04 多生产者与突发 | 1、2、4、8、16、32 个生产者同时提交 Post、Invoke、Spawn；空闲、单项唤醒、批量突发、持续饱和循环切换 | 用户代码仅在所属线程执行。检查每个有顺序保证的提交链，不能用跨线程发号先后代替实际被接收顺序 |
| S05 多实例与嵌套 Run | 1、2、4、8 个执行器分别运行及混合运行；两个 Nursery 共享事件循环标识；嵌套 Run 在正常和异常退出后返回外层 | Current、活动帧、队列和策略按实例隔离，B 的策略方法调用数始终为零。关闭一方后另一方仍持续前进 |
| S06 取消与恢复竞争 | 用受控等待器、Event 或测试钩子控制首次挂起前、已挂起、Ready 未消费、子结果已写入、父恢复前、取消确认到达六个位置。所属线程不阻塞等待自身回调 | 记录实际命中的状态。每次等待只有一个终态，不清除已登记的恢复，不重用已销毁句柄。重复通知只在句柄仍有效时测试 |
| S07 组合任务与异常 | anyOf、allOf、Nursery、嵌套取消树；同时成功、失败先到、失败后清理仍需挂起；在创建子任务、首次恢复、返回和清理阶段触发可控错误 | 与原版的结果和清理语义一致，根异常通过 Run 或 Join 报告；失去竞争的任务清理完成，不遗留孤立子任务 |
| S08 Yield 与延迟任务 | 密集连续链中加入 Yield、非正延迟、相同截止时间、无限等待后取消、排队后取消 Yield；并发投递普通任务 | Yield 必须经过后续事件循环轮次；不把非正延迟错误地当作立即完成；被取消的排队恢复不得再次执行 |
| S09 定时器复用 | 1/5/10 ms 定时器与短链竞争。分别做调早、调晚、无限期、到期同批取消、先到期后注册、销毁后通知与立即重设 | 外部 Cancel 或销毁按原约定延后通知；corral 取消移除等待。旧等待不能消费新一代结果，第二个并发等待被拒绝 |
| S10 TCP | 回环建立多连接并持续收发；切换小包、分片、慢读、背压、半关闭、对端异常断开、读写挂起时取消和重连 | 按连接与字节流偏移验证数据，不假设一次写对应一次读；关闭后无重复完成、旧连接结果串入新连接或提前释放原生存储 |
| S11 UDP | 单包、批量、辅助数据路径，交替小包、1,200 字节、突发及接收缓冲受限；在待接收时关闭并重建 | 按会话代次与序号验证。受控无损用例要求完整；过载用例单独记录丢包和乱序，区分传输丢包与同一请求重复完成 |
| S12 帧池与资源复用 | 围绕 64、128、256、512、1,024、2,048 字节的分级边界及超大帧构造负载，每级同时保持 15、16、17 个以上活跃帧，反复创建退出工作线程 | 用实际帧申请大小验证命中，检查移动捕获、共享对象析构、线程退出回收和缓存退休路径，不得从已退休缓存取帧 |
| S13 Stop 与 Shutdown | 分别在空闲、队列积压、长链、套接字挂起、延迟取消确认中触发，增加 Stop 后升级为 Shutdown 的序列 | 依照下节区分排空与取消；未终止的主动等待不能被误判为漏唤醒。不可取消的故障任务放在独立进程 |
| S14 长稳混合负载 | 按第 7.7 节轮换任务、定时器、网络、取消、重连和低负载恢复，持续采集线程进度、时延与资源 | 每类有工作可做的负载都有进度；检查吞吐、P95/P99、最长连续恢复段和停止耗时。总任务数增加不能掩盖某一类饥饿 |

### 7.7 执行模型与故障判定

**停止前先结束提交。** 按 [Executor 公开契约](../executor.h#L32) 和 [base 协程生命周期约定](../coroutine/README.md#ownership-and-cancellation) 设计预期值。Stop、Shutdown、析构及主动触发未捕获异常退出前，先停止生产者并等待所有 Post、Spawn、Invoke 调用返回。异步回调可以尚未执行。外部 Invoke 会阻塞到结果或异常交付，S04 单独验证两种结果，不能让它等待 S13 的 Shutdown 来解除阻塞。不得从生产者线程直接操作 corral 的 Event、Nursery、取消对象或内部策略。

| 操作 | 测试控制方式 | 合法结果 |
| --- | --- | --- |
| Stop | 关闭前留有已接收回调、有限等待及 Yield。用屏障确认 Stop 前任务已接收 | 已接收普通任务正常排空，存活根任务可以继续等待。没有外部完成的无限等待需要安排释放或升级到 Shutdown |
| Shutdown | 用已返回的 Post/Spawn 制造下一轮积压，另留已挂起的根任务。通过仍存活的 EventLoop 交付延迟取消确认 | 当前 RunOnce 的快照可以完成，留到后续轮次的 Executor 回调被丢弃。已挂起任务等取消确认后再释放，禁止用关闭后的 Executor::Post 模拟底层确认 |
| Stop → Shutdown | 先让根任务停在可取消的无限等待，确认 Stop 尚未完成，再触发 Shutdown | 取消和关闭回调各发生一次，作用域在关闭后、事件循环前析构 |
| 故意拒绝取消 | 仅在独立子进程模拟不遵守契约的等待器，父进程负责超时和收集现场 | 验证看门狗能识别不前进并保留现场；预期的负向用例单列，不计为正常长稳通过 |

**内部丢弃行为单测。** 在投递门控层放入持有 `std::packaged_task` 的受控回调，取得 future，关闭门控并销毁未执行的任务后再检查 `std::future_errc::broken_promise`。此用例验证内部资源释放，不能用公开 Invoke 和 Shutdown 竞争来构造。

**混合负载安排。** 建议用 10 分钟为一个可重放周期，连续运行 12 个周期。每周期前 2 分钟做低负载与单项唤醒，随后 3 分钟做短链、批量和队列饱和，再用 3 分钟叠加定时器、TCP/UDP、受控取消与重连，最后 2 分钟降低负载、排空并抓取资源样本。至少保留一个执行器跨越所有周期，另一个执行器反复重建，避免只测到了短生命周期。定时器和网络探针贯穿整个周期。高压场景的限流和丢包数据只用于稳定性诊断，不能代替第 8 节固定负载下的性能对比。

**事件核对。** 每个提交分配 `(实例 ID, 实例代次, 任务 ID, 等待代次)`。分别记录尝试、拒绝、已接收、开始、挂起、就绪、恢复、完成、异常、取消和被关闭流程丢弃。区分逻辑根任务、单次等待和恢复请求三个计数层级；同一任务允许挂起多次。仅在所有生产者停下、所有完成确认到达并排空后检查以下等式。

```text
提交尝试数 = 被拒绝数 + 已接收数
已接收根任务数 = 正常完成数 + 异常终止数 + 已取消数 + 按关闭协议未启动即丢弃数
每个已接收根任务的终态记录数 = 1
每个已登记的策略恢复项的消费次数 = 1
最终在途根任务数 = 最终在途 I/O 数 = 待恢复槽数 = 0
```

确定性交错用例比较完整序列；自由并发用例比较线程归属、已知的先后约束、终态和数据内容，不要求两个进程的跨线程事件日志逐字相同。重复提交、串代、丢项和提前析构均应能定位到具体 ID，不能只校验总数相等。

**看门狗与复现。** 由独立监测线程或父进程每秒采集各实例、各负载的完成计数和最老在途时长。仅当有可执行工作或已经超过预期完成期限时判定停滞。建议连续 5 秒无进度先保存诊断，30 秒仍无进度则由父进程判失败；慢设备、消毒器构建和已知延迟确认使用预声明的独立预算。监测器不能跨线程直接读取执行器私有字段，应通过安全发布的快照或线程本地记录获取状态。

失败时冻结最近一段有界事件记录，保存种子、操作流、屏障顺序、二进制标识、模式、后端、队列水位、在途 ID、线程栈和最后进度时间。先用相同种子及屏障顺序复现，再减少任务与并发数。随机种子只能重建负载，不能保证重建系统调度顺序；关键交错必须转换成确定性回归测试。批量重试不能覆盖首次失败记录。

### 7.8 已执行的独立并发压力测试及结论边界

在 Windows x64、MSVC 19.44 上，使用修订前的独立 corral 原型头和原版头，分别构建 Debug、Release。每个测试进程启动 8 个线程，每线程 1,000 轮。每轮使用两个共享同一假事件循环标识的 Nursery。不同线程各自持有对象，不跨线程触碰对方的协程。补丁版每轮先跑两个都不绑定，再跑仅第一个绑定，比较这两次的事件摘要。再与无补丁进程的各线程累计摘要比对。

| 负载 | 每种构建配置、每个对照分支的工作量 | 已观察到的结果 |
| --- | --- | --- |
| 突发提交与嵌套等待 | 8,000 轮，批量大小轮换 1、3、4、5、7、8、9、127、128、129，共 336,800 个 worker，子任务深度 0–12 | 返回值正确，接收与完成数相等，队列排空 |
| 普通回调与重入 | 批内索引从 0 开始，每逢 7、17、31 的倍数分别插入普通回调、capture 和嵌套 drain | 未绑定与混合绑定逐轮摘要一致，原版与候选版 8 个线程的累计摘要均一致 |
| 挂起后取消与隔离 | 每轮第一个 Nursery 启动 8 个无限等待，共 64,000 个；asyncClose 后再由第二个 Nursery 完成一个任务，共 8,000 个 | 逐轮确认等待对象析构计数为 8、关闭回调已到达、第二个实例可继续执行、槽已清空 |

本地复核材料见 [并发压力程序](../../.validation/await-diagnosis-1214/patch-check/stress/test.cc) 和 [独立构建配置](../../.validation/await-diagnosis-1214/patch-check/stress/CMakeLists.txt)。上述两种配置均通过。摘要比对只是一项筛查，不能替代逐 ID 事件核对。线程之间未共享真实 base::Executor，未覆盖真实生产者投递、OS 网络后端、完整 Stop/Shutdown、资源曲线、跨平台长稳或消毒器检查。**当前只可认定独立压力样例通过，完整稳定性仍待验收。**

## 8. 对齐 Boost.Asio 的逐项验收标准

### 8.1 同时保留两个参照

以 [boost-asio-comparison.md](boost-asio-comparison.md) 为负载清单和测量口径。2026-12-14 版记录了基线提交 `3ae8c1a`、暂存树 `132af5694e0f` 和 Boost 1.93.0 / Asio 1.40.0。报告中的 staged 是已做过平台优化的 base。正式验收时冻结本功能接入前的实际版本，保留这些平台修复，在相同机器、负载和工具链上重跑。旧报告的绝对值用于规划，不能与新一轮结果直接相除来宣告通过。

| 组别 | 实现 | 要回答的问题 |
| --- | --- | --- |
| A | 本次改造前的 base，冻结代码及编译参数 | 现有能力和成本是多少 |
| B | 新版库，显式 kCorralFifo，不注入 | 原生队列路径是否受补丁或分支影响 |
| C | 与 B 同一二进制，kBaseChained 注入 | 默认链式路径对当前 base 的收益和副作用是什么 |
| D | 同轮 Boost 单 runner，使用 boost_single_io 和 boost_single_extra | 注入后的绝对成本距 Boost 还有多远 |

第 6 节的独立微基准用于解释机制。正式验收先验证 B、C 与 A 的行为等价性，再看成本。B 和 C 只能改变 Executor 的构造参数。A 使用改造前项目已有的补丁集合。每条原始记录带平台、负载、批次、轮次 ID、执行顺序和窗口长度，只有同批同轮的完整配对才能用于比值。

| 批次 | 主判据 | 使用范围 |
| --- | --- | --- |
| A/B/C | B/A、C/A、C/B | 显式 FIFO 成本、默认链式成本及绑定贡献。相对延迟只跑此批 |
| A/C/D | A/D、C/D | 判断已有优势和 Boost 差距。本批的 C/A 用于交叉检查，不替代主批 |
| B/C/D | 争议项的补充证据 | 单独报告，不能挑选较优结果替换主批 |

两批的 A、C 分行保留，方向冲突标记待复测。不能跨批拼出比值。第 6.4 节的历史四组同轮实验独立报告。

### 8.2 覆盖范围与判定单位

| 负载 | 每平台组合 | 四平台合计 | 比较指标 |
| --- | ---: | ---: | --- |
| [任务与协程](boost-asio-comparison.md#tasks-and-coroutines) | 6 | 24 | 同线程回调 Post、同线程协程 Post、跨线程回调 Post、跨线程协程提交、批量启动、立即完成子协程。比较单位操作 CPU，跨线程保留生产者 CPU |
| [定时器](boost-asio-comparison.md#timers) | 6 | 24 | 1/5/10 ms × 回调/协程。每一项同时比较 CPU 和绝对截止误差 P95，不能以精度换 CPU |
| [网络](boost-asio-comparison.md#tcp-and-udp) | 8 | 32 | TCP/UDP × 发送/接收 × 回调/协程。在有效码率下比较目标进程单位时间 CPU，并保留吞吐及正确性校验 |
| [相对延迟](boost-asio-comparison.md#positive-delays) | 6 | 24，单列 | 1/5/10 ms × PostDelayedTask/WaitFor。同时报告单位时间 CPU、完成次数/秒、单位完成 CPU 和截止误差 P95。只与 base 对照，Boost 填“不适用” |
| 新增稳定性负载 | 单列 | 不并入 80 项 | 多执行器、真实挂起、长链与 I/O 混合、停止期间取消。记录吞吐、CPU、p99 和活性 |

可比 CPU 负载合计 `(6 + 6 + 8) × 4 = 80`。定时器 24 个 P95 值是同批运行的精度指标。相对延迟另有 24 个 CPU 对照。报告里的 58/80 平均领先、48/80 每轮领先仅作背景，不能用领先项总数替代逐行验收。

### 8.3 “不劣化”和“接近”的定义

**硬约束是稳定性通过、无可重复的性能退化、落后项追近 Boost。** 以下数值是为便于验收提出的建议值，尚未获得四平台实测确认。优于 Boost 的结果不设下限，不要求刻意缩小领先幅度。

- **不劣化。** 对越低越好的成本逐项计算 `(X/A - 1) × 100%`，X 分别取 B、C，并附 C/B。吞吐则比较下降比例 `(1 - X/A) × 100%`。CPU 或吞吐损失超过 3%、定时器 P95 或混合负载 p99 恶化超过 5%，立即暂停该项放行并加长复测。阈值用于触发复测，低于阈值但能稳定复现的退化也必须修复。
- **保持优势。** 对 A 已稳定领先 D 的负载，C 应继续领先或处于测量误差内持平，同时满足对 A 的不退化要求。即使 C 仍快于 D，也不能用剩余优势抵消相对 A 的退步。
- **接近 Boost。** 建议对每项可比 CPU 成本要求 `C/D ≤ 1.10`，且落后项的差距不得扩大。定时器 P95 单独比较，建议也以不超过同轮 Boost 的 110% 为接近目标，同时满足相对 A 的精度约束。只有与 C 同轮采集的 D 可以用于放行。若参照为零或样本不足，改报绝对差并标为待复测。
- **相对延迟有效性。** 每轮合并窗口后，用总完成数除以实际秒数计算完成率，总周期或 CPU 时间除以总完成数计算单位成本。用 [Recorder](../benchmarks/io_compare/common.h#L166) 的实际误差样本计算 P95。完成数为零、误差样本缺失或校验失败的轮次保留并调查。完成率按吞吐门槛、单位成本按 CPU 门槛、P95 按定时器精度门槛复测，唤醒变慢导致的低 CPU 不算收益。
- **可重复性。** 主矩阵三轮筛查，出现不利变化、轮次反转、接近边界或已知高波动时，按相同窗口追加至少六轮全排列。若加长窗口，另建复测批次并独立跑满至少九轮，保留原批。预先声明轮数和停止条件。对 n ≥ 9 的有效配对，至少 `ceil(7n/9)` 轮同向变差（9 轮取 7，12 轮取 10），且 95% 区间完全位于不利侧时判为稳定退化。方向冲突、区间跨越验收边界或仍有明显风险时标记证据不足，继续复测。
- **统计口径。** 点估计和区间都用各轮等权均值之比。每次按轮次 ID 对整行有放回抽样，样本量保持为 n，在重采样数据上重新计算同一比值及变化方向。重复 20,000 次，记录种子及百分位算法，第 6.4 节给出复算示例。禁止独立重采样两个实现，禁止把同轮多个窗口当作独立轮次。

**三个决策分别记录。** 正确性失败始终阻止发布。下表将公共改动、优化效果和产品对标分开，所有历史落后项仍保留在明细中。

| 决策 | 通过条件 | 未通过时 |
| --- | --- | --- |
| 公共补丁能否合入 | 第 5、7 节适用的构建、生命周期、正确性和稳定性检查通过，ABI 重编与回滚可执行，显式 FIFO 路径 B 相对 A 无确认退化且证据充分 | 保持接入前的稳定版本。切换模式无法规避公共改动 |
| 平台能否发布默认链式版本 | 通过公共补丁检查，C 相对 A 逐项不退化，核心 await_task 证实命中并达到同轮 Boost 的 110% 目标，真实 I/O、混合尾延迟和退出均通过 | 暂不扩大部署。已创建实例不改模式 |
| 平台是否完成全面对标 | 全部可比 CPU 与定时器精度逐项达到第 8.3 节目标，相对延迟另验不退化，无缺失或证据不足的项目 | 记录差距并跟踪。经确认未经过恢复路径的历史差距仍阻止全面对标通过，独立列出责任模块 |

例如既有 Windows TCP 回调接收九轮落后 19.8%。若同轮复测确认该项没有经过协程恢复且 B、C 均未退化，它只影响全面对标结论。若公共改动引入新退化，仍按对应门槛阻止合入或启用。

### 8.4 立即完成子协程的目标预算

以报告表中四舍五入的数值估算，接近目标上限为 `1.10 × Boost`，需要的降幅为 `1 - 上限 / staged`。正式验收要用未舍入的当轮值。

| 平台 | 单位 | staged | Boost | 报告差距 | 建议成本上限 | 约需降低 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Windows x64 | 周期/次 | 122.7 | 62.7 | +95.6% | 68.97 | 43.8% |
| Linux ARM32 | ns/次 | 565.8 | 266.5 | +112.3% | 293.15 | 48.2% |
| macOS arm64 | ns/次 | 26.2 | 19.7 | +32.6% | 21.67 | 17.3% |
| Android ARMv7 | ns/次 | 337.0 | 198.9 | +69.5% | 218.79 | 35.1% |

Windows 早期注入原型为 72.82 周期/次，距离上述规划上限仍有约 3.85 周期/次。该对照说明为什么仅设“比自身快 20%”不足以满足目标。此处的数字跨实验，仅用于预算，不能作为同轮验收结果。

### 8.5 重点负载与差距归因

| 优先级 | 既有证据 | 本次必须检查的内容 |
| --- | --- | --- |
| P0 | 四个平台的立即完成子协程均落后 | 与上表预算比较，记录槽命中、平均连续恢复段长度、回退原因、真实挂起与取消结果 |
| P1 | Windows TCP 接收九轮，回调和协程分别落后 19.8% 和 22.1% | 同时测每次读取字节数、每帧 IOCP 完成数和完成至回调/协程恢复时间，区分公共收包成本与协程交接 |
| P1 | Linux ARM32 UDP 接收九轮，回调和协程分别落后 6.5% 和 8.7% | 分开测单包、批量及辅助数据路径，记录每包系统调用、就绪事件和恢复次数 |
| P2 | Android 同线程回调 Post 落后 3.0%，5 ms 协程定时器多轮结果波动 | 延长采样，同时保留调度误差。回调未命中策略时重点排查代码布局和测量噪声 |
| P2 | Linux 5/10 ms 协程定时器成本高 1.0%/1.2%，但 P95 更好；Windows UDP 回调收发偏高 | 逐项跟踪 CPU 与精度，保留 timerfd、原生定时器和网络模式，避免改变工作量 |

回调负载可以作为对照。如果回调和协程一起变差，先检查公共路径、流量、二进制和系统负载；若只有协程变差，检查提交、回退和活动帧登记。对无需经过 corral 的既有差距另列优化任务，仍在全量验收表保留该行。不能把未覆盖的指标算作已解决，也不能通过删减取消检查或更改基准任务语义追求达标。

### 8.6 重跑口径与输出

1. 依据 [平台设置](boost-asio-comparison.md#setup-and-reproduction) 固定 Windows x64 MSVC、OpenWrt ARM32 GCC、macOS arm64 Apple Clang、Android ARMv7 NDK。使用 C++20 Release、关闭 LTO。Linux 与 Android 保持原 timerfd 配置。记录版本、编译参数、二进制散列、CPU 亲和性和频率状态。
2. 每组三个实现轮换首、中、末位置。任务预热 400 ms，两个 600 ms 窗口。定时器、相对延迟和网络预热 1 秒，两个 1 秒窗口。每轮先合并窗口，按操作数或实际耗时归一化，各轮等权求算术平均。第 6 节的七轮中位数只用于原型诊断。
3. Windows 任务报告周期/次，网络和定时器报告百万周期/秒；其他平台分别用 ns/次和单核 CPU 百分比。定时器每轮将相对绝对截止时刻的误差取绝对值、排序，取从 1 开始的第 `ceil(0.95 × N)` 个样本，再平均各轮 P95。
4. IPv4 回环，独立对端，10 Mbps、60 fps，UDP 负载每包最多 1,200 字节。校验负载、字节数、序号和运行均值 9.9–10.1 Mbps。保留全部窗口、异常和重试记录。校验失败或低负载导致的低 CPU 不算收益。
5. 产出逐平台逐负载明细，并附原始记录、基线版本、B/C 的构造模式与绑定结果、二进制哈希及 Boost 版本。每一行至少包含以下字段。

```text
平台 | 负载 | 批次 | 配对轮次 ID | 窗口长度 | 模式与绑定结果 | 命中证据
指标/单位 | 有效轮数 | A | B | C | D | 本批比值 | 95% 区间 | 不利轮数
正确性 | 不退化判定 | 接近判定 | 复测依据 | 遗留问题
公共补丁合入 | 平台默认链式版本发布 | 平台全面对标
```

原始数据、复算程序、测试源码、构建参数和哈希随评审归档。仓库外的 `.validation` 链接仅供本地定位，不能作为唯一交付物。

## 9. 本次接入与验证结果

### 9.1 实现范围

[Executor](../executor.cc) 固定构造模式，[SpawnScope](../coroutine/spawn_scope.cc) 在所属线程创建独占策略。[0006](../cmake/patches/corral/0006-corral_resume_policy.patch) 只在构建副本中接入 [ResumePolicy](../coroutine/resume_policy.h)。额外处理第 4.4 节的跨执行器调度风险，登记时保存实际接收回调的队列，析构时在该队列撤销尚未执行的登记。根任务报错时停止接收新槽，保留旧槽并通过原失败通道上报。启用协程时默认构造及仅传线程名的构造均绑定策略，显式 kCorralFifo 不绑定。

| 检查 | 结果与边界 |
| --- | --- |
| Windows x64，MSVC 19.44，协程 ON | Debug、Release 各通过 64 项常规 CTest 和 3 项压力快测。模式测试包含 IOCP 和测试用 WFMO，原有协程、定时器、清理和 TCP/UDP 协程用例覆盖两种模式 |
| Windows x64，协程 OFF | Debug、Release 各通过 60 项。首次 Release 全套运行时 base_event_loop 超时，单独连续复测 3 次及随后完整复跑均通过。未确定首次超时原因 |
| Windows x64，AddressSanitizer | MSVC Release 使用 `/O1 /Zi /DNDEBUG /fsanitize=address`。恢复策略、协程、定时器和 finally 四组 CTest 通过。另跑 4 生产者、8 秒混合压力，两实例分别完成 589,952 和 560,384 项，均完成 8 次回环探针，未报告内存错误 |
| [压力测试](../tests/coroutine_resume_stress_test.cc) | 两个配置均按显式 FIFO、链式、混合三组各运行 60 秒，种子 314159，8 个生产者。另在 Release 混合模式下各完成 1,000 次启停。短时 soak 仅检查命令与探针，不计入长稳验收 |
| 平台与补丁 | 四组模拟工具链条件下验证干净输入、重复配置、完整预应用、部分应用失败及发布隔离。Android ARMv7 使用 NDK 26.1、API 31、Release 实际交叉编译并链接 base 和 8 个测试目标，未在设备运行 |

### 9.2 初次接入后的立即完成子任务（FIFO 优化前）

Windows x64 Release，逻辑 CPU 1。A 使用改造前 `59010e0`，B/C 使用同一份完整 base 可执行文件，D 为 Boost 单 runner。使用[复测脚本](../benchmarks/io_compare/resume_compare.py)按第 6.4 节的四组顺序执行 12 轮，预热 400 ms，合并两个 800 ms 窗口。下表区间按第 8.3 节配对重采样计算。[本地逐轮记录与哈希](../../.validation/resume-impl-1214/paired.jsonl)。

| 实现 | 平均周期/次 | 对照 | 变化 | 95% 区间 |
| --- | ---: | --- | ---: | --- |
| A 接入前 | 121.75 | — | — | — |
| B 显式 FIFO 路径 | 124.29 | B/A | +2.09% | +1.23% 至 +2.91% |
| C 链式 | 74.43 | C/A | −38.87% | −39.25% 至 −38.52% |
| D Boost | 62.78 | C/D | +18.56% | +16.86% 至 +20.25% |

B 在 12 轮中有 11 轮比 A 成本高。C 比 B 低 40.12%，仍高于同轮 Boost 的 110% 预算 69.06 周期/次。该结果只衡量 `await_task`，不能据此推断实际网络收益。两种模式的 UDP 发送基准均完成短时冒烟测试。

**拆分诊断。** 在独立 Nursery 中分别试验恢复函数内联、runSoon 内联、调整判定顺序、移动策略指针和跳过重复调度检查。两轮实验各用五次随机排序采样，未观察到同时稳定改善两种模式的变体。没有将这些试验改动并入 0006。隔离实验只用于定位，不能替代完整 base 的复测。

**剩余验收。** 初次接入时默认使用 FIFO。当前构造规则见第 3 节，FIFO 复测见第 9.3 节。需继续排查链式路径与 Boost 的差距及首次超时，补做第 7 节其余故障注入、UBSan/TSan、真实设备长稳和第 8 节四平台完整性能矩阵。

### 9.3 显式 FIFO 出队优化

未绑定策略时，`drain` 在 `pop_front()` 前分别按值复制回调和参数，仍先出队再调用。MSVC 19.44 Release 对原结构化绑定生成了向量加载、移位和寄存器转换，修改后生成两次指针读取。策略分支的出队方式、存活检查、取消和异步栈处理保持不变。

为区分 FIFO 通用收益和策略接入成本，引入额外对照 P。在接入前的 A（`59010e0`）中只做相同的分字段读取。B 为第 9.2 节的优化前 FIFO，S 为本次优化后的显式 FIFO。另有两组独立实验，将策略指针移到 `scheduled_` 后，以及在此基础上拆分 `runSoon` 的调度分支。所有组使用完整 base，按第 8.3 节口径在 Windows x64 逻辑 CPU 1 交错跑 12 轮。每轮每组预热后合并两个测量窗口，`await_task` 预热 400 ms、每窗 800 ms，`spawn_internal` 预热 200 ms、每窗 400 ms。下表为周期/次。

| 负载 | A 接入前 | B 优化前 | P 接入前同优化 | S 当前 | S/A（95% 区间） | S/P（95% 区间） |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| await_task | 123.38 | 125.01 | 86.92 | 87.26 | −29.27%（−30.03% 至 −28.59%） | +0.40%（−1.34% 至 +1.66%） |
| spawn_internal | 407.32 | 410.44 | 361.20 | 369.16 | −9.37%（−10.81% 至 −7.97%） | +2.20%（+1.66% 至 +2.75%） |

S 在两项负载的 12 轮中均优于 A。与 P 比较时，`await_task` 有 10 轮成本更高，最后两轮出现波动，全部保留。区间跨零，尚不能证明已追平。`spawn_internal` 的 12 轮成本均高于 P，仍需排查批量调度。单独移动策略指针使 `await_task` 比 S 多用 2.48% 的周期，叠加调度分支拆分后，两项负载相对 S 的区间都跨零。因此仅保留出队改动。

本批二进制在默认构造切换前编译，策略版本均显式指定 FIFO 并核对 `bound=0`，不能据此估算默认链式的收益。链式对 Boost 的差距仍引用第 9.2 节。原始数据和二进制哈希见本地 [await_task](../../.validation/resume-eval-1214/verify_await.jsonl) 和 [spawn_internal](../../.validation/resume-eval-1214/verify_spawn.jsonl)，可用[复算脚本](../../.validation/resume-eval-1214/check_verify.py)核对。

### 9.4 默认构造切换后的验证

Windows x64 Release 启用协程时，64 项常规 CTest 及 FIFO、链式、混合模式各 60 秒的 3 项压力快测均通过。[策略测试](../tests/coroutine_resume_policy_test.cc)在无参构造的 Run 和仅传线程名的 Start 中检查实际绑定，同时验证显式 FIFO 不绑定、显式链式绑定。关闭协程时 60 项 CTest 均通过，[构造测试](../tests/executor_resume_mode_test.cc)覆盖无参、仅传线程名、显式 FIFO 和拒绝显式链式。
