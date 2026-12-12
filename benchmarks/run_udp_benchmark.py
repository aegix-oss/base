"""Alternate UDP modes; retain raw, verified packet measurements as JSONL.

Example: python run_udp_benchmark.py path/to/base_udp_socket_benchmark
         --modes callback coroutine quiche --output udp-cpu.jsonl
Run on an otherwise idle host. Do not run modes concurrently.
"""

import argparse
import json
import statistics
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable")
    parser.add_argument("--baseline", help="Optional previous binary for interleaved A/B runs")
    parser.add_argument("--lto", help="Optional uniformly LTO-built binary, interleaved with the others")
    parser.add_argument("--modes", nargs="+", default=["callback", "coroutine"])
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument("--packets", type=int, default=500000)
    parser.add_argument("--payload", type=int, default=1200)
    parser.add_argument("--window", type=int, help="In-flight window for the aligned socket benchmark")
    parser.add_argument("--family", type=int, choices=[4, 6], help="Address family for the aligned benchmark")
    parser.add_argument("--port", type=int, help="Fixed local port for aligned runs; keeps the RPS flow hash comparable")
    parser.add_argument("--output", default="udp-cpu.jsonl")
    args = parser.parse_args()
    rows = []
    window_args = [] if args.window is None else [str(args.window)]
    if args.family is not None:
        window_args = [str(args.window or 16), str(args.family)]
    if args.port is not None:
        if not 1 <= args.port <= 65535:
            parser.error("--port must be in 1..65535")
        window_args = [str(args.window or 16), str(args.family or 4), str(args.port)]
    cases = []
    for mode in args.modes:
        if args.baseline and mode not in ("quiche", "rquic", "rquic-batch", "msquic", "msquic-batch"):
            cases.append((mode, args.baseline, "before"))
        cases.append((mode, args.executable, "after" if args.baseline else "current"))
        if args.lto:
            cases.append((mode, args.lto, "lto"))
    # One untimed warmup per mode, before the alternating measured rounds.
    for mode, executable, version in cases:
        subprocess.run([executable, mode, "10000", str(args.payload)] + window_args,
                       check=True, capture_output=True, text=True, timeout=60,
                       stdin=subprocess.DEVNULL)
    with open(args.output, "w", encoding="utf-8") as output:
        for round_number in range(args.rounds):
            order = cases if round_number % 2 == 0 else cases[::-1]
            for mode, executable, version in order:
                result = subprocess.run(
                    [executable, mode, str(args.packets), str(args.payload)] + window_args,
                    check=True, capture_output=True, text=True, timeout=180,
                    stdin=subprocess.DEVNULL)
                try:
                    row = json.loads(result.stdout)
                except json.JSONDecodeError as error:
                    raise RuntimeError(
                        f"{version}/{mode}: invalid benchmark output: "
                        f"{result.stdout!r}; stderr={result.stderr!r}") from error
                assert row["packets"] == args.packets
                assert row["mode"] == mode
                if args.port is not None:
                    assert row.get("local_port") == args.port, "binary did not use the fixed port"
                row["round"] = round_number
                row["version"] = version
                rows.append(row)
                output.write(json.dumps(row) + "\n")
                output.flush()
    for mode, executable, version in cases:
        selected = [row for row in rows if row["mode"] == mode and row["version"] == version]
        print(json.dumps({"mode": mode, "version": version, "rounds": len(selected),
                          "median_cpu_us_per_packet": statistics.median(
                              row["cpu_us_per_packet"] for row in selected),
                          "median_pps": statistics.median(
                              row["pps"] for row in selected),
                          "median_p99_us": statistics.median(
                              row["p99_us"] for row in selected)}), flush=True)


if __name__ == "__main__":
    main()
