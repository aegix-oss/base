"""Alternate equal-work callback/coroutine TCP runs on an otherwise idle host."""

import argparse
import json
import statistics
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable")
    parser.add_argument("--blocks", type=int, default=100000)
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument("--sizes", type=int, nargs="+", default=[1200, 16384])
    parser.add_argument("--output", default="tcp-cpu.jsonl")
    parser.add_argument("--paired", action="store_true", help="Alternate APIs on the exact same connection/flow")
    args = parser.parse_args()
    cases = [(mode, size) for size in args.sizes for mode in ("callback", "coroutine")]
    rows = []
    with open(args.output, "w", encoding="utf-8") as output:
        if args.paired:
            for size in args.sizes:
                result = subprocess.run(
                    [args.executable, "paired", str(args.blocks), str(size), str(args.rounds)],
                    check=True, capture_output=True, text=True, timeout=600,
                    stdin=subprocess.DEVNULL)
                group = [json.loads(line) for line in result.stdout.splitlines() if line.strip()]
                assert len(group) == 2 * args.rounds
                for row in group:
                    assert row["blocks"] == args.blocks and row["block_bytes"] == size
                    assert row["paired"] and row["mode"] in ("callback", "coroutine")
                    assert 0 <= row["round"] < args.rounds
                    rows.append(row)
                    output.write(json.dumps(row) + "\n")
                output.flush()
        for round_number in range(0 if args.paired else args.rounds):
            for mode, size in (cases if round_number % 2 == 0 else cases[::-1]):
                result = subprocess.run(
                    [args.executable, mode, str(args.blocks), str(size)],
                    check=True, capture_output=True, text=True, timeout=180,
                    stdin=subprocess.DEVNULL)
                row = json.loads(result.stdout)
                assert row["mode"] == mode and row["blocks"] == args.blocks
                assert row["block_bytes"] == size
                row["round"] = round_number
                rows.append(row)
                output.write(json.dumps(row) + "\n")
                output.flush()
    for mode, size in cases:
        group = [r for r in rows if r["mode"] == mode and r["block_bytes"] == size]
        print(json.dumps({"mode": mode, "block_bytes": size, "rounds": len(group),
                          "median_cpu_us_per_mib": statistics.median(
                              r["cpu_us_per_mib"] for r in group),
                          "median_mib_per_second": statistics.median(
                              r["mib_per_second"] for r in group)}))


if __name__ == "__main__":
    main()
