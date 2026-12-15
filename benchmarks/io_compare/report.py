"""Aggregate validated runs without mixing cases, periods, or completion modes."""

import argparse
import json
from pathlib import Path
import statistics


PLATFORMS = ["windows", "linux", "android", "macos"]
LIBRARIES = ["base", "boost_asio", "standalone_asio"]
LABELS = {"base": "base", "boost_asio": "Boost.Asio", "standalone_asio": "Asio"}
CASES = {
    "post_internal": "普通异步任务：所属线程内投递",
    "post_external": "普通异步任务：单生产者跨线程投递",
    "delay": "普通异步延迟任务",
    "timer": "可复用定时器",
    "udp_send": "UDP 发送：10 Mbps @ 60 fps",
    "udp_receive": "UDP 接收：10 Mbps @ 60 fps",
    "tcp_send": "TCP 发送：10 Mbps @ 60 fps",
    "tcp_receive": "TCP 接收：10 Mbps @ 60 fps",
}


def distribution(values):
    values = sorted(values)
    if not values:
        raise ValueError("empty sample population")
    def percentile(q):
        position = (len(values) - 1) * q
        lower = int(position)
        upper = min(lower + 1, len(values) - 1)
        return values[lower] + (values[upper] - values[lower]) * (position - lower)
    return [statistics.fmean(values)] + [percentile(q) for q in [.5, .6, .7, .8, .9, .95, .99]]


def table(rows):
    lines = ["| 平台 | 库 | N | avg | p50 | p60 | p70 | p80 | p90 | p95 | p99 |",
             "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for platform, library, values in rows:
        cells = [platform, LABELS[library], str(len(values))]
        cells.extend(f"{value:.3f}" for value in distribution(values))
        lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, help="directory containing PLATFORM-formal/results.jsonl")
    parser.add_argument("--output", required=True)
    parser.add_argument("--summary-output", help="optional path for the machine-readable summary")
    parser.add_argument("--allow-partial", action="store_true")
    parser.add_argument("--platforms", nargs="+", default=PLATFORMS,
                        help="separate platform/compiler IDs as passed to run.py")
    parser.add_argument("--observations", help="optional interpretation to insert before the detailed methods")
    args = parser.parse_args()
    root = Path(args.root)
    records = []
    routes = {}
    for platform in args.platforms:
        source = root / (platform + "-formal") / "results.jsonl"
        if not source.exists():
            if args.allow_partial:
                continue
            raise ValueError(f"missing {platform} results")
        platform_records = [json.loads(line) for line in source.read_text(encoding="utf-8").splitlines()]
        if not args.allow_partial:
            completion = json.loads(source.with_name("complete.json").read_text())
            if completion["passed"] != 180 or len(platform_records) != 180:
                raise ValueError(f"incomplete {platform} suite")
        seen = set()
        for record in platform_records:
            if record["platform"] != platform or record["key"] in seen:
                raise ValueError("platform mismatch or duplicate run")
            seen.add(record["key"])
            if len(record["samples"]) != 10:
                raise ValueError("formal run must contain ten windows")
            samples = record["samples"]
            if any(s["wall_ms"] <= 0 or s["cpu_ms"] < 0 or s["operations"] <= 0 for s in samples):
                raise ValueError("invalid CPU sample")
            if record["case"] in ["timer", "delay"] and len(record["lateness_us"]) != sum(s["operations"] for s in samples):
                raise ValueError("timer error and operation counts differ")
            if record["case"].startswith(("udp_", "tcp_")):
                route = record.get("network")
                if routes.setdefault(platform, route) != route:
                    raise ValueError(f"network endpoints changed for {platform}")
                mbps = sum(s["bytes"] for s in samples) * 8 / (sum(s["wall_ms"] for s in samples) * 1000)
                fps = sum(s["frames"] for s in samples) * 1000 / sum(s["wall_ms"] for s in samples)
                if not 9.9 <= mbps <= 10.1 or not 59.4 <= fps <= 60.6:
                    raise ValueError("complete network measurement missed the mean traffic target")
                if record.get("peer", {}).get("bytes") != 28750000:
                    raise ValueError("missing full peer payload validation")
            records.append(record)
    two_hosts = any(routes.values())
    if two_hosts and not all(routes.values()):
        raise ValueError("cannot combine legacy loopback and two-host results")
    profiles = {(route.get("base_batch"), route.get("packet_bytes", 1200),
                 route.get("paced", False)) for route in routes.values() if route}
    if len(profiles) > 1:
        raise ValueError("cannot combine different UDP receive profiles")
    lines = ["# base、Boost.Asio 与 standalone Asio 多平台 CPU 对比",
             "", "测试日期：2026-12-12。此文件集中列出全部 case，回调和协程分别统计。", "",
             "## 1. 测试范围与统计口径", "",
             "- 基线：Boost 1.93.0（内含 Boost.Asio 1.40.0）、standalone Asio 1.38.2；两者分别比较，并非相同 Asio 版本的封装对比。base 使用采样前冻结的源码及可执行文件，本次基准工作没有修改生产实现。采样期间工作区另有 net→network、回调类型整理等修改；本文结果不包含这些后续改动，不能直接视为当前工作区版本的测量。",
             "- Asio 使用默认 io_context 配置及 awaitable/use_awaitable，每个事件循环一个 run 线程；结果对应这些默认公开 API 配置，不代表自定义分配器或其他调优配置的性能上限。",
             "- 适配器按 case 创建所需 timer/socket，普通 Post 不预先创建无关 I/O 对象。初版 Asio 适配器提前创建 I/O 对象，影响了纯 Post 路径；该批数据已整体排除，本文仅使用修正后、全部编译结束后的重新采样结果。",
             "- 每项配置运行 3 轮，每轮预热 2 秒，再采集 10 个约 2 秒窗口；合计 30 个 CPU 样本、约 60 秒有效测量。每轮轮换库顺序，同一平台不并行运行不同库。",
             "- 四个平台共 240 项配置、720 次正式运行、7200 个 CPU 窗口；正式采样前另有 240 次短时冒烟测试。回调和协程均使用开启协程支持的同一 Release 构建。普通 Post 连续饱和投递，不是固定任务速率测试。",
             "- CPU 占用率 = 进程用户态与内核态 CPU 时间 / 墙钟时间 × 100%；一个逻辑核满载为 100%。外部 Post 包含生产者和工作线程，因此可以超过 100%。网络 peer 位于独立进程，其 CPU 不计入目标。",
             "- CPU 单位成本：先在每个窗口计算 CPU 时间/完成次数（µs/次）或 CPU 时间/传输量（µs/MiB，1 MiB=1,048,576 字节），再对窗口比值计算分位数；这些是窗口平均成本分位数，不是逐任务执行时延分位数。Post 还给出吞吐量，避免把更少完成任务造成的较低 CPU 占用误认为更高效率。",
             "- 表中 avg 为样本算术均值；分位数按排序后 (N−1)×q 位置线性插值。CPU 的 N=30，触发误差的 N 是逐次触发次数，不能混用。30 个窗口的 p99 仅描述本次样本，并非罕见尖峰的精确估计。",
             "- 触发误差 = 实际处理时刻 − 预期截止时刻，单位 µs；正值为迟到，负值为提前。定时器复用一个对象并递增绝对截止时间，延迟投递从上一次完成后重新安排相对延迟。未修改系统定时精度。",
             "- 网络统一为应用层 10,000,000 bit/s、60 帧/s，帧长按 20,833、20,833、20,834 字节循环；UDP 最多 1200 字节/包，16 字节校验头计入流量；TCP 使用同样的帧数据，接收按字节流验证，允许拆分和合并读取。",
             "- IPv4 loopback；请求 1 MiB 收发内核缓冲，TCP_NODELAY 开启；单个在途发送。UDP 关闭目的地址元数据、GSO/GRO 和显式批量发送。UDP 源/目标端口固定，TCP 使用临时端口。发送计入本库的 60 fps 定时节拍成本；接收由独立原生 peer 发流。",
             "- 所有库执行相同的 payload 生成/校验。数据丢失、重复、乱序、截断、提前 EOF 或未完成发送均判失败；每个完整测量段的平均速率须在 9.9–10.1 Mbps。2 秒窗口超出 9.5–10.5 Mbps 的调度/补发波动保留并计数，不因此剔除 CPU 样本。CPU 结果包含这些共有的应用工作。",
             "- Windows/Linux/Android 将工作线程绑定到第二个可用逻辑核，peer/生产者绑定第一个；macOS 使用默认调度。未修改电源计划、调频策略或网络 RPS。结果不代表物理网卡吞吐或全系统中断 CPU。",
             "", "**Windows 计量限制：** `GetProcessTimes` 对低负载存在计量粒度限制，部分窗口甚至完整运行段的 CPU 增量为 0，但 `QueryProcessCycleTime` 能观察到实际工作。下表保留原始 CPU 结果，并额外提供 cycles/次或 cycles/MiB。0 不代表零开销；不得据此宣称 CPU 无差异或零负载，也不使用假定频率把 cycles 换算成 CPU 时间。", "",
             "计量接口说明：[GetProcessTimes](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-getprocesstimes)、[QueryProcessCycleTime](https://learn.microsoft.com/en-us/windows/win32/api/realtimeapiset/nf-realtimeapiset-queryprocesscycletime)。上述零增量现象来自本次实测，不把 FILETIME 的 100 ns 存储单位当成实际计量精度。", "",
             "**延迟 API 的可比范围：** Boost.Asio / Asio 在本次接口范围中没有直接的 delayed-post API，延迟任务项仅列 base，其他库记为 N/A；两者的 `steady_timer` 在定时器项独立对比。外部协程投递使用 Spawn/co_spawn，内部协程使用 Yield/co_await post。", "",
             "| 操作 | base | Boost.Asio / Asio |", "|---|---|---|",
             "| 回调任务投递 | Executor::Post | post |",
             "| 内部协程让出执行 | co_await Executor::Yield | co_await post(use_awaitable) |",
             "| 外部协程投递 | Executor::Spawn | co_spawn |",
             "| 延迟投递 | PostDelayedTask / co_await WaitFor | N/A |",
             "| 定时器 | SetDeadline + 回调 / async_wait | expires_at + async_wait，协程使用 use_awaitable |",
             "| UDP 发送 | Send / async_send | async_send_to |",
             "| UDP 接收 | StartReceive / async_receive_batch | async_receive_from |",
             "| TCP 发送 | Send / async_send（完整缓冲区） | async_write（完整缓冲区） |",
             "| TCP 接收 | StartReceive / async_receive | async_read_some |", "",
             "## 2. 平台与依赖", "",
             "| 平台 | 架构 / 编译器 | 测量接口 |", "|---|---|---|",
             "| Windows 10 19045 / i7-12700KF | x64 / MSVC 19.44，Release | GetProcessTimes + QueryProcessCycleTime |",
             "| Linux 5.4.61 / 双核 Cortex-A7，912 MHz | ARMv7 / OpenWrt GCC 12.3.0，Release | getrusage(RUSAGE_SELF) |",
             "| Android API 31 / 四核 Cortex-A53 | armeabi-v7a / NDK 27.3.13750724、Clang 18.0.4，Release | getrusage(RUSAGE_SELF) |",
             "| macOS 15.2 / M1 Pro | arm64 / AppleClang 16，Release | getrusage(RUSAGE_SELF) |", "",
             "所有目标使用 C++20。Windows 为 /O2 /Ob2 /MD；Linux 为 -O3、Cortex-A7/NEON/hard-float，静态链接 libstdc++/libgcc；Android 为 armeabi-v7a、API 31、c++_static；macOS 为 -O3、arm64。Android 最初使用的 NDK 26 在编译参考库时出现编译器内部错误，最终三套库统一使用 NDK 27.3，未通过关闭优化绕过。", "",
             "依赖版本与来源：[Boost 1.93.0](https://www.boost.org/releases/1.93.0/)、[Asio 1.38.2](https://github.com/chriskohlhoff/asio/tree/asio-1-38-2)。源码、依赖及可执行文件校验值随原始结果保存。", ""]
    if two_hosts:
        # The historical header describes a frozen four-host loopback campaign.
        # Never attribute its hardware, date or source archive to fresh runs.
        lines = [lines[0], "", "## 1. 双机实网测试", "",
                 f"共 {len(records)} 次有效运行。TCP 和 UDP 使用独立设备收发，"
                 "目标流量为 10 Mbps、60 fps。每次运行采集十个窗口。",
                 "CPU 成本仅统计被测进程。Windows 低负载时优先查看每 MiB 周期数。",
                 "", "## 2. 测试设备", "",
                 "| 平台 | 被测端 IPv4 | 流量端 IPv4 |", "|---|---|---|",
                 *(f"| {p} | {r['target']} | {r['peer']} |" for p, r in routes.items()), ""]
        if any("packet_bytes" in route for route in routes.values()):
            batch, packet_bytes, paced = profiles.pop()
            timing = "每三个包分组定时发送" if paced else "整帧连续发送"
            receive = f"base 每批最多 {batch} 包，单包上限 1472 字节" if batch else "base 使用默认接收配置"
            lines.extend([f"UDP 接收实验每包最多 {packet_bytes} 字节，{timing}。{receive}。", ""])
    if args.observations:
        lines[4:4] = [Path(args.observations).read_text(encoding="utf-8"), ""]
    section = 3
    summary = {}
    for case, title in CASES.items():
        lines += [f"## {section}. {title}", ""]
        section += 1
        if case == "delay":
            lines += ["Boost.Asio：N/A；standalone Asio：N/A。以下仅为 base 的直接延迟投递结果。", ""]
        for mode in ["callback", "coroutine"]:
            for period in ([1, 5, 10] if case in ["delay", "timer"] else [1]):
                subset = [r for r in records if r["case"] == case and r["mode"] == mode and r["period_ms"] == period]
                if not subset and args.allow_partial:
                    continue
                label = "回调" if mode == "callback" else "协程"
                if case in ["delay", "timer"]:
                    label += f"，{period} ms"
                lines += [f"### {label}", ""]
                groups = []
                for platform in args.platforms:
                    for library in (["base"] if case == "delay" else LIBRARIES):
                        runs = [r for r in subset if r["platform"] == platform and r["library"] == library]
                        if not runs and args.allow_partial:
                            continue
                        if not args.allow_partial and ({r["repetition"] for r in runs} != {1, 2, 3} or len(runs) != 3):
                            raise ValueError(f"invalid repetitions: {platform}/{library}/{case}/{mode}/{period}")
                        samples = [s for r in runs for s in r["samples"]]
                        errors = [e for r in runs for e in r["lateness_us"]]
                        groups.append((platform, library, samples, errors))
                network = case.startswith(("udp_", "tcp_"))
                units = "µs/MiB" if network else "µs/次"
                unit_count = lambda s: s["bytes"] / 1048576 if network else s["operations"]
                lines += ["进程 CPU 占用率（%，单核=100%）：", "",
                          table([(p, l, [s["cpu_ms"] / s["wall_ms"] * 100 for s in ss]) for p, l, ss, _ in groups]), "",
                          f"单位工作量 CPU 时间（{units}）：", "",
                          table([(p, l, [s["cpu_ms"] * 1000 / unit_count(s) for s in ss]) for p, l, ss, _ in groups]), ""]
                windows = [(p, l, [s["cycles"] / unit_count(s) for s in ss]) for p, l, ss, _ in groups if p == "windows"]
                if windows:
                    lines += ["Windows 补充：" + ("cycles/MiB" if network else "cycles/次") + "（不换算时间）：", "", table(windows), ""]
                if case in ["delay", "timer"]:
                    lines += ["逐次触发误差（µs）：", "", table([(p, l, es) for p, l, _, es in groups]), ""]
                lines += ["实际完成量（合并有效测量窗口）：", "",
                          "| 平台 | 库 | " + ("平均 Mbps | 平均帧/s | 窗口最低 Mbps | 窗口最高 Mbps | 偏差窗数（±5%）" if network else "次/s | 完成次数") + " |",
                          "|---|---|---:|---:|" + ("---:|---:|---:|" if network else "")]
                for p, l, ss, errors in groups:
                    seconds = sum(s["wall_ms"] for s in ss) / 1000
                    if network:
                        values = [sum(s["bytes"] for s in ss) * 8 / seconds / 1e6, sum(s["frames"] for s in ss) / seconds]
                    else:
                        operations = sum(s["operations"] for s in ss)
                        values = [operations / seconds, operations]
                    row = f"| {p} | {LABELS[l]} | {values[0]:.3f} | {values[1]:.3f} |"
                    if network:
                        rates = [s["bytes"] * 8 / (s["wall_ms"] * 1000) for s in ss]
                        row += f" {min(rates):.3f} | {max(rates):.3f} | {sum(not 9.5 <= x <= 10.5 for x in rates)} |"
                    lines.append(row)
                    summary[(p, l, case, mode, period).__repr__()] = {
                        "cpu_percent": distribution([s["cpu_ms"] / s["wall_ms"] * 100 for s in ss]),
                        "cpu_unit": distribution([s["cpu_ms"] * 1000 / unit_count(s) for s in ss]),
                        "cycles_unit": distribution([s["cycles"] / unit_count(s) for s in ss]),
                        "lateness_us": distribution(errors) if errors else None,
                        "windows": len(ss), "timing_events": len(errors), "rates": values,
                        "rounds": [{
                            "repetition": r["repetition"],
                            "cpu_percent_avg": statistics.fmean(s["cpu_ms"] / s["wall_ms"] * 100 for s in r["samples"]),
                            "cpu_unit_avg": statistics.fmean(s["cpu_ms"] * 1000 / unit_count(s) for s in r["samples"]),
                            "cycles_unit_avg": statistics.fmean(s["cycles"] / unit_count(s) for s in r["samples"])
                        } for r in subset if r["platform"] == p and r["library"] == l]}
                lines.append("")
    legacy_sources = [f"## {section}. 复现与原始记录", "",
              "基准实现与运行说明：[benchmarks/io_compare](../benchmarks/io_compare/README.md)。",
              "原始结果、构建说明和摘要位于 [validation/io-cpu-20261212](validation/io-cpu-20261212/)。不同模式、周期、方向的数据未合并成一个分位数。", "",
              "- [Windows 原始样本](validation/io-cpu-20261212/windows-results.jsonl.gz)、[Linux 原始样本](validation/io-cpu-20261212/linux-results.jsonl.gz)、[Android 原始样本](validation/io-cpu-20261212/android-results.jsonl.gz)、[macOS 原始样本](validation/io-cpu-20261212/macos-results.jsonl.gz)。",
              "- [完整性校验](validation/io-cpu-20261212/validation.json)、[分位数及每轮均值](validation/io-cpu-20261212/summary.json)、[平台构建条件](validation/io-cpu-20261212/environment.json)。",
              "- [冻结的编译源码](validation/io-cpu-20261212/frozen-compiled-source.tar.gz)、[源码 SHA-256](validation/io-cpu-20261212/compiled-source-sha256.json)、[依赖版本](validation/io-cpu-20261212/dependencies.json)。各平台 metadata 文件保存实际可执行文件 SHA-256。", "",
              "原始记录目录受仓库现有 .gitignore 规则忽略，保留在本地且未暂存；分享报告时需要一并带上该目录。为复现本轮结果，应使用冻结源码，不能直接用采样期间已发生后续修改的工作区替代。", ""]
    if two_hosts:
        lines += [f"## {section}. 复现与原始记录", "",
                  "各平台结果目录下的 metadata.json 和 results.jsonl 保存测试参数和逐轮数据。",
                  "参见[双机测试说明](../benchmarks/io_compare/README.md)。", ""]
    else:
        lines += legacy_sources
    Path(args.output).write_text("\n".join(lines), encoding="utf-8")
    summary_output = Path(args.summary_output) if args.summary_output else Path(args.output).with_suffix(".summary.json")
    summary_output.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"Generated report from {len(records)} validated runs")


if __name__ == "__main__":
    main()
