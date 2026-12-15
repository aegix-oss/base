# base vs. Boost.Asio

[简体中文](boost-asio-comparison.zh-CN.md) · [Project home](../README.md) · [Benchmark guide](../benchmarks/io_compare/README.md) · [Results CSV](data/boost-asio-20261214.csv) · [Measurements and analysis scripts](data/boost-asio-20261214.zip)

2026-12-14 · C++20 Release · Boost 1.93.0 · Single-threaded `io_context(1)`

**All new TCP and UDP measurements use two hosts on a real network.** See the [two-host guide](../benchmarks/io_compare/README.md#run). Sections 1–7 preserve the original seven-build baseline with loopback networking. Two-host results are reported separately and excluded from the original win rate.

**base won 98 of 140 CPU comparisons (70%).** Cross-thread submission, batch spawn and Yield beat Boost in every round on all platforms. Network receive and child awaits on several targets were the main gaps.

## Two-host TCP and UDP receive

**Fixed sender.** The same Mac sends to Windows x64 MSVC and Linux x86-64 GCC 14.3 (KVM) in separate runs. Each receiver compares the default `kBaseChained` with its own Boost.Asio `io_context(1)`. **Negative values mean lower CPU cost for base.** Each round uses two 2 s windows. Linux has four rounds per case. Windows has eight TCP rounds and fourteen UDP rounds per case, with the order rotated across rounds.

| Receive | Windows x64 | Wins | Linux x86-64 GCC | Wins |
| --- | ---: | ---: | ---: | ---: |
| TCP callback | +4.64% | 2/8 | -0.19% | 2/4 |
| TCP coroutine | 🔴 +10.64% | 4/8 | -0.52% | 1/4 |
| UDP callback | +5.24% | 4/14 | -11.95% | 2/4 |
| UDP coroutine | 🔴 +10.04% | 1/14 | -9.04% | 3/4 |

**Cross-check with the two targets sending to one another.** Four rounds at 2 s per window and six rounds at 500 ms per window. Each column uses its own local Boost baseline.

| Receive | Windows · 2 s | Windows · 500 ms | x86 GCC · 2 s | x86 GCC · 500 ms |
| --- | ---: | ---: | ---: | ---: |
| TCP callback | +4.26% | +3.66% | +5.64% | -11.17% |
| TCP coroutine | 🔴 +11.66% | -0.39% | 🔴 +25.08% | +0.25% |
| UDP callback | 🔴 +20.83% | 🔴 +24.40% | 🔴 +39.24% | 🔴 +21.98% |
| UDP coroutine | +3.65% | -2.27% | +2.71% | 🔴 +43.46% |

Each run warms up for 500 ms and pools two windows. The 10 Mbps, 60 fps workload checks the full payload and UDP sequence. Long runs require 9.9–10.1 Mbps, short runs 9.7–10.3 Mbps. The tables compare mean million cycles/s on Windows and mean single-core utilization on Linux. [Per-round CPU, bytes and rates](data/boost-asio-lan-receive-20261214.csv).

**With the Mac sending, Linux TCP means are within 1% of Boost and UDP costs are 9.04%–11.95% lower.** Windows coroutine receives cost 10.64% more for TCP and 10.04% more for UDP. UDP coroutine receive won only one of fourteen rounds and remains the first priority. Results varied with the sender, particularly for Linux UDP callbacks. Network paths and host load also varied. Runs with UDP validation failures or out-of-range traffic were repeated. These numbers measure CPU cost for complete delivery and cannot establish packet loss rates.

On Windows, eligible reads run after the IOCP dispatch guard retires. The new paths defer to the queue during shutdown, nested dispatch or pending pump work. Native TCP requests [suppression of the implicit handle event](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setfilecompletionnotificationmodes). Plain UDP reads skip control-message setup. Linux x86-64 GCC reuses the single-datagram decoder when ancillary data is disabled. Its TCP and epoll dispatch paths are unchanged.

## 1. Original baseline win rate

Five platforms produced seven builds with 20 cases each. Both Linux targets ran GCC and Clang separately. Lower mean CPU cost wins a case. Application savings depend on the workload mix.

| Platform and compiler | Wins | Losses | Win rate | Won every round | Lost every round |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sunxi Linux ARM32 · GCC | 12 | 8 | 60% | 8 | 4 |
| Sunxi Linux ARM32 · Clang | 13 | 7 | 65% | 10 | 3 |
| Linux x86-64 · GCC | 15 | 5 | 75% | 10 | 3 |
| Linux x86-64 · Clang | 16 | 4 | 80% | 9 | 0 |
| Sunxi Android ARMv7 | 15 | 5 | 75% | 12 | 1 |
| macOS arm64 | 17 | 3 | 85% | 13 | 1 |
| Windows x64 | 10 | 10 | 50% | 6 | 3 |
| **Total** | **98** | **42** | **70%** | **68** | **15** |

**base beat Boost in every round of 68 cases.** macOS led at 85%, followed by Linux x86-64 Clang at 80%. Windows split its cases evenly.

## 2. Coroutines and scheduling

Tables show the CPU cost change for base with chained resumption relative to Boost. **Negative is better.** Child awaits and selected cases use nine rounds, other cases use three. Sunxi and x86 denote Linux ARM32 and Linux x86-64. Android denotes Sunxi Android.

🟢 At least 20% lower cost · 🔴 At least 10% higher cost · Other cells show the value alone. Colors highlight magnitude. Wins use a zero threshold.

| Workload | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Local Post | -2.10% | -5.92% | 🟢 -28.77% | 🟢 -33.24% | +4.40% | -7.87% | 🟢 -94.43% |
| Cross-thread Post | 🟢 -53.69% | 🟢 -51.92% | 🟢 -76.93% | 🟢 -80.05% | 🟢 -67.37% | 🟢 -64.20% | 🟢 -83.61% |
| Cross-thread coroutine | 🟢 -59.38% | 🟢 -64.15% | 🟢 -66.61% | 🟢 -67.22% | 🟢 -71.72% | 🟢 -78.66% | 🟢 -80.54% |
| Batch spawn | 🟢 -73.35% | 🟢 -75.34% | 🟢 -44.62% | 🟢 -47.72% | 🟢 -95.78% | 🟢 -67.52% | 🟢 -87.38% |
| Local Yield | 🟢 -27.48% | 🟢 -34.92% | 🟢 -29.36% | 🟢 -30.79% | 🟢 -22.15% | 🟢 -37.22% | 🟢 -84.32% |
| Await child | +8.87% | +6.91% | 🔴 +17.14% | -1.18% | 🟢 -29.37% | 🔴 +12.82% | 🔴 +11.56% |

**Scheduling was the most consistent strength.** Batch spawn saved 44.62%–95.78% of CPU cost and cross-thread coroutine submission saved 59.38%–80.54%.

**Three builds missed the 10% target for immediately completing child awaits.** x86 GCC, macOS and Windows cost more than Boost in all nine rounds. Both Sunxi Linux builds met the target. Android was 29.37% below Boost and x86 Clang was 1.18% below (seven of nine rounds lower).

## 3. Timers and networking

| Area | Wins | Win rate | Won every round | Lost every round | Assessment |
| --- | ---: | ---: | ---: | ---: | --- |
| Tasks and coroutines | 36/42 | 85.7% | 35 | 6 | Consistent scheduling gains |
| Timer CPU | 37/42 | 88.1% | 29 | 1 | Check counts and timing error |
| TCP / UDP send | 17/28 | 60.7% | 3 | 2 | More wins, mixed rounds |
| TCP / UDP receive | 8/28 | 28.6% | 1 | 6 | First network priority |

### Timer CPU

| Workload | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 ms callback | -6.68% | -11.47% | -13.43% | 🟢 -48.93% | -11.65% | 🟢 -28.58% | 🟢 -32.21% |
| 5 ms callback | -8.60% | -3.99% | 🟢 -65.77% | 🟢 -55.78% | -12.02% | 🟢 -41.27% | 🔴 +10.13% |
| 10 ms callback | +1.31% | -1.25% | -11.00% | -9.68% | -12.12% | 🟢 -33.71% | -12.94% |
| 1 ms coroutine | -4.36% | -4.97% | 🟢 -42.66% | 🟢 -68.50% | -10.38% | 🟢 -40.58% | -9.46% |
| 5 ms coroutine | +2.31% | -2.18% | 🟢 -46.87% | 🟢 -61.50% | -10.09% | 🟢 -45.81% | 🔴 +11.76% |
| 10 ms coroutine | -1.70% | -0.70% | 🟢 -33.38% | +9.18% | -9.67% | 🟢 -44.96% | -9.00% |

Mean CPU cost was lower in 37 of 42 cases. P95 absolute error was smaller in 34.

**The x86 1 ms results are specific to this guest.** Over two 500 ms windows, base completed 990–1,063 callbacks and Boost completed 200–241. The table compares CPU usage over time. Different completion counts prevent an equal-work comparison. Both missed deadlines, as shown in the P95 table below.

### TCP / UDP across all platforms (historical loopback)

This historical baseline compares CPU cost across seven builds at 10 Mbps over loopback. See [two-host TCP and UDP receive](#two-host-tcp-and-udp-receive) for the latest receive measurements.

**Negative values mean base used less CPU than Boost.** In this table, 🟢 marks a reduction of at least 10% and 🔴 an increase of at least 10%.

| Workload | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP send · callback | +2.73% | 🔴 +25.23% | 🟢 -16.83% | 🟢 -38.77% | -1.42% | 🟢 -12.54% | 🟢 -21.61% |
| TCP send · coroutine | -6.63% | +0.86% | -8.14% | 🔴 +14.19% | +1.31% | 🔴 +15.98% | +9.13% |
| TCP receive · callback | 🔴 +13.53% | +5.16% | 🔴 +15.79% | +4.13% | +0.38% | -8.10% | +4.48% |
| TCP receive · coroutine | +0.60% | +0.70% | 🔴 +93.92% | 🟢 -22.98% | -0.91% | +7.67% | 🔴 +24.74% |
| UDP send · callback | +1.67% | -5.13% | +6.94% | -8.53% | -2.97% | 🟢 -25.09% | +1.35% |
| UDP send · coroutine | -4.06% | -7.48% | 🟢 -26.28% | -5.04% | -1.53% | -8.83% | +9.51% |
| UDP receive · callback | +0.58% | +3.90% | 🔴 +40.95% | 🔴 +12.37% | +1.76% | 🟢 -21.33% | 🔴 +12.61% |
| UDP receive · coroutine | -3.68% | +2.76% | -1.14% | -0.50% | +0.44% | 🟢 -42.53% | 🔴 +13.42% |

Send cost less on average in 17 of 28 cases. Only three cost less in every round. Sunxi Clang callback TCP send was 25.23% higher, with higher costs in all three rounds.

**Receive cost more than Boost in 20 of 28 cases.** On x86 GCC, coroutine TCP receive cost 93.92% more, about 0.96% versus 0.49% of one core over just three rounds. Windows cost 24.74% more, with higher costs in seven of nine rounds.

CPU cost at a fixed traffic rate does not establish peak throughput.

## 4. Ratings and optimization priorities

| Capability | Rating | Wins | Win rate |
| --- | --- | ---: | ---: |
| Local and cross-thread Post | ⭐⭐⭐⭐⭐ | 13/14 | 92.9% |
| Cross-thread coroutine | ⭐⭐⭐⭐⭐ | 7/7 | 100% |
| Batch spawn | ⭐⭐⭐⭐⭐ | 7/7 | 100% |
| Local Yield | ⭐⭐⭐⭐⭐ | 7/7 | 100% |
| Await child | ⭐⭐ | 2/7 | 28.6% |
| Timer CPU | ⭐⭐⭐⭐ | 37/42 | 88.1% |
| TCP / UDP send | ⭐⭐⭐ | 17/28 | 60.7% |
| TCP / UDP receive | ⭐⭐ | 8/28 | 28.6% |

Stars summarize CPU win rates across builds. Below 25% earns one star. Rates of at least 25%, 50%, 75% and 90% earn two through five stars respectively. Each case counts equally. Ratings do not measure the size or statistical significance of a difference.

### Recommended next steps

| Priority | Area | Targets | Goal and validation |
| --- | --- | --- | --- |
| P0 | Child awaits | x86 GCC, macOS, Windows | Aim for a gap below 10% over nine paired rounds and parity or better on x86. Measure frame allocation and recycling, handoff and result delivery separately. Retest `Task<void>` and batch spawn. |
| P0 | Coroutine TCP receive | x86 GCC, Windows | Aim for a gap below 10%. Extend x86 GCC to nine rounds and sample longer on Windows. Hold received bytes constant and compare CPU per MiB, wakeups and read counts for callbacks and coroutines. |
| P1 | Callback UDP receive | x86 GCC, Windows | Reduce CPU per packet. Keep packet size and rate fixed and check packets per read, loss and reordering. |
| P1 | Yield | Windows, Sunxi GCC | Eliminate the overhead relative to FIFO. Measure posting, dequeue and resumption separately. |
| P1 | 1 ms timers | x86 GCC, x86 Clang | Check completion counts under low load. Report CPU per firing and P95 error together. |

Change one factor at a time and rerun all seven builds across the five platforms. Check child awaits, batch spawn, Yield and network costs on the other targets. Retain the original rounds and extend short runs when the direction varies.

## 5. Chained resumption versus FIFO

**Keep `kBaseChained` as the default.** Chained resumption cost less than `kCorralFifo` in 53 of 77 cases in the same binaries. It won all 63 child-await rounds, saving 14.84%–55.73% on average across builds.

| Build | Chained wins vs FIFO | Below FIFO every round |
| --- | ---: | ---: |
| Sunxi GCC | 7/11 | 3 |
| Sunxi Clang | 9/11 | 5 |
| x86 GCC | 10/11 | 4 |
| x86 Clang | 6/11 | 4 |
| Android | 8/11 | 4 |
| macOS | 6/11 | 5 |
| Windows | 7/11 | 2 |

### Awaiting an immediately completing child

Windows uses cycles per operation. Other systems use CPU ns per operation. This workload repeatedly awaits an integer result without suspending for I/O. On x86 GCC, `Task<void>` keeps the regular await path.

| Build | Rounds | Chained | Boost | FIFO | vs Boost | vs FIFO |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Sunxi GCC | 9 | 290.52 | 266.85 | 556.95 | +8.87% | 🟢 -47.84% |
| Sunxi Clang | 9 | 333.97 | 312.37 | 634.78 | +6.91% | 🟢 -47.39% |
| x86 GCC | 9 | 11.38 | 9.71 | 19.05 | 🔴 +17.14% | 🟢 -40.27% |
| x86 Clang | 9 | 9.93 | 10.05 | 22.44 | -1.18% | 🟢 -55.73% |
| Android | 9 | 140.45 | 198.84 | 294.46 | 🟢 -29.37% | 🟢 -52.30% |
| macOS | 9 | 22.16 | 19.64 | 26.30 | 🔴 +12.82% | -15.72% |
| Windows | 9 | 70.66 | 63.34 | 82.97 | 🔴 +11.56% | -14.84% |

Neither batch spawn nor child awaits collect timer errors. The shared recorder skips the unused error buffer for these two workloads so its capacity does not change coroutine frame placement with the sample duration. All builds use this rule for both base and Boost.

### CPU cost of chained resumption relative to FIFO

This table uses `kCorralFifo` as the denominator for `kBaseChained`. Each run creates the executor in the requested mode and checks the binding marker after completion. Callback workloads omit the FIFO comparison.

| Workload | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Local Yield | +4.34% | -3.10% | -0.11% | +1.84% | -5.32% | +4.99% | +5.73% |
| Cross-thread coroutine | -4.78% | -4.47% | -3.99% | -10.81% | -9.45% | -2.41% | -0.20% |
| Batch spawn | -10.40% | -5.69% | -10.60% | -16.67% | -11.60% | -2.55% | -1.77% |
| Await child | 🟢 -47.84% | 🟢 -47.39% | 🟢 -40.27% | 🟢 -55.73% | 🟢 -52.30% | -15.72% | -14.84% |
| 1 ms coroutine | -2.95% | +1.44% | -5.40% | 🟢 -41.21% | +1.62% | -5.77% | -5.26% |
| 5 ms coroutine | +1.53% | -2.02% | -0.84% | -0.57% | +0.85% | 🔴 +16.70% | +1.80% |
| 10 ms coroutine | +4.18% | -0.17% | 🟢 -29.73% | +1.28% | +0.88% | 🟢 -22.77% | -1.74% |
| TCP send · coroutine | -3.02% | -8.10% | -7.39% | -6.86% | -0.11% | +5.92% | +3.25% |
| TCP receive · coroutine | +1.31% | -0.30% | -2.69% | 🔴 +20.65% | -0.84% | 🔴 +10.01% | +3.96% |
| UDP send · coroutine | -2.12% | +0.93% | 🟢 -21.63% | +6.20% | -0.77% | +1.65% | -2.81% |
| UDP receive · coroutine | -0.49% | -2.56% | +4.23% | 🔴 +19.67% | -0.80% | -15.67% | -8.85% |

**Yield depends on the reference.** Mean cost was below Boost on every build. Against FIFO, chained Yield cost more in every round on Windows and Sunxi GCC, averaging 5.73% and 4.34% more respectively.

Chained resumption can avoid queue operations for an immediately completing child. Eligible builds allow one direct handoff. Yield still posts to the next event loop turn. Timer and network costs also include waiting, wakeups and socket operations, so the gains for ready children do not transfer directly to these cases.

## 6. Timer P95 absolute error

Each cell shows **base chained / Boost** in µs. Lower is better. Within each round, sort the absolute differences from scheduled deadlines and take the value at one-based rank ⌈0.95 × sample count⌉. Average these P95 values across rounds. Timer errors are separate from CPU counts.

| Workload | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 ms callback | 186.3 / 214.0 | 165.0 / 225.5 | 31946.5 / 1112420.8 | 24967.5 / 1137420.7 | 55.9 / 66.2 | 480.5 / 311.7 | 435.7 / 13943.1 |
| 5 ms callback | 175.3 / 209.2 | 204.5 / 208.2 | 25308.4 / 85172.9 | 23367.3 / 70633.8 | 214.8 / 224.5 | 1201.9 / 1149.9 | 933.7 / 13460.9 |
| 10 ms callback | 213.5 / 229.0 | 194.8 / 214.4 | 24091.3 / 24588.8 | 21373.8 / 22350.8 | 214.5 / 228.3 | 2155.2 / 2194.9 | 482.9 / 14255.6 |
| 1 ms coroutine | 179.6 / 194.8 | 195.2 / 182.2 | 22544.8 / 1057022.3 | 25329.7 / 1071644.0 | 58.1 / 66.0 | 284.6 / 467.2 | 412.5 / 14069.9 |
| 5 ms coroutine | 223.9 / 218.7 | 207.3 / 237.3 | 32883.5 / 73172.1 | 23429.3 / 100703.8 | 245.7 / 180.6 | 1180.8 / 1278.4 | 763.6 / 11916.8 |
| 10 ms coroutine | 230.5 / 233.5 | 211.8 / 287.1 | 24537.4 / 21150.9 | 22148.6 / 20819.2 | 241.3 / 224.9 | 2116.6 / 2183.5 | 574.4 / 11140.1 |

## 7. Compiler selection and test conditions

**Compiler choice** · Comparing absolute base costs, Clang beat GCC on 14/20 x86 cases and 8/20 Sunxi cases. Fresh standalone native Linux x86-64 builds prefer `clang++` when available and otherwise use CMake’s default compiler. Explicit selections, existing builds, parent projects and cross toolchains retain control. GCC and Clang share the same C++20 and standard library checks. A failed check does not trigger a compiler switch. GCC used less CPU for x86 Yield, cross-thread coroutine submission and batch spawn.

Percentages use unrounded means and the formula `(chained mean / reference mean − 1) × 100%`. The CSV lists the round count and paired wins for each case.

- 1353 valid measurements. Each case runs three rounds with a rotating starting position. Nine rounds include six additional rounds for child awaits on all builds, batch spawn on x86 GCC, Yield and coroutine TCP receive on macOS and Windows, coroutine TCP send on macOS, and the 5 ms coroutine timer, callback TCP receive and coroutine UDP receive on Windows. Short timer and network runs are sensitive to scheduling. All valid outliers are retained.
- Task workloads use a 300 ms warmup and two 400 ms windows. Timers and networking use a 500 ms warmup and two 500 ms windows. Pool both windows before normalizing by operations or wall time, then weight rounds equally. Windows uses cycles/op and million cycles/s. Other systems use CPU ns/op and percent of one core. Compare absolute values only within the same units.
- Loopback traffic targets 10 Mbps at 60 fps. Each peer must process 3,125,000 bytes. The combined rate over both sample windows must be between 9.7 and 10.3 Mbps. Observed rates ranged from 9.765 to 10.282 Mbps. There were 2 retries for out-of-range traffic.
- Sunxi Linux uses the OpenWrt 23.05.5 musl sysroot, libstdc++ and static linking for Cortex-A7 hard-float with GCC 12.3 or Clang 19.1.7. Linux x86-64 uses an 8-vCPU KVM guest with GCC 14.3 and static libstdc++ or Clang 19.1.7 and libc++. Zig 0.14.1 supplies Clang. The standard libraries differ on x86, so the measurements cannot isolate the compiler effect.
- Sunxi Android uses NDK r27d, armeabi-v7a and API 31. macOS uses Apple Clang 16 on arm64. Windows uses MSVC x64 with `/O2 /Ob2`. Other builds use `-O3`. Only workloads with Boost equivalents are included. See [shared workloads](../benchmarks/io_compare/workload.h) and [coroutine cases](../benchmarks/io_compare/coroutine_extra.h).
- Extract the archive and run `python compute.py` to validate records and rebuild `comparison.csv`. The IDs `linux` and `sunidle` denote Sunxi Linux GCC and Clang. The IDs `gcc` and `clang` denote the two x86 Linux builds. The CSV includes absolute costs, ratios, rounds and paired win counts.
