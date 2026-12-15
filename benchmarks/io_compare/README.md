# I/O CPU comparison

This optional benchmark compares the public base, Boost.Asio, and standalone
Asio APIs. It does not modify library implementations or replace native coroutine
awaiters with callback adapters. The independent native socket peer is outside
the measured process.

## Build

Configure Release, C++20, and the same compiler, architecture, optimization, and
runtime linkage for all four targets:

```sh
cmake -S base -B build-io-compare \
  -DCMAKE_BUILD_TYPE=Release \
  -DBASE_BUILD_TESTS=OFF -DBASE_BUILD_EXAMPLES=OFF \
  -DBASE_BUILD_BENCHMARKS=ON -DBASE_BUILD_IO_COMPARE=ON \
  -DBASE_ENABLE_COROUTINES=ON \
  -DBASE_FORCE_TIMERFD=ON \
  -DBASE_IO_COMPARE_BOOST_INCLUDE_DIR=/path/to/boost-release \
  -DBASE_IO_COMPARE_ASIO_INCLUDE_DIR=/path/to/asio/include
cmake --build build-io-compare --config Release --target \
  base_io_compare boost_io_compare asio_io_compare io_compare_peer
```

Headers are external inputs. Record their tags, resolved commits, and hashes.
For the December 2026 comparison, use Boost 1.93.0 (Boost.Asio 1.40.0) and
standalone Asio 1.38.2. These are separately pinned releases, not an identical
Asio version packaged in two ways. The benchmark
does not download or update them as a side effect of an ordinary base build.

Linux and Android comparisons require timerfd on both sides. The Boost target
explicitly defines `BOOST_ASIO_HAS_TIMERFD=1`, including on musl and Bionic;
configure base with `BASE_FORCE_TIMERFD=ON` as above so a newer kernel does not
select epoll_pwait2 instead. Confirm actual timerfd descriptors in both running
timer workloads, and record the CMake cache and compiler/linker commands. Windows and macOS use
their native timer mechanisms; timerfd does not exist on those platforms.
When evaluating IPO/LTO, enable it for both libraries and run coroutine
cancellation tests in that exact build before collecting timings. The payload
library intentionally keeps IPO disabled for both adapters.

## Run

For Linux comparisons, report **Linux ARM32** and **Linux x86-64** separately.
Cross-compile for the ARM device and run the native x86-64 build on the Linux
build host. Compare each against its own local Boost and historical binaries.
Keep the workload, timing and default Executor mode identical across the two
Linux runs. Do not pool their timings.

The base benchmarks default to `kBaseChained` when built with coroutine
support. The runner passes `--resume-mode=base_chained` to base and checks
the reported mode. Use `--resume-mode=corral_fifo` to measure the native
queue in a separate output directory. The peer, Boost and standalone Asio
do not receive this option. Rebuild the base adapters before using this
runner with older binaries.

TCP and UDP require two machines on a real IPv4 network. Build the three
adapters for the target and `io_compare_peer` for the other machine from
the same checkout. Supply the IPs of the interfaces that carry the traffic.
The SSH host may use a separate management address. Use a trusted test LAN
with UDP 41301/41302 and ephemeral TCP ports reachable in both directions.
Never use two interfaces on the same host, port forwarding, or a loopback
alias. Run just one comparison at a time.

```sh
# Native target, POSIX traffic generator with non-interactive SSH access.
python3 base/benchmarks/io_compare/run.py \
  --bin build-io-compare/benchmarks/io_compare \
  --target-ip 192.168.1.20 --peer-ip 192.168.1.21 \
  --peer-ssh bench@192.168.1.21 --peer-bin /opt/bench/io_compare_peer \
  --out results --platform linux

# ADB target, traffic generator on the development host.
python3 base/benchmarks/io_compare/run.py \
  --adb adb --serial DEVICE --bin /data/local/tmp/bench \
  --target-ip 192.168.1.22 --peer-ip 192.168.1.20 \
  --peer-bin ./build-io-compare/benchmarks/io_compare/io_compare_peer \
  --out results-smoke --platform android --smoke
```

With Visual Studio, append `Release` to `--bin`. For an ADB target, push the three
adapters first. The peer runs on the host unless `--peer-ssh` selects another
machine. To reverse the roles, use `--target-ssh user@host` with a POSIX
target directory in `--bin`, a local `--peer-bin` and no `--peer-ssh`.
Use `--boost-single` with the additional `boost_single_io` build target for
the published `io_context(1)` comparison. Filtered CPU-only runs such as
`--filter timer` need no peer.
For direct execution append `port local_ipv4 remote_ipv4` to the six case
arguments. Start the receiver first with port 0, read its printed `LISTEN`
port, then start the sender with that port and the IPs reversed.
Both binaries require distinct non-loopback addresses. Rebuild both ends
when upgrading from the earlier loopback fixture. Keep historical data
separate, and use the same interface pair and peer for all libraries.

`--out` remains on the host. A fresh output
directory is required. The runner checks both process exit codes, complete
sample counts, byte totals, and measured traffic. A failed run is not a result.

### UDP receive experiments

Use separate output directories and add `--filter udp_receive` to the two-host
command above. The default workload sends each frame as a burst of up to
1,200-byte datagrams. The experiments keep the payload rate at 10 Mbps and
the frame rate at 60 fps.

| Option | Applies to | Effect |
| --- | --- | --- |
| `--udp-small-packets` | Peer | Use at most 256 bytes per datagram, raising the rate from 1,080 to 4,920 packets/s. |
| `--udp-paced` | Peer | Spread groups of three datagrams across the frame interval. |
| `--udp-batch=1` | base | Limit each receive slot to 1,472 bytes and read one packet at a time. |
| `--udp-batch=16` | base | Use the same slot size with up to 16 datagrams per native receive. Fail if native batching is unavailable. |

For a batch comparison, run the two batch settings with identical peer flags
and compare CPU time per **delivered packet**. Keep these runs separate from
the default 65,535-byte receive configuration. The Asio adapters retain their
usual single-packet reads. For sender sensitivity, repeat the same profile
with a second peer and compare both absolute CPU cost and the gap to Boost.
The runner records the profile and rejects a change when resuming a run.
When invoking binaries directly, append the batch option to `base_io_compare`
and the packet size and pacing options to `io_compare_peer` only.

## Measurement contract

- Three passes, rotating library order for each case; cases are shuffled with a
  fixed seed. Each run warms up for 2 seconds and records ten 2-second windows:
  30 CPU samples and 60 measured seconds per applicable configuration.
- Both adapters create timers and sockets only when the selected case needs
  them. In particular, a pure Post test must not initialize an unrelated Asio
  I/O reactor by eagerly constructing unused timers or sockets.
- CPU is target-process user plus kernel time. One logical CPU fully occupied
  means 100%; a producer plus a worker can exceed 100%. Peer CPU is excluded.
  CPU time per operation and throughput accompany continuous Post results.
- Windows also records process cycles. CPU time accounting is quantized; zero
  CPU time in a short window is not proof of zero CPU work. Cycles are not
  converted to time using a guessed processor frequency.
- Each timer firing records signed deadline error in microseconds, separately
  from the window CPU samples. Timers reuse one timer object and advance absolute
  deadlines by 1/5/10 ms, including catch-up after a late wakeup. Delayed Post
  schedules the next relative delay after completing the preceding callback.
- Before measuring, the base adapter validates that its clock and steady_clock
  share a monotonic epoch on the selected toolchain. It then converts absolute
  deadlines directly, avoiding two additional clock reads per base wait. The
  benchmark must not call SyncClock; a mismatched epoch fails the run.
- Direct delayed Post is available only in base (`PostDelayedTask` and
  `WaitFor`). Asio has no corresponding direct delayed-post API in these cases;
  its timer is measured in the timer case, not relabelled as delayed Post.
- Internal callback Post is a self-post chain; internal coroutine Post awaits
  Yield/post. External callback Post has one producer and one worker. External
  coroutine submission uses Spawn/co_spawn to start a root coroutine. Batches
  of 4096 submissions share one completion semaphore per batch. The producer's
  CPU is included. Timing is sampled every 256 internal operations or 4096
  external operations to limit measurement overhead.
  The worker's completion state lives in a separate cache-line-aligned allocation
  created before timing (128 bytes on Apple ARM, 64 bytes elsewhere). Keeping it
  on the producer's stack or using half of an Apple ARM cache line can introduce false
  sharing whose cost changes with compiler stack layout. Rebuild every compared
  revision with this same fixture; keep earlier stack-state results separate.
- Network uses two hosts and 10,000,000 application payload bits/s, 60
  frames/s, repeating frame sizes of 20,833, 20,833, and 20,834 bytes. UDP splits frames
  into datagrams of at most 1200 bytes; the 16-byte verification header is
  included in that budget. UDP uses the same source/destination ports, 41301
  and 41302, across libraries to reduce flow-dependent scheduling differences.
  TCP uses ephemeral ports and an ordered byte stream, not assumed read/frame
  boundaries. TCP full-frame async writes and arbitrary reads are checked.
- A sender has one outstanding send and uses its library timer to pace frames.
  For receive tests, the native peer paces frames. Both request 1 MiB kernel
  send/receive buffers and TCP_NODELAY. UDP destination metadata, GSO/GRO, and
  explicit send batching are disabled. Full payload generation/checking is
  shared by all adapters, so results include identical application work.
  The byte-generation and verification loops are compiled into one shared
  static benchmark library with IPO disabled. This prevents differences in
  coroutine inlining from turning the common validation workload into a
  misleading socket-cost difference. Rebuild all adapters and both base
  revisions when changing this measurement implementation; do not mix the
  older inline-verifier network samples with these results.
- The last network second is a completion margin, outside the measured windows.
  Every packet/byte is validated; loss, duplicates, reordering, truncation, early
  EOF, or incomplete sends fail the run. Each complete formal measurement must
  average 9.9–10.1 Mbps. Individual windows outside 9.5–10.5 Mbps are retained
  and reported as pacing deviations, not removed from the CPU distribution.
  The report shows actual frame/byte rates and window rate ranges.
- On Windows/Linux/Android, the target loop uses the second allowed logical CPU
  and the peer/producer uses the first. If only one CPU is allowed, both use it.
  macOS uses its normal scheduler; no hard affinity is claimed. No system timer
  resolution, power plan, governor, or network steering settings are changed.

The results characterize these APIs and workloads on these hosts, not physical
NIC throughput or whole-system interrupt CPU. A 30-window p99 is descriptive,
not a statistically precise estimate of rare CPU spikes. Timing-error p99 uses
individual timer firings and therefore has a different sample population.

The optional `boost_single_io` target uses `io_context(1)`, matching the single
thread that runs each context in this benchmark. `boost_io_compare` retains the
default constructor. Compare both configurations: the concurrency hint can
change same-thread scheduling substantially, while external producers still
need synchronized publication. Do not describe a comparison against only the
default constructor as a comparison against the fastest Boost configuration.
Both targets retain identical timerfd definitions, payload work, and I/O APIs.

Raw `results.jsonl`, per-process logs, executable hashes, and completion markers
are retained for auditing. Do not pool callbacks with coroutines, send with
receive, or different periods into one percentile distribution.

## Additional coroutine APIs

`base_coroutine_extra` and `boost_coroutine_extra` are separate executables so
adding these cases does not change the compiled I/O workload. Build them with
the same Release configuration and run either executable as follows:

```sh
base_coroutine_extra spawn_internal coroutine 1 3 1000 1000
base_coroutine_extra await_task coroutine 1 3 1000 1000
```

The last four arguments are period (unused by these cases), sample count,
sample duration in milliseconds, and warmup duration in milliseconds. Replace
the executable name with `boost_coroutine_extra` for the matching workload.
`boost_single_extra` provides the same cases with `io_context(1)`.

- `spawn_internal` creates children on the event-loop thread in batches of
  1024. The final child posts the next batch, bounding synchronous recursion.
  It compares Base Spawn with Boost co_spawn, including completion handling.
- `await_task` repeatedly awaits a child that immediately returns a supplied
  `uint64_t`; the accumulated values are checked. It measures nested
  Task/awaitable completion, not socket readiness, Yield, or cancellation.

Report CPU time per operation and completed operations per second. These
microbenchmarks have different semantics from I/O waits; a result for immediate
child completion must not be generalized to every coroutine API.

## Report

Place each complete run under `results/<platform>-formal`. Pass each build
ID to `run.py --platform` and list the same IDs when generating a report.
The historical four-platform default remains available for archived runs.

```sh
python3 base/benchmarks/io_compare/report.py \
  --root results \
  --platforms windows sunxi-gcc sunxi-clang x86-gcc x86-clang android macos \
  --output comparison.md \
  --summary-output summary.json
```

The generator checks 180 runs per build, their three repetitions, complete sample
counts, timer-event counts, peer byte totals, and mean network traffic before
writing the report. The JSON summary includes each round's mean as well as the
pooled window quantiles. `--observations` can insert a reviewed interpretation
file before the detailed tables. The generator rejects mixed loopback and
two-host records or a change of endpoints within a build.

Use `run.py --resume` only with the same benchmark binaries and configuration.
Previously recorded runs are retained; a resume must not be used to discard
unfavorable samples. The December comparison also preserves a frozen compiled
source archive because the live worktree changed while sampling was in progress.
