# base vs. Boost.Asio performance

2026-12-15 · C++20 Release · base `kBaseChained` · Boost.Asio 1.93.0 `io_context(1)` · [简体中文](boost-asio-comparison.zh-CN.md)

[Summary](#summary) · [Priorities](#optimization-priorities) · [Tasks and coroutines](#tasks-and-coroutines) · [Timers](#timers) · [TCP and UDP](#tcp-and-udp) · [Chained vs. FIFO](#chained-resumption-and-fifo) · [Method](#setup-and-reproduction)

## Summary

**base used less CPU than Boost in 92/140 cases (65.7%).** It won every round in 76. Cross-thread submissions, batch spawn and Yield won all 28 comparisons. Android and macOS beat Boost in all nine rounds of immediate child awaits.

On two-host networks, base won **10/28** send and **12/28** receive cases. The longer Windows coroutine receive tests measured **-1.22%** for TCP and **-1.83%** for UDP.

Each column represents one platform and toolchain. Each case has one vote based on mean CPU cost. **Negative values favor base.** 🟢 indicates at least 10% lower cost and 🔴 at least 10% higher cost. The win rate counts cases and does not estimate application-wide savings.

### Results by platform

| Platform | Wins / cases | Losses | Win rate | Won every round | Lost every round |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sunxi Linux ARM32 · GCC | 11/20 | 9 | 55.0% | 9 | 3 |
| Sunxi Linux ARM32 · Clang | 14/20 | 6 | 70.0% | 11 | 3 |
| Linux x86-64 · GCC | 14/20 | 6 | 70.0% | 9 | 0 |
| Linux x86-64 · Clang | 16/20 | 4 | 80.0% | 14 | 0 |
| Sunxi Android · ARMv7 | 14/20 | 6 | 70.0% | 12 | 4 |
| macOS · arm64 | 17/20 | 3 | 85.0% | 16 | 0 |
| Windows · x64 | 6/20 | 14 | 30.0% | 5 | 5 |
| **Total** | 92/140 | 48 | 65.7% | 76 | 15 |

### Results by workload

| Workload | Wins / cases | Losses | Win rate | Won every round | Lost every round | Rating |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Post | 13/14 | 1 | 92.9% | 13 | 1 | ⭐⭐⭐⭐⭐ |
| Cross-thread coroutine | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Batch spawn | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Local Yield | 7/7 | 0 | 100.0% | 7 | 0 | ⭐⭐⭐⭐⭐ |
| Await child | 4/7 | 3 | 57.1% | 2 | 2 | ⭐⭐⭐ |
| Timers | 32/42 | 10 | 76.2% | 30 | 5 | ⭐⭐⭐⭐ |
| TCP send | 3/14 | 11 | 21.4% | 0 | 1 | ⭐ |
| TCP receive | 5/14 | 9 | 35.7% | 2 | 3 | ⭐⭐ |
| UDP send | 7/14 | 7 | 50.0% | 3 | 1 | ⭐⭐⭐ |
| UDP receive | 7/14 | 7 | 50.0% | 5 | 2 | ⭐⭐⭐ |

Ratings start at one star and gain a star at 25%, 50%, 75% and 90% wins. They measure neither effect size nor statistical significance.

The main tables cover 20 cases on each of seven configurations. Child awaits on all builds and batch spawn on Windows, Linux x86 GCC and both Sunxi Linux builds ran for nine rounds each. All other cases ran for three. Timer accuracy, follow-up experiments and FIFO comparisons are reported separately and carry no extra votes.

## Optimization priorities

| Priority | Focus | Test and target |
| --- | --- | --- |
| P0 | x86 Clang sends | UDP coroutine send averaged +20.82% against Windows and -17.10% against macOS. Repeat with both peers in alternating order. Target ≤ +5% with each peer. |
| P0 | x86 GCC UDP callback receive | Windows sent bursts at +2.60%, macOS at +16.62%. Compare CPU per packet and packets per wakeup. Keep batching opt-in. |
| P1 | macOS TCP send and Sunxi Clang receive | Coroutine costs were +36.19% and +10.30%. Profile validation and I/O separately. Repeat Sunxi UDP on a link with no packet loss. |
| P1 | Windows TCP callback receive | The six-round check measured +4.46%. Separate completion processing from read reissue. |
| P1 | Windows timers | Reduce wakeups while keeping P95 error below 1 ms at each interval. Recheck CPU and firing counts. |
| P1 | Windows UDP coroutine send | Windows measured +11.84% over three rounds. Repeat with longer windows. All four Android UDP means were within 5%. |
| P2 | Sunxi GCC batch spawn | Alternate frame sizes and measure CPU cost under both policies. Monitor the small variation in FIFO batch spawn. |
| P2 | Linux x86 Clang child awaits | Keep the current allocator. Check FIFO batch spawn alongside child awaits before enabling frame reuse. |
| P2 | Linux x86 GCC child awaits | Immediate child awaits matched Boost. Measure CPU cost with alternating frame sizes, deep nesting and cross-thread destruction. |
| P2 | Windows child awaits | Mean cost was 4.95% below Boost. Check both resume policies and batch spawn in the same executable after MSVC or linker changes. |
| P2 | Windows TCP / UDP coroutine receive | Both longer tests met the target. Keep the current paths and monitor the 5% limit over six rounds with the same peer. |

The main tables refresh child awaits and batch spawn for both Sunxi Linux builds. The other five builds generated unchanged coroutine headers. The I/O, timer, Post and Yield benchmark remained byte-identical on each Sunxi Linux build. See [additional two-host checks](#additional-two-host-checks) for the new data.

Change one factor at a time and alternate the reference build, candidate and Boost. Check child awaits and batch spawn under both resumption policies. Check timer CPU and P95 at each interval. Reject changes with repeatable regressions or insufficient paired measurements.

## Tasks and coroutines

base used less CPU than Boost in every round of **36/42 cases**.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Local Post | -1.82% | -6.22% | 🟢 -27.64% | 🟢 -28.45% | +4.95% | -7.12% | 🟢 -93.96% |
| Cross-thread Post | 🟢 -51.00% | 🟢 -51.14% | 🟢 -76.99% | 🟢 -79.93% | 🟢 -69.14% | 🟢 -78.45% | 🟢 -83.66% |
| Cross-thread coroutine | 🟢 -58.47% | 🟢 -63.37% | 🟢 -67.29% | 🟢 -68.15% | 🟢 -70.50% | 🟢 -79.47% | 🟢 -80.89% |
| Batch spawn | 🟢 -75.19% | 🟢 -75.49% | 🟢 -44.24% | 🟢 -48.81% | 🟢 -95.63% | 🟢 -68.10% | 🟢 -88.29% |
| Local Yield | 🟢 -24.41% | 🟢 -32.94% | 🟢 -25.94% | 🟢 -28.83% | 🟢 -24.98% | 🟢 -37.70% | 🟢 -84.27% |
| Await child | +4.25% | +3.62% | -0.03% | +2.57% | 🟢 -29.33% | 🟢 -33.47% | -4.95% |

Cross-thread Post reduced CPU cost by 51.00–83.66% and local Yield by 24.41–84.27%. Both Sunxi Linux builds were within 5% of Boost on child awaits.

- **Sunxi GCC** measured +4.25% across nine rounds and +4.19% in a separate six-round check. Non-void tasks reuse one free frame per size class across six classes, retaining up to 4,032 extra bytes of frame storage per thread.
- **Sunxi Clang** measured +3.62% across nine rounds and +3.59% in a separate six-round check. Non-void tasks reuse one free frame of the same size, retaining up to 2 KiB of extra frame storage per thread.

On Linux x86-64 GCC, non-void tasks can reuse a cached frame of the same size. This retains up to 2 KiB of extra raw storage per thread. Immediate child awaits beat Boost in 6/9 rounds. The separate six-round check averaged +0.12% relative to Boost. Across all 15 rounds, the difference was +0.03%, effectively a tie.

On Apple Silicon an immediate child may run inline for one step when the queue is empty. Windows x64 with MSVC ran an eligible value-returning child directly for one step when the queue was empty. It beat Boost in 8/9 rounds. All seven builds met the +10% target on average.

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

**22/56 cases** used less CPU on average, including 10 that won every round. All 56 cases used two hosts at 10 Mbps of application data and 60 frames/s. Each frame was sent in a burst, with UDP datagrams capped at 1,200 bytes.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| TCP send · callback | +7.37% | +0.25% | 🔴 +11.21% | -6.63% | -2.74% | 🔴 +55.36% | 🔴 +12.12% |
| TCP send · coroutine | +3.22% | 🟢 -16.76% | +0.91% | 🔴 +21.36% | +1.86% | +1.31% | +2.56% |
| TCP receive · callback | +1.21% | -0.24% | -4.60% | 🟢 -11.80% | 🔴 +16.12% | 🔴 +12.98% | +3.85% |
| TCP receive · coroutine | +9.16% | 🔴 +10.60% | +8.80% | -8.99% | +3.44% | -9.06% | +1.16% |
| UDP send · callback | -5.41% | +2.75% | +3.36% | 🟢 -12.09% | +0.94% | 🟢 -27.36% | +4.34% |
| UDP send · coroutine | +9.98% | -1.81% | -3.79% | +6.11% | 🟢 -13.87% | 🟢 -26.28% | +4.02% |
| UDP receive · callback | -8.44% | -5.48% | 🔴 +11.01% | +8.33% | 🔴 +29.56% | 🟢 -22.69% | +2.49% |
| UDP receive · coroutine | -2.37% | 🔴 +17.73% | 🔴 +21.15% | 🟢 -12.36% | -9.86% | 🟢 -13.65% | 🔴 +12.58% |

**22/56 cases had an absolute mean gap below 5%.** base won all rounds in 10, lost all rounds in 7 and split the rounds in the other 39. The network results are sensitive to the peer and the timing of frame bursts.

The largest CPU overhead in the main table was macOS TCP callback send (+55.36%). CPU ranged from 1.16%–2.67% of one core for base and 1.15%–1.36% for Boost. The Mac link required multiple retries. Confirm the gap on a stable link.

### Additional two-host checks

These CPU differences use Boost as the reference. Each row identifies the peer. Windows receive runs over six rounds used two 2 s windows. The x86 Clang runs used two 1 s windows. The rest used two 0.75 s windows, except for Sunxi TCP at 0.5 s. Dashes indicate no result with at least three valid pairs. These checks do not count towards the main table.

**Send**

| Target | Peer | Rounds | TCP callback | TCP coroutine | UDP callback | UDP coroutine |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| x86 Clang | macOS | 5 | — | 🟢 -24.75% | — | 🟢 -17.10% |
| Android | Windows | 3 | — | — | +2.48% | -0.40% |
| macOS | x86 GCC | 3 | +0.71% | 🔴 +36.19% | — | — |
| Windows | x86 GCC | 3 | -9.57% | +3.59% | -4.42% | 🔴 +11.84% |

**Receive**

| Target | Peer | Rounds | TCP callback | TCP coroutine | UDP callback | UDP coroutine |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| x86 GCC | Windows | 4 | — | — | +2.60% | — |
| x86 GCC | macOS | 4 | — | — | 🔴 +16.62% | — |
| Sunxi GCC | macOS | 3 | -0.10% | +2.43% | — | — |
| Sunxi Clang | macOS | 3 | -4.77% | 🔴 +10.30% | — | — |
| Android | Windows | 3 | — | — | -0.42% | +2.83% |
| macOS | x86 GCC | 3 | -1.02% | +3.18% | — | — |
| Windows | x86 GCC | 3 | — | — | 🟢 -32.16% | — |
| Windows | x86 GCC | 6 | +4.46% | +0.14% | — | -1.11% |

On macOS, both coroutine TCP senders completed 50.3 operations/MiB. CPU time was 21.42 ms/MiB for base and 15.73 for Boost. On Sunxi Clang, TCP coroutine receive used 81.92 vs 74.31 ms/MiB despite fewer completions (383.8 vs 408.1 per MiB). Completion counts alone do not explain these gaps.

Windows TCP callback receive used 8.64 vs 8.26 million cycles/MiB. Sunxi UDP reception suffered packet loss over Wi-Fi. Incomplete series are excluded. Results from different peers or time periods cannot establish a code improvement.

### Same-day retests of 31 cases

In the three-round table, **38/56** cases cost at most 5% more than Boost, including all wins. The earlier retests below covered 31 cases and met this limit in **21/31**. They use the last complete paired series per case, with 4–6 rounds of 2 × 0.75–2 seconds. Each cell shows mean CPU change and the round count. A dash means no retest. These series are separate from the main totals.

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
|---|---:|---:|---:|---:|---:|---:|---:|
| TCP send · callback | -1.81% (4) | — | 🟢 -17.78% (5) | — | — | -7.70% (5) | +2.76% (5) |
| TCP send · coroutine | — | — | — | **+9.06% (5)** | — | **🔴 +19.93% (5)** | -2.90% (5) |
| TCP receive · callback | — | **+8.33% (5)** | — | — | +2.30% (5) | -2.30% (5) | +2.80% (6) |
| TCP receive · coroutine | +4.74% (4) | +1.47% (5) | -9.89% (5) | — | — | **🔴 +26.52% (5)** | -4.37% (5) |
| UDP send · callback | — | — | — | **+6.24% (6)** | — | — | 🟢 -23.49% (6) |
| UDP send · coroutine | +3.48% (4) | — | — | **🔴 +20.63% (5)** | — | — | **+7.31% (6)** |
| UDP receive · callback | — | **+5.18% (5)** | **🔴 +12.08% (5)** | +3.84% (5) | -0.13% (6) | — | **+5.92% (5)** |
| UDP receive · coroutine | — | +4.71% (5) | +4.87% (5) | 🟢 -12.35% (5) | +4.45% (6) | — | -1.83% (6) |

Bold entries exceed +5%. The next table breaks down Windows TCP callback receive and UDP coroutine receive. One passing series cannot establish a sustained improvement.

The 31-case series predates on-demand write notifications. Use the 11-round results below for x86 Clang UDP sends. For macOS TCP, both coroutine modes exceeded +5% in the retest despite meeting the limit in the main table.

### Linux x86 Clang UDP sends with on-demand write notifications

After binding, epoll watches for write readiness only while a send is blocked. The change is limited to Linux x86-64 Clang builds with RTTI. GCC keeps write notifications enabled. The peer ran on Windows. Each round has equal weight in the pooled means. These rounds are separate from the main table.

| CPU vs Boost | 6 rounds × 2 × 1 s | 5 rounds × 2 × 1.25 s | All 11 rounds | Rounds won |
| --- | ---: | ---: | ---: | ---: |
| UDP send · callback | -22.96% | -17.28% | 🟢 -20.17% | 7/11 |
| UDP send · coroutine | +32.75% | +7.93% | 🔴 +20.82% | 3/11 |

Both callback series used less CPU on average. Neither coroutine series met the +5% target.

### Windows receive follow-up

Each case ran for six rounds of 2 × 2 seconds with a Linux x86 GCC sender. CPU is measured in million cycles/s. The receive target allows up to 5% higher mean cost than Boost and is evaluated here.

| Scenario | base | Boost | vs. Boost | Wins | 5% target |
| --- | ---: | ---: | ---: | ---: | ---: |
| TCP receive · coroutine | 8.97 | 9.08 | -1.22% | 3/6 | Met |
| UDP receive · coroutine | 50.68 | 51.63 | -1.83% | 3/6 | Met |
| TCP receive · callback | 14.40 | 14.01 | +2.80% | 3/6 | Met |

UDP coroutine receive won 3/6 rounds. Repeat at different times to check variability. TCP callback receive won three of six rounds and met the 5% target on average.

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

This section compares two base policies. **Negative values favor the default `kBaseChained` over `kCorralFifo`.** **49/77 cases** used less CPU on average, including 25 that won every round.

**Keep chained resumption as the default.** It won 21/21 cross-thread coroutine, batch spawn and child-await comparisons combined. It won only 12/28 coroutine network cases. Validate network-heavy applications with their own traffic.

### Awaiting an immediately completing child

| Build | Unit | Chained | FIFO | Boost | Chained vs. FIFO | Chained vs. Boost |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Sunxi GCC | ns/op | 278.04 | 546.99 | 266.71 | 🟢 -49.17% | +4.25% |
| Sunxi Clang | ns/op | 320.06 | 612.71 | 308.88 | 🟢 -47.76% | +3.62% |
| x86 GCC | ns/op | 10.30 | 18.41 | 10.30 | 🟢 -44.08% | -0.03% |
| x86 Clang | ns/op | 10.76 | 24.88 | 10.49 | 🟢 -56.74% | +2.57% |
| Android | ns/op | 140.46 | 295.79 | 198.76 | 🟢 -52.51% | 🟢 -29.33% |
| macOS | ns/op | 13.21 | 27.23 | 19.85 | 🟢 -51.49% | 🟢 -33.47% |
| Windows | cycles/op | 59.85 | 79.65 | 62.96 | 🟢 -24.86% | -4.95% |

Chained resumption won all 63 paired child-await rounds, reducing mean cost by 24.86–56.74% across builds. An immediately completing child can avoid queueing. Yield still waits for the next loop turn, and timers and sockets also pay for wakeups and I/O.

### CPU change from FIFO to chained resumption

| Scenario | Sunxi GCC | Sunxi Clang | x86 GCC | x86 Clang | Android | macOS | Windows |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Cross-thread coroutine | -4.20% | -4.51% | -5.54% | 🟢 -10.12% | -8.94% | -2.60% | -0.64% |
| Batch spawn | -9.47% | -5.49% | 🟢 -12.25% | 🟢 -19.20% | 🟢 -11.51% | -5.26% | -0.84% |
| Local Yield | +4.31% | -2.92% | +0.32% | -1.55% | -1.86% | +4.29% | +6.49% |
| Await child | 🟢 -49.17% | 🟢 -47.76% | 🟢 -44.08% | 🟢 -56.74% | 🟢 -52.51% | 🟢 -51.49% | 🟢 -24.86% |
| 1 ms coroutine | -0.69% | -0.71% | -9.50% | 🟢 -30.05% | +5.55% | -0.30% | -1.07% |
| 5 ms coroutine | -0.95% | -8.15% | 🔴 +48.59% | +3.76% | -2.16% | 🔴 +33.83% | 🔴 +10.34% |
| 10 ms coroutine | 🟢 -11.45% | +3.37% | 🔴 +20.67% | -1.31% | -2.83% | +0.71% | -0.39% |
| TCP send · coroutine | 🔴 +25.05% | 🟢 -13.68% | 🟢 -10.70% | 🔴 +13.24% | +0.57% | -1.54% | +4.59% |
| TCP receive · coroutine | +4.90% | +8.04% | 🟢 -16.42% | 🟢 -19.93% | +0.02% | 🔴 +18.64% | -4.87% |
| UDP send · coroutine | 🔴 +21.19% | -3.38% | -5.60% | -1.30% | -8.39% | +9.93% | +7.58% |
| UDP receive · coroutine | -1.43% | +3.24% | 🔴 +32.72% | 🟢 -20.18% | +4.63% | 🔴 +14.37% | +5.98% |
| Chained wins | 7/11 | 8/11 | 7/11 | 9/11 | 7/11 | 5/11 | 6/11 |

| Workload | Wins / cases | Losses | Win rate | Won every round | Lost every round |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tasks and coroutines | 24/28 | 4 | 85.7% | 21 | 3 |
| Timers | 13/21 | 8 | 61.9% | 1 | 1 |
| TCP and UDP | 12/28 | 16 | 42.9% | 3 | 3 |
| Total | 49/77 | 28 | 63.6% | 25 | 7 |

## Setup and reproduction

The 2026-12-15 results use the working tree based on `fcc9188`. Sunxi Linux GCC, Sunxi Linux Clang and Linux x86 GCC child awaits and batch spawn used nine interleaved rounds with Boost and FIFO. Each six-round follow-up used two 550 ms windows per round and carries no extra votes. Other cells retain same-day measurements. The 31-case network retest preceded the on-demand write notifications. The base and Boost adapters and the peer used the same benchmark sources.

### Compiler choice

Counts below show where the Clang build of base used less CPU than the GCC build on the same device. They use absolute costs, with all cases in each group as the denominator.

| Linux platform | Tasks and coroutines | Timers | TCP and UDP | Total |
| --- | ---: | ---: | ---: | ---: |
| Sunxi ARM32 | 1/6 | 5/6 | 3/8 | 9/20 |
| x86-64 | 1/6 | 4/6 | 4/8 | 9/20 |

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

- The main suite includes 1,269 valid measurements including FIFO. Implementations rotated in order. Both windows were pooled before normalization and each round received equal weight. Percentage changes use unrounded means in `(base mean / reference mean − 1) × 100%`.
- Tasks used a 300 ms warm-up and 2 × 400 ms samples, measured in CPU ns/op including producer CPU for cross-thread submissions. Timers and network tests used a 500 ms warm-up and 2 × 500 ms samples, measured as a percentage of one core. Windows used cycles/op and million cycles/s respectively. Absolute costs in different units are not comparable.
- Network costs cover only the target process, including payload generation or verification. The endpoints check the full byte stream or UDP sequence, allowing a final second for completion. Short runs required 3,125,000 bytes and 9.7–10.3 Mbps over both windows, with 9.733–10.297 Mbps observed. Long Windows runs required 6,875,000 bytes and 9.9–10.1 Mbps.
- Incomplete and off-rate runs were repeated. CPU variation in valid runs was retained. Results describe successful delivery at fixed load. They cannot establish peak throughput, packet loss rates or system interrupt costs. UDP uses application dispatch time with kernel receive timestamps disabled by default.

With the listed peers, 420 of 551 network attempts passed validation, including FIFO. macOS completed 60/160, Sunxi GCC 60/82 and Sunxi Clang 60/69. The other four builds completed 60/60 each. Off-rate traffic, timeouts and payload errors all trigger retries, so these ratios do not measure packet loss.

[Two-host instructions](../benchmarks/io_compare/README.md#run) · [UDP options](../benchmarks/io_compare/README.md#udp-receive-experiments) · [Shared workload](../benchmarks/io_compare/workload.h) · [Coroutine cases](../benchmarks/io_compare/coroutine_extra.h)
