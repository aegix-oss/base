# base vs. Boost.Asio performance

[简体中文](boost-asio-comparison.zh-CN.md) · [Project README](../README.md) · [Benchmark guide](../benchmarks/io_compare/README.md)

2026-12-14 · Baseline commit `3ae8c1a` · Staged Git tree `132af5694e0f` · Boost 1.93.0 (Boost.Asio 1.40.0)

## Overall strengths and weaknesses

**Android coroutines show the largest gains from the staged changes.** Awaiting an immediately completing child costs 25.0% less than before and batch launches cost 20.2% less. Immediate child completion remains the largest gap to Boost on all four platforms. The staged build costs less than Boost on average in 58 of 80 workloads and in all three rounds for 48 of them.

| Workload | Strengths relative to Boost | Gaps and limitations |
| --- | --- | --- |
| Submission | Cross-thread callback Post costs 53.3%–85.3% less and coroutine submission costs 57.3%–79.4% less | Same-thread callback Post costs 3.0% more on Android |
| Coroutine scheduling | Same-thread coroutine Post costs 20.3%–83.0% less and batch launch costs 67.5%–95.3% less | Awaiting an immediately completing child costs 32.6%–112.3% more |
| Timers | Of 24 workloads, 22 have a lower mean cost | Linux 5 ms and 10 ms coroutine timers cost 1.0% and 1.2% more, respectively. Both have smaller P95 errors |
| TCP | Windows coroutine send costs 6.7% less and Linux callback send costs 10.6% less | Both change rank across rounds. Across 9 rounds on Windows, callback and coroutine receive cost 19.8% and 22.1% more |
| UDP | macOS costs 28.4%–38.7% less across all four workloads, with lower costs in every round | Across 9 rounds on Linux, callback and coroutine receive cost 6.5% and 8.7% more |

We reran 20 comparable workloads on each of four platforms. Each workload ran three times per implementation, rotating the baseline, staged build, and Boost. The main tables use only this fresh matrix. Six additional rounds cover Linux UDP receive, Windows TCP receive, and the Android 5 ms coroutine timer. A separate test compares positive delays between the two base builds.

**Negative values mean lower cost for the staged build.** Each change is `(staged mean / reference mean − 1) × 100%`. The reference is Boost unless the table specifies the baseline (`3ae8c1a`). Different units and workloads have no combined score.

## Impact of the staged changes

- On Android ARMv7 and macOS arm64, Corral still queues work in FIFO order. It skips a second call to `runSoon()` when the executor is already draining the queue and marks queue growth as unlikely. Android also fixes the order of loading the executor pointer and reusing a coroutine frame slot. The Android build includes both changes, so their individual contributions cannot be isolated.
- On Linux ARM32 GCC, single-packet `recvfrom` without ancillary data updates the first packet slot directly. Batch receive and ancillary data parsing retain their previous paths.
- Windows enables neither optimization. For both `base_io_compare` and `base_coroutine_extra`, the SHA-256 of the Windows `.text` section matched across the two base builds. The TCP and timer implementations did not change directly. Differences on unchanged paths help gauge variability and cannot establish a patch effect.

### Absolute costs for coroutines and callback Post

Values are cycles/op on Windows and ns/op elsewhere. The last column counts rounds in which the staged build cost less than the baseline and less than Boost, respectively.

| Platform and workload | Before | Staged | Boost | vs. before | vs. Boost | Lower than before · Boost |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Windows · Await child | 122.3 | 122.7 | 62.7 | +0.3% | +95.6% | 1/3 · 0/3 |
| Linux · Await child | 565.9 | 565.8 | 266.5 | -0.01% | +112.3% | 1/3 · 0/3 |
| macOS · Await child | 27.0 | 26.2 | 19.7 | -3.0% | +32.6% | 3/3 · 0/3 |
| Android · Await child | 449.3 | 337.0 | 198.9 | -25.0% | +69.5% | 3/3 · 0/3 |
| macOS · Batch coroutine launch | 84.9 | 80.9 | 248.9 | -4.7% | -67.5% | 3/3 · 3/3 |
| Android · Batch coroutine launch | 1561.7 | 1246.2 | 26323.0 | -20.2% | -95.3% | 3/3 · 3/3 |
| macOS · Same-thread coroutine Post | 39.8 | 38.1 | 59.3 | -4.3% | -35.7% | 2/3 · 3/3 |
| Android · Same-thread coroutine Post | 696.2 | 674.6 | 846.6 | -3.1% | -20.3% | 3/3 · 3/3 |
| macOS · Cross-thread callback Post | 41.6 | 41.6 | 283.9 | +0.1% | -85.3% | 2/3 · 3/3 |
| Android · Cross-thread callback Post | 496.8 | 491.8 | 1599.2 | -1.0% | -69.2% | 2/3 · 3/3 |

Awaiting a child saves about 112 ns per call on Android and 0.8 ns on macOS. Both beat the baseline in all three rounds and still cost more than Boost. Cross-thread callback Post changed by −1.0% on Android and +0.1% on macOS. The previous increase on both platforms did not recur in this sample. Percentages use unrounded values.

## Tasks and coroutines

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| Same-thread callback Post | -94.2% | -2.9% | -9.1% | +3.0% |
| Same-thread coroutine Post | -83.0% | -24.2% | -35.7% | -20.3% |
| Cross-thread callback Post | -83.9% | -53.3% | -85.3% | -69.2% |
| Cross-thread coroutine submission | -79.4% | -57.3% | -79.4% | -68.2% |
| Batch coroutine launch | -86.0% | -72.9% | -67.5% | -95.3% |
| Await an immediately completing child | +95.6% | +112.3% | +32.6% | +69.5% |

Callback Post compares the void-returning `Executor::Post` with `net::post`. Same-thread coroutine Post compares `Yield()` with `post(use_awaitable)`. Cross-thread coroutine submission launches root coroutines with `Spawn` and `co_spawn` and includes producer CPU. Batch launches use 1,024 children per batch.

The immediate child test measures a nested call that returns an integer. Socket receivers await I/O completion directly on both sides, without an extra `Yield()` per packet. Boost's `use_awaitable` resumes the coroutine through a completion handler. It is separate from `yield_context`.

## Timers

Both implementations reuse a timer and advance absolute deadlines. During the 1 ms coroutine timer test on Linux and Android, we checked `/proc/<pid>/fd` for the baseline, staged build, and Boost. All six processes had a `timerfd`. Windows and macOS use native timers.

### CPU cost

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| 1 ms callback | -53.9% | -10.3% | -40.3% | -16.6% |
| 5 ms callback | -32.1% | -17.8% | -43.3% | -10.0% |
| 10 ms callback | -4.6% | -4.2% | -38.8% | -10.7% |
| 1 ms coroutine | -46.9% | -0.1% | -38.7% | -13.1% |
| 5 ms coroutine | -32.5% | +1.0% | -40.6% | -3.5% |
| 10 ms coroutine | -35.4% | +1.2% | -40.8% | -11.6% |

### P95 absolute deadline error

Each cell shows **staged / Boost** in microseconds. Lower is better. For each round, we sorted the absolute differences between firing times and deadlines and took item ⌈0.95 × sample count⌉, counting from one. The table averages the three round P95s. CPU and accuracy use the same runs.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| 1 ms callback | 994 / 1030 | 176 / 215 | 227 / 231 | 57 / 65 |
| 5 ms callback | 997 / 1077 | 180 / 280 | 1078 / 1069 | 237 / 253 |
| 10 ms callback | 1021 / 983 | 197 / 222 | 2041 / 2036 | 215 / 229 |
| 1 ms coroutine | 987 / 3044 | 207 / 207 | 230 / 231 | 59 / 76 |
| 5 ms coroutine | 981 / 1011 | 206 / 223 | 1101 / 1106 | 226 / 245 |
| 10 ms coroutine | 998 / 1033 | 218 / 233 | 2036 / 2038 | 219 / 232 |

For the Windows 1 ms coroutine timer, Boost's three P95s were about 1067, 989, and 7076 µs. The last round raised the mean. Windows 10 ms callback cost rose 42.6% over the baseline despite identical machine code. Both observations need longer runs to establish repeatability.

The Android 5 ms coroutine timer cost 6.5% more than the baseline in the matrix and 0.4% less in six extra rounds. Across all nine rounds, the baseline, staged build, and Boost used 1.513%, 1.542%, and 1.660% of one core. Their mean P95s were 224, 220, and 225 µs. The staged build cost 1.9% more than the baseline and beat it in only 3/9 rounds. It cost less than Boost in all nine rounds, averaging 7.1% less.

### Positive delays

Each cell shows **baseline / staged** in million cycles/s on Windows and percent of one CPU core elsewhere. Each completion schedules the next relative delay. Boost.Asio has no direct equivalent to delayed Post in this benchmark. The timer comparison above covers `steady_timer`.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| 1 ms `PostDelayedTask` | 20.082 / 18.956 | 6.907 / 6.761 | 0.879 / 0.873 | 5.704 / 5.723 |
| 5 ms `PostDelayedTask` | 11.514 / 11.299 | 2.770 / 2.650 | 0.204 / 0.204 | 1.458 / 1.477 |
| 10 ms `PostDelayedTask` | 6.451 / 7.216 | 1.607 / 1.593 | 0.135 / 0.116 | 0.750 / 0.760 |
| 1 ms `WaitFor` | 22.954 / 23.554 | 7.388 / 7.511 | 0.930 / 0.910 | 5.906 / 5.780 |
| 5 ms `WaitFor` | 12.547 / 11.914 | 2.839 / 2.936 | 0.288 / 0.258 | 1.492 / 1.495 |
| 10 ms `WaitFor` | 7.258 / 7.664 | 1.706 / 1.732 | 0.163 / 0.160 | 0.785 / 0.774 |

## TCP and UDP

A separate peer process exchanges 10 Mbps of application payload at 60 fps over IPv4 loopback. UDP datagrams carry at most 1,200 bytes. Cost covers only the target process, normalized by elapsed time. Both sides use the same payload generation and validation code. Send results include timer-based pacing.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| TCP send · callback | -2.6% | -10.6% | +2.1% | -0.3% |
| TCP send · coroutine | -6.7% | +4.8% | -0.1% | +1.9% |
| TCP receive · callback | +31.8% | -3.2% | +3.2% | +0.4% |
| TCP receive · coroutine | +15.2% | -4.9% | +3.2% | +0.1% |
| UDP send · callback | +7.5% | -4.2% | -34.7% | +0.3% |
| UDP send · coroutine | -8.9% | -4.4% | -38.7% | -2.3% |
| UDP receive · callback | +7.2% | +5.2% | -28.7% | -2.0% |
| UDP receive · coroutine | -0.3% | +11.4% | -28.4% | +0.8% |

All eight Android network means are within 2.3% of Boost. Windows UDP coroutine send cost less than Boost in every round and callback receive cost more in every round. Linux TCP coroutine send cost less than Boost in only one round.

### Absolute costs for selected network workloads

Values are million cycles/s on Windows and percent of one CPU core elsewhere. The last column follows the same convention as the coroutine table.

| Platform and workload | Before | Staged | Boost | vs. before | vs. Boost | Lower than before · Boost |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Linux · UDP receive · callback | 6.700 | 6.590 | 6.265 | -1.6% | +5.2% | 1/3 · 0/3 |
| Linux · UDP receive · coroutine | 7.183 | 7.330 | 6.581 | +2.0% | +11.4% | 1/3 · 0/3 |
| Linux · TCP send · coroutine | 4.154 | 4.225 | 4.032 | +1.7% | +4.8% | 1/3 · 1/3 |
| Linux · TCP receive · coroutine | 3.263 | 2.878 | 3.025 | -11.8% | -4.9% | 3/3 · 2/3 |
| Windows · TCP receive · callback | 7.201 | 7.215 | 5.472 | +0.2% | +31.8% | 2/3 · 0/3 |
| Windows · TCP receive · coroutine | 6.956 | 7.576 | 6.577 | +8.9% | +15.2% | 0/3 · 0/3 |
| Windows · UDP send · coroutine | 55.745 | 48.422 | 53.175 | -13.1% | -8.9% | 3/3 · 3/3 |
| Windows · UDP receive · callback | 21.485 | 21.122 | 19.700 | -1.7% | +7.2% | 2/3 · 0/3 |
| Windows · UDP receive · coroutine | 20.226 | 18.773 | 18.822 | -7.2% | -0.3% | 2/3 · 2/3 |
| Android · UDP receive · callback | 9.577 | 9.366 | 9.557 | -2.2% | -2.0% | 2/3 · 2/3 |
| Android · UDP receive · coroutine | 10.116 | 9.864 | 9.782 | -2.5% | +0.8% | 3/3 · 2/3 |

### Additional Linux UDP and Windows TCP receive runs

The extra runs use the same binaries, traffic, and sampling windows, with all six permutations of the three implementations. Totals give equal weight to each of the three matrix rounds and six extra rounds. Units are percent of one CPU core on Linux and million cycles/s on Windows.

| Platform and receive mode | Sample | Before | Staged | Boost | vs. before | vs. Boost | Lower than before · Boost |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Linux UDP callback | 6 extra | 6.652 | 6.691 | 6.248 | +0.6% | +7.1% | 3/6 · 0/6 |
| Linux UDP callback | 9 total | 6.668 | 6.657 | 6.254 | -0.2% | +6.5% | 4/9 · 0/9 |
| Linux UDP coroutine | 6 extra | 7.270 | 7.008 | 6.529 | -3.6% | +7.3% | 5/6 · 1/6 |
| Linux UDP coroutine | 9 total | 7.241 | 7.115 | 6.546 | -1.7% | +8.7% | 6/9 · 1/9 |
| Windows TCP callback | 6 extra | 6.164 | 5.911 | 5.210 | -4.1% | +13.4% | 5/6 · 0/6 |
| Windows TCP callback | 9 total | 6.510 | 6.346 | 5.298 | -2.5% | +19.8% | 7/9 · 0/9 |
| Windows TCP coroutine | 6 extra | 6.406 | 6.833 | 5.408 | +6.7% | +26.3% | 1/6 · 0/6 |
| Windows TCP coroutine | 9 total | 6.590 | 7.081 | 5.798 | +7.5% | +22.1% | 1/9 · 0/9 |

Linux UDP callback receive cost just 0.2% less than the baseline and was lower in only 4 of 9 rounds. This does not establish a repeatable gain. Coroutine receive went from 2.0% higher in the matrix to 1.7% lower overall, beating the baseline in 6/9 rounds. Callback and coroutine receive cost more than Boost in 9/9 and 8/9 rounds, respectively. Windows TCP cost more than Boost in all nine rounds for both receive modes. The gap was also present in the baseline.

## Recommended optimization priorities

| Priority | Workload and evidence | Next step |
| --- | --- | --- |
| **P0** | Immediate child completion cost more than Boost in all 12 comparisons, with the largest gaps on Linux and Windows | Measure frame allocation and release, executor queueing, parent resumption, and cancellation checks separately. Test both immediate return and real suspension, including FIFO order, cancellation, and reentrancy |
| **P1** | Windows TCP callback and coroutine receive each cost more than Boost in all 9 rounds | Compare bytes per read, IOCP completions per frame, and time from completion to callback or coroutine resumption. Sample more connections for longer |
| **P1** | Linux ARM32 UDP receive | Measure system calls, readiness events, metadata updates, and coroutine resumption per packet. Test the single-packet, batch, and ancillary data paths separately |
| **P2** | Android same-thread callback Post and 5 ms coroutine timer, plus Linux 5/10 ms coroutine timers | Extend sampling and track scheduling jitter alongside CPU and deadline error. Repeat Windows UDP callback receive with longer runs as well |

Continue rotating the baseline, candidate, and Boost. Retain changes with repeatable savings while tracking cross-thread Post, batch launches, timer accuracy, and coroutine cancellation.

## Setup and reproduction

| Platform | Build and target |
| --- | --- |
| Windows | x64, MSVC 19.44, `/O2 /Ob2` |
| Linux | ARM32, OpenWrt 23.05.5, GCC 12.3, musl, `-O3` |
| macOS | arm64, Apple Clang 16, `-O3` |
| Android | Allwinner H616, NDK r27d, Clang 18, `armeabi-v7a`, API 31, `-O3` |

- All builds use C++20 Release with LTO off. Boost uses `boost_single_io` and `boost_single_extra` with one thread running `io_context(1)`. Linux and Android use `BASE_FORCE_TIMERFD=ON` and `BOOST_ASIO_HAS_TIMERFD=1`. Measurements on these two systems cover only ARM32.
- The matrix rotates baseline/staged/Boost, staged/Boost/baseline, then Boost/baseline/staged. Tasks and coroutines warm up for 400 ms and run two 600 ms windows. Timers, positive delays, and networking warm up for one second and run two one-second windows. We sum both windows, normalize by operation count or elapsed time, then weight each round equally. These runs are shorter than the guide's defaults. Small gaps and reversals need longer runs.
- Windows cycle counts depend on frequency and scheduling and cannot be converted directly to CPU utilization. Network runs check byte counts, payloads, and UDP sequences and require a run average of 9.9–10.1 Mbps. The ranges below cover all three implementations in the main matrix, with 72 runs and all 144 windows retained per platform.

| Platform | Mbps per run | fps per run | Mbps per window | Samples outside 9.5–10.5 Mbps |
| --- | ---: | ---: | ---: | ---: |
| Windows | 9.989–10.004 | 59.933–60.024 | 9.980–10.008 | 0 |
| Linux | 9.938–10.029 | 59.974–60.068 | 9.872–10.077 | 0 |
| macOS | 9.976–10.027 | 59.856–60.162 | 9.886–10.107 | 0 |
| Android | 9.976–10.007 | 59.858–60.013 | 9.953–10.013 | 0 |

See the [build and run guide](../benchmarks/io_compare/README.md), [shared workload](../benchmarks/io_compare/workload.h), and [additional coroutine cases](../benchmarks/io_compare/coroutine_extra.h).

## Appendix · Staged cost relative to the baseline

The reference here is commit `3ae8c1a`. These values use the same full matrix as the main tables. Positive values mean higher cost.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| Same-thread callback Post | +2.2% | -0.2% | +0.3% | -1.0% |
| Same-thread coroutine Post | +1.1% | +0.3% | -4.3% | -3.1% |
| Cross-thread callback Post | +0.8% | -0.5% | +0.1% | -1.0% |
| Cross-thread coroutine submission | +1.3% | +1.0% | -6.2% | -17.6% |
| Batch coroutine launch | -0.3% | -0.2% | -4.7% | -20.2% |
| Await an immediately completing child | +0.3% | -0.01% | -3.0% | -25.0% |
| 1 ms callback | -0.6% | +1.5% | -0.9% | -0.03% |
| 5 ms callback | +6.9% | -2.8% | -3.2% | +2.5% |
| 10 ms callback | +42.6% | +3.2% | +0.6% | +0.6% |
| 1 ms coroutine | -0.03% | +3.4% | -0.7% | -2.1% |
| 5 ms coroutine | -8.3% | +2.5% | -3.9% | +6.5% |
| 10 ms coroutine | -3.3% | -1.6% | -2.5% | -2.3% |
| TCP send · callback | +3.8% | -6.6% | -3.9% | +0.5% |
| TCP send · coroutine | +3.4% | +1.7% | -12.0% | +0.5% |
| TCP receive · callback | +0.2% | -1.3% | -2.1% | -3.8% |
| TCP receive · coroutine | +8.9% | -11.8% | -6.3% | -1.6% |
| UDP send · callback | +0.1% | -4.2% | +7.7% | +0.9% |
| UDP send · coroutine | -13.1% | -8.8% | -1.2% | -0.5% |
| UDP receive · callback | -1.7% | -1.6% | -2.8% | -2.2% |
| UDP receive · coroutine | -7.2% | +2.0% | +2.1% | -2.5% |
