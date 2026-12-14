"""Run isolated, counterbalanced CPU comparisons; never overlap on one target."""

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import queue
import random
import shlex
import subprocess
import threading
import time


class Child:
    def __init__(self, command, log, adb=None):
        self.adb = adb
        self.pid = None
        self.remote_code = None
        self.lines = queue.Queue()
        self.json = []
        self.log = open(log, "w", encoding="utf-8")
        if adb:
            script = "echo BENCH_PID=$$; " + shlex.join(command)
            script += "; code=$?; echo BENCH_EXIT=$code; exit $code"
            command = adb + ["shell", "sh -c " + shlex.quote(script)]
        self.process = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        text=True, encoding="utf-8", errors="replace")
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.process.stdout:
            self.log.write(line)
            self.log.flush()
            line = line.strip()
            if line.startswith("BENCH_PID="):
                self.pid = int(line.split("=", 1)[1])
            elif line.startswith("BENCH_EXIT="):
                self.remote_code = int(line.split("=", 1)[1])
            elif line.startswith("{"):
                try:
                    self.json.append(json.loads(line))
                except ValueError:
                    pass
            self.lines.put(line)
        self.lines.put(None)

    def port(self):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            line = self.lines.get(timeout=max(0.01, deadline - time.monotonic()))
            if line is None:
                raise RuntimeError("listener exited before LISTEN; inspect process log")
            if line.startswith("LISTEN "):
                return int(line.split()[1])
        raise TimeoutError("listener readiness timeout")

    def wait(self, timeout):
        code = self.process.wait(timeout=timeout)
        self.reader.join(timeout=10)
        if self.reader.is_alive():
            raise RuntimeError("output reader did not finish")
        self.log.close()
        if code or (self.adb and self.remote_code != 0):
            raise RuntimeError(f"benchmark process failed: host={code}, remote={self.remote_code}")

    def close(self):
        if self.process.poll() is None:
            if self.adb and self.pid:
                # Kill only this run's shell and its direct benchmark child.
                script = f"for p in /proc/{self.pid}/task/{self.pid}/children; do "
                script += f"test ! -r $p || kill $(cat $p) 2>/dev/null; done; kill {self.pid} 2>/dev/null"
                subprocess.run(self.adb + ["shell", script], stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
            self.process.kill()
            self.process.wait(timeout=10)
        self.reader.join(timeout=5)
        if not self.log.closed:
            self.log.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--platform", required=True)
    parser.add_argument("--adb")
    parser.add_argument("--serial")
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--resume-mode", choices=["corral_fifo", "base_chained"],
                        default="base_chained",
                        help="base Executor mode (default: base_chained), ignored by other libraries")
    parser.add_argument("--filter", default="")
    parser.add_argument("--passes", type=int, default=3)
    parser.add_argument("--resume", action="store_true", help="continue a stopped suite, preserving completed runs")
    args = parser.parse_args()
    output = Path(args.out)
    output.mkdir(parents=True, exist_ok=True)
    result_file = output / "results.jsonl"
    if result_file.exists() and not args.resume:
        raise RuntimeError("output already has results; use a fresh directory")
    previous = [json.loads(line) for line in result_file.read_text(encoding="utf-8").splitlines()] if result_file.exists() else []
    completed = {r["key"] for r in previous}
    if len(completed) != len(previous):
        raise RuntimeError("duplicate results in resumed suite")
    adb = [args.adb, "-s", args.serial] if args.adb else None
    binary_dir = PurePosixPath(args.bin) if adb else Path(args.bin)
    suffix = ".exe" if not adb and os.name == "nt" else ""
    libraries = ["base", "boost", "asio"]
    samples, sample_ms, warmup_ms = (2, 200, 200) if args.smoke else (10, 2000, 2000)
    metadata = dict(platform=args.platform, host=platform.platform(), time=time.time(),
                    samples=samples, sample_ms=sample_ms, warmup_ms=warmup_ms,
                    passes=1 if args.smoke else args.passes, bin=args.bin,
                    adb_serial=args.serial, command=os.sys.argv, resume_mode=args.resume_mode)
    if not adb:
        metadata["binary_sha256"] = {
            name: hashlib.sha256((Path(args.bin) / (name + suffix)).read_bytes()).hexdigest()
            for name in [lib + "_io_compare" for lib in libraries] + ["io_compare_peer"]}
    else:
        metadata["device"] = subprocess.check_output(
            adb + ["shell", "uname -a; getprop ro.product.cpu.abi; cat /proc/cpuinfo"],
            stdin=subprocess.DEVNULL, text=True, errors="replace")
    if args.resume:
        original = json.loads((output / "metadata.json").read_text(encoding="utf-8"))
        if original.get("resume_mode") != args.resume_mode:
            raise RuntimeError("resume configuration mismatch: resume_mode")
        for field in ["platform", "samples", "sample_ms", "warmup_ms", "passes", "bin"]:
            if original[field] != metadata[field]:
                raise RuntimeError(f"resume configuration mismatch: {field}")
        if original.get("binary_sha256") != metadata.get("binary_sha256"):
            raise RuntimeError("binaries changed since the original run")
        (output / "resume.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    else:
        (output / "metadata.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    groups = [(case, mode, period) for mode in ["callback", "coroutine"]
              for case in ["post_internal", "post_external", "delay", "timer",
                           "udp_send", "udp_receive", "tcp_send", "tcp_receive"]
              for period in ([1, 5, 10] if case in ["delay", "timer"] else [1])]
    if args.filter:
        groups = [g for g in groups if args.filter in "/".join(map(str, g))]
    passed = len(previous)
    with result_file.open("a" if args.resume else "w", encoding="utf-8") as results:
        for repetition in range(metadata["passes"]):
            order = groups.copy()
            random.Random(20261212 + repetition).shuffle(order)
            for case, mode, period in order:
                libs = libraries[repetition:] + libraries[:repetition]
                if case == "delay":
                    libs = ["base"]
                for library in libs:
                    key = f"r{repetition + 1}-{case}-{period}-{mode}-{library}"
                    if key in completed:
                        continue
                    started = time.time()
                    print(f"START {args.platform} {key}", flush=True)
                    command = [str(binary_dir / (library + "_io_compare" + suffix)),
                               case, mode, str(period), str(samples), str(sample_ms), str(warmup_ms)]
                    peer_command = [str(binary_dir / ("io_compare_peer" + suffix))] + command[1:]
                    children = []
                    try:
                        peer = None
                        if case.endswith("_send"):
                            peer = Child(peer_command, output / (key + "-peer.log"), adb)
                            children.append(peer)
                            command.append(str(peer.port()))
                        if library == "base" and args.resume_mode:
                            command.append("--resume-mode=" + args.resume_mode)
                        target = Child(command, output / (key + ".log"), adb)
                        children.append(target)
                        if case.endswith("_receive"):
                            peer_command.append(str(target.port()))
                            peer = Child(peer_command, output / (key + "-peer.log"), adb)
                            children.append(peer)
                        timeout = (warmup_ms + samples * sample_ms) / 1000 + 35
                        target.wait(timeout)
                        if peer:
                            peer.wait(15)
                        records = [x for x in target.json if "samples" in x]
                        if len(records) != 1:
                            raise RuntimeError("missing or duplicate target result")
                        record = records[0]
                        if library == "base" and args.resume_mode:
                            bound = args.resume_mode == "base_chained"
                            marker = f"RESUME_MODE {args.resume_mode} bound={int(bound)}"
                            lines = (output / (key + ".log")).read_text(encoding="utf-8").splitlines()
                            if marker not in lines:
                                raise RuntimeError("base resume mode confirmation missing")
                            record.update(resume_mode=args.resume_mode, bound=bound)
                        if len(record["samples"]) != samples:
                            raise RuntimeError("incomplete sample count")
                        if peer:
                            expected = ((warmup_ms + samples * sample_ms + 1000) * 60 // 1000) * 1250000 // 60
                            if len(peer.json) != 1 or peer.json[0].get("bytes") != expected:
                                raise RuntimeError("peer byte validation failed")
                            windows = [s["bytes"] * 8 / (s["wall_ms"] * 1000) for s in record["samples"]]
                            average = sum(s["bytes"] for s in record["samples"]) * 8 / (sum(s["wall_ms"] for s in record["samples"]) * 1000)
                            if not args.smoke and not 9.9 <= average <= 10.1:
                                raise RuntimeError(f"mean traffic outside 10 Mbps tolerance: {average}")
                            record["traffic"] = dict(mean_mbps=average, min_window_mbps=min(windows),
                                                     max_window_mbps=max(windows),
                                                     off_target_windows=sum(not 9.5 <= x <= 10.5 for x in windows))
                            record["peer"] = peer.json[0]
                        record.update(platform=args.platform, repetition=repetition + 1,
                                      key=key, started=started, finished=time.time())
                        results.write(json.dumps(record, separators=(",", ":")) + "\n")
                        results.flush()
                        passed += 1
                        avg = sum(s["cpu_ms"] for s in record["samples"]) / sum(s["wall_ms"] for s in record["samples"]) * 100
                        print(f"PASS {key} cpu={avg:.3f}% total={passed}", flush=True)
                    finally:
                        for child in reversed(children):
                            child.close()
    (output / "complete.json").write_text(json.dumps(dict(passed=passed, finished=time.time())), encoding="utf-8")
    print(f"COMPLETE {args.platform} {passed}", flush=True)


if __name__ == "__main__":
    main()
