# base vs. Boost.Asio performance

[简体中文](boost-asio-comparison.zh-CN.md) · [Project README](../README.md) · [Benchmark guide](../benchmarks/io_compare/README.md)

2026-12-14 · Windows, Linux, macOS, Android · Boost 1.93.0 (Boost.Asio 1.40.0)

## Overall strengths and weaknesses

**Cross-thread submission, batch coroutine launches, and timer CPU cost favor base. Awaiting a child that completes immediately is its largest weakness.** Network results vary by platform and direction. Linux UDP receive consistently cost more across repeated runs.

| Workload | Strengths of base | Weaknesses and limitations |
| --- | --- | --- |
| Task submission | Across all four platforms, cross-thread callback submission cost 52.6%–92.7% less and cross-thread coroutine submission cost 57.9%–86.2% less | Same-thread callback Post cost only 2.2% less on Linux and 2.4% more on Android |
| Coroutine scheduling | Same-thread coroutine Post cost 18.7%–83.0% less and batch launches cost 65.9%–94.1% less | Awaiting a child that completed immediately cost 37.3%–125.6% more across all four platforms |
| Timers | Mean CPU cost was lower than Boost in all 24 comparisons in the summary tables | Some P95 errors were larger. Android 5 ms callback and coroutine errors were higher by 72 µs and 65 µs respectively |
| TCP | Callback sends cost 20.4% less on Linux and 29.7% less on macOS | Windows receive cost 12.2%–12.5% more. Coroutine send results reversed between short and extended runs on some platforms |
| UDP | Sends and receives cost 29.6%–39.9% less on macOS. Both Windows receive means were within 1% of Boost | Receive cost 4.3%–5.1% more on Linux and 2.1%–2.2% more on Android. Windows coroutine send cost 11.8% more in a short run |

## Recommended optimization priorities

These priorities weigh the size of each gap, consistency across platforms, and the number of rounds. For short runs and older builds, confirm the result on the current version before changing code.

| Priority | Workload and evidence | Recommended next step |
| --- | --- | --- |
| **P0** | Awaiting an immediately completing child showed the largest gap on every platform, with 125.6% higher cost on Android and 112.1% on Linux | Measure frame allocation and recycling, resume queueing, and cancellation checks separately. Test both immediate completion and actual suspension while preserving cancellation and reentrancy guarantees |
| **P1** | Linux UDP receive cost more in 8/10 callback rounds and 9/10 coroutine rounds | Profile the shared receive path first. Count system calls per packet and measure event dispatch and metadata handling, then isolate coroutine resumption |
| **P1** | Windows TCP callback receive cost 12.2% more, TCP coroutine receive 12.5% more, and UDP coroutine send 11.8% more. The last two have only two rounds each | Extend the sampling windows and rotate execution order. If the gaps persist, measure the cost from IOCP completion to callback invocation or coroutine resumption separately |
| **P2** | Linux TCP coroutine receive cost 8.2% more in a build from before the final ARM tuning | Compare callbacks and coroutines on the latest ARM32 build and record variation across connections to check whether the gap persists |
| **P2** | Android 5 ms timer accuracy and UDP receive cost | Measure timer CPU and P95 error under the same load. Separate payload verification from library processing in UDP profiles while keeping validation identical on both sides |

**Suggested acceptance criteria.** Alternate the original build, the candidate, and Boost with the same compiler settings. Keep changes that repeatedly reduce the target cost while preserving existing gains. Recheck Post, batch launches, timer accuracy, and coroutine cancellation. Maintain 10 Mbps at 60 fps for network tests and verify that both libraries use `timerfd` on Linux and Android.

## Reading the tables

Each relative change is `(base mean / Boost mean − 1) × 100%`. **Negative values mean lower cost for base.** For example, Linux coroutine UDP receive used 6.781% of one CPU for base and 6.454% for Boost. The difference is 0.327 percentage points, or +5.1% relative to Boost. Different workloads and units make a single overall score misleading.

This report combines the four-platform suite (series 024) with targeted network retests (series 025). Commit `f7f5a5f` contains the optimizations and `3cc0c2d` contains the benchmark programs. The later series covered selected cases. A full run on the latest commit is still outstanding.

| Marker | Source | Rounds |
| --- | --- | --- |
| None | 024 full suite | 3–4 for tasks and coroutines, 2–3 for timers and sockets |
| ¹ | 024 extended runs | 3–4. Linux coroutine TCP receive used a build from before the final ARM tuning |
| ² | 025 network retests | 9–20 equally weighted rounds with the same send or receive implementation |

Where multiple series exist, the tables favor targeted retests, followed by extended runs. Each comparison uses the Boost control from the same series. Small samples and differences close to zero do not establish a consistent advantage.

## Tasks and coroutines

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| Same-thread Post, callback | -93.7% | -2.2% | -7.7% | +2.4% |
| Same-thread Post, coroutine | -83.0% | -24.1% | -34.0% | -18.7% |
| Cross-thread Post, callback | -92.7% | -52.6% | -81.3% | -68.6% |
| Cross-thread coroutine submission | -86.2% | -57.9% | -78.2% | -61.6% |
| Batch coroutine launch | -85.7% | -74.2% | -65.9% | -94.1% |
| Await an immediately completing child | +90.7% | +112.1% | +37.3% | +125.6% |

Callback Post compares the fire-and-forget APIs `Executor::Post` and `net::post`. Same-thread coroutine Post compares `Yield()` with `post(use_awaitable)`. Cross-thread coroutine submission starts a root coroutine with `Spawn` or `co_spawn` and includes the producer's CPU cost.

On Linux, awaiting a child that completed immediately cost 567.3 ns per operation in base and 267.4 ns in Boost. This test isolates much of the fixed cost of calling and resuming a coroutine. For TCP and UDP receive, both libraries await I/O completion directly without an extra `Yield()` per packet. Boost's `use_awaitable` resumes the coroutine through a completion handler independently of `yield_context`.

## Timers

Both libraries reuse a timer and advance its absolute deadline in 1, 5, or 10 ms increments. Runtime checks confirmed `timerfd` descriptors in both processes on Linux and Android. Windows and macOS use their native timer mechanisms.

### CPU cost

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| 1 ms callback | -34.4%¹ | -12.4% | -40.1% | -13.8% |
| 5 ms callback | -11.4%¹ | -8.3% | -48.3% | -11.0% |
| 10 ms callback | -2.3% | -7.0%¹ | -46.5% | -12.6% |
| 1 ms coroutine | -45.1%¹ | -9.7% | -37.4% | -8.8% |
| 5 ms coroutine | -26.7%¹ | -2.6% | -24.3%¹ | -9.8% |
| 10 ms coroutine | -6.5% | -1.8% | -36.7%¹ | -16.2% |

### P95 absolute deadline error

Each cell shows **base / Boost** in microseconds. Lower is better. The metric is the 95th percentile of the absolute difference between the actual firing time and the requested deadline. Each cell uses the same runs as the corresponding CPU result above.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| 1 ms callback | 988 / 933¹ | 176 / 168 | 226 / 224 | 55 / 67 |
| 5 ms callback | 971 / 931¹ | 188 / 219 | 1111 / 1108 | 300 / 228 |
| 10 ms callback | 4924 / 6876 | 200 / 229¹ | 2043 / 2039 | 213 / 223 |
| 1 ms coroutine | 984 / 926¹ | 187 / 234 | 227 / 222 | 58 / 65 |
| 5 ms coroutine | 980 / 933¹ | 220 / 225 | 1194 / 1095¹ | 290 / 225 |
| 10 ms coroutine | 6573 / 6766 | 216 / 246 | 2054 / 2039¹ | 217 / 258 |

For the Android 5 ms callback timer, base used 11.0% less CPU and had 72 µs more P95 error. The Windows 5 ms callback results changed from 2813 / 10108 µs in the short run to 971 / 931 µs in the extended run. Deadline-sensitive applications should verify accuracy under load on their target devices.

Separate tests covered positive delays of 1, 5, and 10 ms for `PostDelayedTask` and `WaitFor`. Boost.Asio has no directly equivalent delayed-post API in this suite. The comparison counts `steady_timer` only in the timer cases.

## TCP and UDP

An independent peer process exchanged 10 Mbps of application payload at 60 frames per second over IPv4 loopback. UDP datagrams carried at most 1200 bytes. The benchmark measured only the target process and normalized cost by elapsed time so TCP segmentation could not change the denominator.

| Workload | Windows | Linux | macOS | Android |
| --- | ---: | ---: | ---: | ---: |
| TCP send, callback | +1.8% | -20.4% | -29.7% | +0.4%¹ |
| TCP send, coroutine | -16.0%¹ | +1.6%² | -11.0%¹ | -0.2%¹ |
| TCP receive, callback | +12.2%¹ | -6.9% | -0.9% | -0.6% |
| TCP receive, coroutine | +12.5% | +8.2%¹ | -3.0%¹ | -0.8% |
| UDP send, callback | -0.8% | -1.8% | -37.6% | +0.4% |
| UDP send, coroutine | +11.8% | -0.6% | -39.9% | -2.4% |
| UDP receive, callback | +0.8%² | +4.3%² | -29.6% | +2.2%² |
| UDP receive, coroutine | -0.5%² | +5.1%² | -29.7% | +2.1%² |

Coroutine TCP send changed from +14.9% to −16.0% on Windows and from +15.8% to −11.0% on macOS between the short and extended runs. These reversals illustrate substantial variation across connections. Windows coroutine TCP receive and UDP send each have only two short rounds and need further verification.

### Absolute costs from network retests

Linux and Android report percent of one CPU. Windows reports millions of cycles per second. The last column counts paired rounds in which base cost less. Absolute values are comparable within each row.

| Platform and workload | Rounds | base | Boost | Change | Rounds with lower base cost |
| --- | ---: | ---: | ---: | ---: | ---: |
| Linux TCP send, coroutine | 9 | 4.262 | 4.196 | +1.6% | 4/9 |
| Linux UDP receive, callback | 10 | 6.591 | 6.319 | +4.3% | 2/10 |
| Linux UDP receive, coroutine | 10 | 6.781 | 6.454 | +5.1% | 1/10 |
| Windows UDP receive, callback | 12 | 28.506 | 28.293 | +0.8% | 7/12 |
| Windows UDP receive, coroutine | 12 | 28.411 | 28.551 | -0.5% | 5/12 |
| Android UDP receive, callback | 20 | 9.678 | 9.471 | +2.2% | 8/20 |
| Android UDP receive, coroutine | 20 | 9.792 | 9.588 | +2.1% | 4/20 |

The Windows coroutine UDP receive mean was 0.5% lower for base, but base cost less in only 5 of 12 rounds. On Linux, base cost more in 9 of 10 rounds for the same workload. The Linux result is the more consistent gap to investigate.

## Test setup and reproduction

| Platform | Target and toolchain |
| --- | --- |
| Windows | x64, MSVC 19.44, `/O2 /Ob2` |
| Linux | ARM32, OpenWrt 23.05.5, GCC 12.3, musl, `-O3` |
| macOS | Apple Clang 16, `-O3` |
| Android | Allwinner H616, NDK r27d, Clang 18, `armeabi-v7a`, API 31, `-O3` |

- Both libraries used C++20 Release builds with LTO disabled. Boost used one runner and `io_context(1)`. Linux and Android results cover ARM32 only. ARM64 performance remains unmeasured on these platforms.
- Saturated workloads report CPU nanoseconds per operation or cycles per operation on Windows. Timers and sockets report percent of one CPU or millions of cycles per second on Windows. Frequency and scheduling affect cycle counts, so the report makes no conversion to CPU percentages.
- Network tests rotated execution order, warmed up for one second, verified payloads and byte totals, and checked UDP sequence numbers. Runs outside 9.9–10.1 Mbps were retried. Each targeted round measured two to five one-second windows.
- See the [build and run guide](../benchmarks/io_compare/README.md), [shared workloads](../benchmarks/io_compare/workload.h), and [additional coroutine cases](../benchmarks/io_compare/coroutine_extra.h). To match the Boost setup, use `boost_single_io` and `boost_single_extra`. Set `BASE_FORCE_TIMERFD=ON` on Linux and Android. The general runner's default sampling durations differ from the series summarized here.
