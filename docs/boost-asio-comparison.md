# base vs. Boost.Asio performance

2026-12-15 · C++20 Release · base `kBaseChained` · Boost.Asio 1.93.0 `io_context(1)` · [简体中文](boost-asio-comparison.zh-CN.md)

[Summary](#summary) · [Priorities](#optimization-priorities) · [Tasks and coroutines](#tasks-and-coroutines) · [Timers](#timers) · [TCP and UDP](#tcp-and-udp) · [Chained vs. FIFO](#chained-resumption-and-fifo) · [Method](#setup-and-reproduction)

## Summary

**base used less CPU than Boost in 88/140 cases (62.9%).** It won every round in 75. Cross-thread submissions, batch spawn and Yield won all 28 comparisons. Android alone had a lower mean cost for awaiting an immediately completing child.

On two-host networks, base won **9/28** send and **12/28** receive cases. The longer Windows coroutine receive tests measured **-1.22%** for TCP and **+3.94%** for UDP.

Each column represents one platform and toolchain. Each case has one vote based on mean CPU cost. **Negative values favor base.** 🟢 indicates at least 10% lower cost and 🔴 at least 10% higher cost. The win rate counts cases and does not estimate application-wide savings.

### Results by platform

| Platform | Wins / cases | Losses | Win rate | Won every round | Lost every round |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sunxi Linux ARM32 · GCC | 11/20 | 9 | 55.0% | 9 | 3 |
| Sunxi Linux ARM32 · Clang | 14/20 | 6 | 70.0% | 11 | 3 |
| Linux x86-64 · GCC | 13/20 | 7 | 65.0% | 9 | 1 |
| Linux x86-64 · Clang | 15/20 | 5 | 75.0% | 14 | 1 |
| Sunxi Android · ARMv7 | 14/20 | 6 | 70.0% | 12 | 4 |
| macOS · arm64 | 16/20 | 4 | 80.0% | 15 | 1 |
| Windows · x64 | 5/20 | 15 | 25.0% | 5 | 6 |
| **Total** | 88/140 | 52 | 62.9% | 75 | 19 |

### Results by workload

| Workload | Wins / cases | Losses | Win rate | Won every round | Lost every round | Rating |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Post | 13/14 | 1 | 92.9% | 13 | 1 | ⭐⭐⭐⭐⭐ |
| Cross-thread coroutine | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Batch spawn | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Local Yield | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Await child | 1/7 | 6 | 14.3% | 1 | 5 | ⭐ |
| Timers | 32/42 | 10 | 76.2% | 30 | 5 | ⭐⭐⭐⭐ |
| TCP send | 3/14 | 11 | 21.4% | 0 | 1 | ⭐ |
| TCP receive | 5/14 | 9 | 35.7% | 2 | 3 | ⭐⭐ |
| UDP send | 6/14 | 8 | 42.9% | 3 | 2 | ⭐⭐ |
| UDP receive | 7/14 | 7 | 50.0% | 5 | 2 | ⭐⭐⭐ |

Ratings start at one star and gain a star at 25%, 50%, 75% and 90% wins. They measure neither effect size nor statistical significance.

The main tables cover 20 cases on each of seven configurations. Child awaits ran for nine rounds and other cases for three. Timer accuracy, follow-up experiments and FIFO comparisons are reported separately and carry no extra votes.

## Optimization priorities

| Priority | Focus | Test and target |
| --- | --- | --- |
| P0 | x86 Clang UDP callback send (+38.53%) and Android UDP callback receive (+29.56%) | Run 6 longer rounds with fixed peers. If the gap persists, isolate validation, syscall and callback costs. Target a gap ≤ 5%. |
| P0 | Child awaits on x86 GCC, macOS and Windows | Count queue operations and resumptions on immediate completion. Target a 9-round gap below 10%. |
| P1 | macOS TCP callback send and Sunxi Clang coroutine receive | Repeat on a stable path. Use CPU and completions per MiB to separate fragmentation, wakeups and resumption costs. |
| P1 | Windows TCP callback receive (+11.29%) | Measure IOCP completion processing and read reissue separately. Recheck cycles per MiB. |
| P1 | Windows timers | Reduce wakeups while keeping P95 error below 1 ms at each interval. Recheck CPU and firing counts. |
| P1 | Linux x86 UDP receive | Test both senders and pacing patterns separately. Enable batching only where CPU per packet drops consistently. |
| P2 | Windows TCP / UDP coroutine receive | Both longer tests met the target. Keep the current paths and monitor the 5% limit over six rounds with the same peer. |

Change one factor at a time. Before retaining a change, repeat the comparison on all seven configurations to confirm the gain and check for sustained regressions elsewhere.

## Tasks and coroutines

base used less CPU than Boost in every round of **35/42 cases**.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Local Post | -1.82% | -6.22% | 🟢 -27.64% | 🟢 -28.45% | +4.95% | -7.12% | 🟢 -93.96% |
| Cross-thread Post | 🟢 -51.00% | 🟢 -51.14% | 🟢 -76.99% | 🟢 -79.93% | 🟢 -69.14% | 🟢 -78.45% | 🟢 -83.66% |
| Cross-thread coroutine | 🟢 -58.47% | 🟢 -63.37% | 🟢 -67.29% | 🟢 -68.15% | 🟢 -70.50% | 🟢 -79.47% | 🟢 -80.89% |
| Batch spawn | 🟢 -75.08% | 🟢 -75.15% | 🟢 -42.75% | 🟢 -48.81% | 🟢 -95.63% | 🟢 -68.10% | 🟢 -88.06% |
| Local Yield | 🟢 -24.41% | 🟢 -32.94% | 🟢 -25.94% | 🟢 -28.83% | 🟢 -24.98% | 🟢 -37.70% | 🟢 -84.27% |
| Await child | +9.48% | +7.58% | 🔴 +12.75% | +2.57% | 🟢 -29.33% | 🔴 +12.71% | 🔴 +13.07% |

Cross-thread Post reduced CPU cost by 51.00–83.66% and local Yield by 24.41–84.27%. Both Sunxi Linux builds met the under-10% gap target for child awaits. x86 GCC, macOS and Windows lost all nine rounds of that case.

## Timers

**32/42 cases** used less CPU on average, including 30 that won every round. CPU cost is normalized by elapsed time. Timers advance absolute deadlines and catch up after late wakeups, so firing counts can differ.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 ms callback | -9.93% | -9.93% | 🟢 -52.13% | 🟢 -30.81% | 🟢 -14.30% | 🟢 -42.10% | 🔴 +41.11% |
| 5 ms callback | 🟢 -13.57% | -9.04% | 🟢 -45.56% | 🟢 -35.41% | 🟢 -11.34% | 🟢 -40.66% | 🔴 +26.77% |
| 10 ms callback | -2.89% | -5.32% | 🟢 -19.50% | 🟢 -22.79% | 🟢 -10.17% | 🟢 -40.23% | 🔴 +38.23% |
| 1 ms coroutine | +1.62% | -4.89% | 🟢 -36.50% | 🟢 -57.26% | -7.16% | 🟢 -41.30% | 🔴 +30.61% |
| 5 ms coroutine | +7.62% | -2.84% | 🟢 -57.13% | 🟢 -48.78% | -9.78% | 🟢 -31.23% | 🔴 +22.71% |
| 10 ms coroutine | +4.95% | +1.75% | 🟢 -30.71% | 🟢 -33.99% | -8.73% | 🟢 -40.20% | +7.51% |

### P95 absolute deadline error

Each cell shows **base / Boost** in microseconds. Lower is better. We sort absolute errors per round, take rank ⌈0.95 × firing count⌉ and average the round P95 values equally.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 ms callback | 164 / 194 | 144 / 196 | 29,364 / 1,084,144 | 39,547 / 1,157,491 | 57 / 71 | 313 / 497 | 453 / 14,166 |
| 5 ms callback | 186 / 292 | 196 / 219 | 28,249 / 111,086 | 34,487 / 192,076 | 215 / 267 | 1,243 / 1,244 | 504 / 13,797 |
| 10 ms callback | 211 / 219 | 182 / 207 | 27,469 / 34,999 | 23,402 / 96,086 | 209 / 225 | 2,172 / 2,080 | 534 / 13,441 |
| 1 ms coroutine | 183 / 226 | 159 / 185 | 33,406 / 1,136,234 | 51,851 / 1,188,371 | 68 / 66 | 542 / 391 | 427 / 14,433 |
| 5 ms coroutine | 211 / 223 | 200 / 254 | 55,862 / 199,161 | 24,674 / 126,870 | 177 / 236 | 1,368 / 1,271 | 722 / 11,197 |
| 10 ms coroutine | 278 / 279 | 241 / 244 | 37,867 / 56,999 | 22,743 / 40,373 | 195 / 225 | 2,185 / 2,110 | 384 / 11,438 |

base had lower P95 error in 37/42 cases. Windows spent more CPU in all six cases and kept P95 below 1 ms across all six. macOS used less CPU in all six, with a larger P95 in four.

### Firing counts on the Linux x86 VM

Cells show **base / Boost** mean firings per round across both windows. The large difference in work completed at 1 ms makes elapsed-time CPU a poor proxy for per-firing cost.

| Build | 1 ms callback | 5 ms callback | 10 ms callback | 1 ms coroutine | 5 ms coroutine | 10 ms coroutine |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| x86 GCC | 1,000 / 218 | 198 / 200 | 100 / 100 | 980 / 216 | 200 / 203 | 100 / 100 |
| x86 Clang | 1,020 / 180 | 201 / 169 | 100 / 104 | 1,006 / 180 | 201 / 189 | 100 / 100 |

## TCP and UDP

**21/56 cases** used less CPU on average, including 10 that won every round. All 56 cases used two hosts at 10 Mbps of application data and 60 frames/s. Each frame was sent in a burst, with UDP datagrams capped at 1,200 bytes.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP send · callback | +7.37% | +0.25% | 🔴 +11.21% | -6.63% | -2.74% | 🔴 +55.36% | 🔴 +12.12% |
| TCP send · coroutine | +3.22% | 🟢 -16.76% | +0.91% | 🔴 +21.36% | +1.86% | +1.31% | +2.56% |
| TCP receive · callback | +1.21% | -0.24% | -4.60% | 🟢 -11.80% | 🔴 +16.12% | 🔴 +12.98% | +3.85% |
| TCP receive · coroutine | +9.16% | 🔴 +10.60% | +8.80% | -8.99% | +3.44% | -9.06% | +1.16% |
| UDP send · callback | -5.41% | +2.75% | +3.36% | 🔴 +38.53% | +0.94% | 🟢 -27.36% | +4.34% |
| UDP send · coroutine | +9.98% | -1.81% | -3.79% | 🔴 +10.58% | 🟢 -13.87% | 🟢 -26.28% | +4.02% |
| UDP receive · callback | -8.44% | -5.48% | 🔴 +11.01% | +8.33% | 🔴 +29.56% | 🟢 -22.69% | +2.49% |
| UDP receive · coroutine | -2.37% | 🔴 +17.73% | 🔴 +21.15% | 🟢 -12.36% | -9.86% | 🟢 -13.65% | 🔴 +12.58% |

**22/56 cases were within 5% on average.** base won all rounds in 10, lost all rounds in 8 and split the rounds in the other 38. UDP callback sends on x86 Clang and UDP callback receives on Android cost more than Boost in every round.

The largest gap was macOS TCP callback send (+55.36%). CPU ranged from 1.16%–2.67% of one core for base and 1.15%–1.36% for Boost. The Mac link required multiple retries. Confirm the gap on a stable link.

### Windows receive follow-up

Each case ran for six rounds of 2 × 2 seconds with a Linux x86 GCC sender. CPU is measured in million cycles/s. The coroutine receive target allows up to 5% higher mean cost than Boost and is evaluated here.

| Scenario | base | Boost | vs. Boost | Wins | 5% target |
| --- | ---: | ---: | ---: | ---: | ---: |
| TCP receive · coroutine | 8.97 | 9.08 | -1.22% | 3/6 | Met |
| UDP receive · coroutine | 20.44 | 19.67 | +3.94% | 1/6 | Met |
| TCP receive · callback | 8.52 | 7.65 | 🔴 +11.29% | 1/6 | — |

Both coroutine means met the target. UDP won just one round, so repeat it at different times. TCP callback receive lost five of six rounds and merits a separate investigation.

TCP coroutine receives averaged **250 / 261 reads per round** and **7.52 / 7.62 million cycles/MiB** in base / Boost order. A TCP read may span part of a frame or multiple frames.

### UDP sender sensitivity on Linux x86 GCC

Cells show base CPU as a fraction of one core and the change against Boost under the same conditions. Each profile ran for three rounds. Paced senders spread groups of three datagrams across the frame interval.

| Sender | Delivery | Callback receive | Coroutine receive |
| --- | --- | ---: | ---: |
| Windows | Frame burst | 0.643% (+11.01%) | 0.615% (+21.15%) |
| macOS | Frame burst | 1.164% (+4.89%) | 1.302% (+12.16%) |
| Windows | Paced | 1.156% (-0.70%) | 1.285% (-3.63%) |
| macOS | Paced | 1.582% (-3.16%) | 1.696% (+7.59%) |

Pacing narrowed the gap between senders but increased absolute CPU use for both receive modes with both senders. Keep pacing as a diagnostic option.

The absolute gap in base CPU between senders was **0.520 / 0.687 percentage points** for bursts and **0.426 / 0.410 percentage points** for paced delivery, in callback / coroutine order. Both the network path and host scheduling can affect this difference.

### UDP batch receive on Linux x86 GCC

Windows sent frame bursts of up to 256 bytes per datagram, about 4,920 packets/s. Both variants used 1,472-byte receive slots. Only the maximum batch size changed. Values are mean CPU ns per delivered packet over nine rounds.

| Scenario | One packet | Up to 16 | vs. single | Batch wins |
| --- | ---: | ---: | ---: | ---: |
| UDP receive · callback | 1,778.6 | 1,781.2 | +0.14% | 5/9 |
| UDP receive · coroutine | 1,963.1 | 1,812.7 | -7.66% | 5/9 |

Batching won only five rounds in either mode. The median paired change for coroutines was -1.17%. One expensive single-packet round strongly influenced the mean. Keep batching opt-in.

This is a base-only comparison. The main tests used the default single slot of 65,535 bytes. Use the 1,472-byte configuration only when the workload respects that datagram limit.

## Chained resumption and FIFO

This section compares two base policies. **Negative values favor the default `kBaseChained` over `kCorralFifo`.** **48/77 cases** used less CPU on average, including 26 that won every round.

**Keep chained resumption as the default.** It won 21/21 cross-thread coroutine, batch spawn and child-await comparisons combined. It won only 11/28 coroutine network cases. Validate network-heavy applications with their own traffic.

### Awaiting an immediately completing child

| Build | Unit | Chained | FIFO | Boost | Chained vs. FIFO | Chained vs. Boost |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Sunxi GCC | ns/op | 292.36 | 559.37 | 267.04 | 🟢 -47.73% | +9.48% |
| Sunxi Clang | ns/op | 332.49 | 631.97 | 309.06 | 🟢 -47.39% | +7.58% |
| x86 GCC | ns/op | 11.60 | 19.54 | 10.29 | 🟢 -40.64% | 🔴 +12.75% |
| x86 Clang | ns/op | 10.76 | 24.88 | 10.49 | 🟢 -56.74% | +2.57% |
| Android | ns/op | 140.46 | 295.79 | 198.76 | 🟢 -52.51% | 🟢 -29.33% |
| macOS | ns/op | 22.69 | 27.29 | 20.13 | 🟢 -16.87% | 🔴 +12.71% |
| Windows | cycles/op | 72.42 | 87.56 | 64.05 | 🟢 -17.29% | 🔴 +13.07% |

Chained resumption won all 63 paired child-await rounds, reducing mean cost by 16.87–56.74% across builds. An immediately completing child can avoid queueing. Yield still waits for the next loop turn, and timers and sockets also pay for wakeups and I/O.

### CPU change from FIFO to chained resumption

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Cross-thread coroutine | -4.20% | -4.51% | -5.54% | 🟢 -10.12% | -8.94% | -2.60% | -0.64% |
| Batch spawn | -9.47% | -5.70% | -8.24% | 🟢 -19.20% | 🟢 -11.51% | -5.26% | -0.98% |
| Local Yield | +4.31% | -2.92% | +0.32% | -1.55% | -1.86% | +4.29% | +6.49% |
| Await child | 🟢 -47.73% | 🟢 -47.39% | 🟢 -40.64% | 🟢 -56.74% | 🟢 -52.51% | 🟢 -16.87% | 🟢 -17.29% |
| 1 ms coroutine | -0.69% | -0.71% | -9.50% | 🟢 -30.05% | +5.55% | -0.30% | -1.07% |
| 5 ms coroutine | -0.95% | -8.15% | 🔴 +48.59% | +3.76% | -2.16% | 🔴 +33.83% | 🔴 +10.34% |
| 10 ms coroutine | 🟢 -11.45% | +3.37% | 🔴 +20.67% | -1.31% | -2.83% | +0.71% | -0.39% |
| TCP send · coroutine | 🔴 +25.05% | 🟢 -13.68% | 🟢 -10.70% | 🔴 +13.24% | +0.57% | -1.54% | +4.59% |
| TCP receive · coroutine | +4.90% | +8.04% | 🟢 -16.42% | 🟢 -19.93% | +0.02% | 🔴 +18.64% | -4.87% |
| UDP send · coroutine | 🔴 +21.19% | -3.38% | -5.60% | +1.21% | -8.39% | +9.93% | +7.58% |
| UDP receive · coroutine | -1.43% | +3.24% | 🔴 +32.72% | 🟢 -20.18% | +4.63% | 🔴 +14.37% | +5.98% |
| Chained wins | 7/11 | 8/11 | 7/11 | 8/11 | 7/11 | 5/11 | 6/11 |

| Workload | Wins / cases | Losses | Win rate | Won every round | Lost every round |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tasks and coroutines | 24/28 | 4 | 85.7% | 22 | 3 |
| Timers | 13/21 | 8 | 61.9% | 1 | 1 |
| TCP and UDP | 11/28 | 17 | 39.3% | 3 | 3 |
| Total | 48/77 | 29 | 62.3% | 26 | 7 |

## Setup and reproduction

Measurements used the 2026-12-15 working tree at `8ecc05b` with staged and unstaged changes. The base and Boost adapters and the peer used the same benchmark sources.

### Compiler choice

Counts below show where the Clang build of base used less CPU than the GCC build on the same device. They use absolute costs, with all cases in each group as the denominator.

| Linux platform | Tasks and coroutines | Timers | TCP and UDP | Total |
| --- | ---: | ---: | ---: | ---: |
| Sunxi ARM32 | 1/6 | 5/6 | 3/8 | 9/20 |
| x86-64 | 3/6 | 4/6 | 4/8 | 11/20 |

A fresh standalone native Linux x86-64 configuration prefers `clang++` when available. Explicit selections, existing builds, parent projects and cross toolchains keep their settings. Both compilers require C++20. The x86 builds also differ in their standard libraries, so these measurements cannot isolate compiler effects.

### Builds and network peers

| Target | Toolchain | Network peer |
| --- | --- | --- |
| Sunxi Linux ARM32 | OpenWrt 23.05.5 · Cortex-A7 hard-float · GCC 12.3 / Clang 19.1.7 · musl · libstdc++ | Windows |
| Linux x86-64 | KVM · 8 vCPU · GCC 14.3 + static libstdc++ / Clang 19.1.7 + libc++ | Windows |
| Sunxi Android | NDK r27d · armeabi-v7a · API 31 | Windows |
| macOS | arm64 · Apple Clang 16 | Linux x86 GCC |
| Windows | x64 · MSVC · `/O2 /Ob2` | Linux x86 GCC |

The table lists the main network peers. Linux Clang came from Zig 0.14.1. Non-Windows builds used `-O3`. The x86 sender experiment also used a Mac.

### Sampling and calculation

- The main suite includes 1,197 valid measurements including FIFO. Implementations rotated in order. Both windows were pooled before normalization and each round received equal weight. Percentage changes use unrounded means in `(base mean / reference mean − 1) × 100%`.
- Tasks used a 300 ms warm-up and 2 × 400 ms samples, measured in CPU ns/op including producer CPU for cross-thread submissions. Timers and network tests used a 500 ms warm-up and 2 × 500 ms samples, measured as a percentage of one core. Windows used cycles/op and million cycles/s respectively. Absolute costs in different units are not comparable.
- Network costs cover only the target process, including payload generation or verification. The endpoints check the full byte stream or UDP sequence, allowing a final second for completion. Short runs required 3,125,000 bytes and 9.7–10.3 Mbps over both windows, with 9.733–10.297 Mbps observed. Long Windows runs required 6,875,000 bytes and 9.9–10.1 Mbps.
- Incomplete and off-rate runs were repeated. CPU variation in valid runs was retained. Results describe successful delivery at fixed load. They cannot establish peak throughput, packet loss rates or system interrupt costs. UDP uses application dispatch time with kernel receive timestamps disabled by default.

With the listed peers, 420 of 551 network attempts passed validation, including FIFO. macOS completed 60/160, Sunxi GCC 60/82 and Sunxi Clang 60/69. The other four builds completed 60/60 each. Off-rate traffic, timeouts and payload errors all trigger retries, so these ratios do not measure packet loss.

[Two-host instructions](../benchmarks/io_compare/README.md#run) · [UDP options](../benchmarks/io_compare/README.md#udp-receive-experiments) · [Shared workload](../benchmarks/io_compare/workload.h) · [Coroutine cases](../benchmarks/io_compare/coroutine_extra.h)
