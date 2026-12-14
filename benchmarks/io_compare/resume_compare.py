"""Reproduce the four-way await_task diagnostic from the resume policy design."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import statistics
import subprocess


def measure(executable, mode):
    command = [str(executable), "await_task", "coroutine", "1", "2", "800", "400"]
    if mode:
        command.append("--resume-mode=" + mode)
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    if process.returncode:
        raise RuntimeError(f"{command} failed: {process.returncode} {process.stderr}")
    if mode:
        marker = f"RESUME_MODE {mode} bound={int(mode == 'base_chained')}"
        if marker not in process.stderr.splitlines():
            raise RuntimeError(f"missing mode confirmation: {marker}")
    lines = process.stdout.splitlines()
    cpu, = [line.split()[1] for line in lines if line.startswith("TARGET_CPU ")]
    data, = [json.loads(line) for line in lines if line.startswith("{")]
    samples = data["samples"]
    if len(samples) != 2 or any(s["operations"] <= 0 for s in samples):
        raise RuntimeError(f"incomplete run: {data}")
    total = sum(s["operations"] for s in samples)
    ns = sum(s["cpu_ms"] for s in samples) * 1e6 / total
    cycles = sum(s["cycles"] for s in samples) / total
    return dict(cpu=cpu, mode=mode, ns=ns, cycles=cycles, raw=data)


def summarize(rows):
    if len({sample["cpu"] for row in rows for sample in row.values()}) != 1:
        raise RuntimeError("inconsistent CPU affinity")
    unit = "cycles" if os.name == "nt" else "ns"
    costs = [{k: v[unit] for k, v in row.items()} for row in rows]
    if any(min(row.values()) <= 0 for row in costs):
        raise RuntimeError("missing CPU measurements")
    report = dict(unit=unit, means={k: statistics.mean(r[k] for r in costs)
                                   for k in "ABCD"})
    for x, y in ("BA", "CA", "CB", "CD"):
        def delta(group):
            return 100 * (sum(r[x] for r in group) / sum(r[y] for r in group) - 1)

        rng = random.Random(1439)
        ci = sorted(delta(rng.choices(costs, k=len(costs))) for _ in range(20000))
        report[x + "/" + y] = dict(percent=delta(costs), ci95=[ci[499], ci[19499]],
                                   higher=sum(r[x] > r[y] for r in costs))
    return report


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", required=True, type=Path, help="pre-patch binary directory")
    parser.add_argument("--candidate", required=True, type=Path, help="shared B/C binary directory")
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    suffix = ".exe" if os.name == "nt" else ""
    base = "base_coroutine_extra" + suffix
    cases = {"A": (args.baseline / base, None),
             "B": (args.candidate / base, "corral_fifo"),
             "C": (args.candidate / base, "base_chained"),
             "D": (args.baseline / ("boost_single_extra" + suffix), None)}
    orders = ["ABDC", "BCAD", "CDBA", "DACB"] * 3
    random.Random(115).shuffle(orders)
    rows = []
    with args.out.open("x", encoding="utf-8") as log:
        def record(**data):
            print(json.dumps(data), file=log, flush=True)

        record(orders=orders, binaries={key: [str(exe), hashlib.sha256(exe.read_bytes()).hexdigest()]
                                        for key, (exe, _) in cases.items()})
        for index, order in enumerate(orders, 1):
            row = {}
            for key in order:
                try:
                    row[key] = measure(*cases[key])
                except Exception as error:
                    record(round=index, case=key, failure=str(error))
                    raise
                record(round=index, case=key, **row[key])
            rows.append(row)
        summary = summarize(rows)
        record(summary=summary)
        print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
