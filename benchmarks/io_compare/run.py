"""Run isolated, counterbalanced CPU comparisons; never overlap on one target."""

import argparse
import hashlib
import ipaddress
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


def unicast(value):
    address = ipaddress.IPv4Address(value)
    if address.is_loopback or address.is_multicast or address.is_reserved or int(address) >> 24 == 0:
        raise argparse.ArgumentTypeError("expected a non-loopback unicast IPv4 address")
    return str(address)


def remote(host, command):
    if host:
        return ["ssh", "-o", "BatchMode=yes", host, "exec " + shlex.join(command)]
    return command


def binary_hash(host, path):
    if not host:
        return hashlib.sha256(Path(path).read_bytes()).hexdigest()
    # Linux and macOS provide different SHA-256 command names.
    script = 'if command -v sha256sum >/dev/null; then sha256sum; else shasum -a 256; fi < "$1"'
    digest = subprocess.check_output(remote(host, ["sh", "-c", script, "sh", str(path)]),
                                     stdin=subprocess.DEVNULL, text=True).split()[0]
    if len(digest) != 64 or not all(c in "0123456789abcdef" for c in digest):
        raise RuntimeError("invalid remote binary checksum")
    return digest


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--platform", required=True)
    device = parser.add_mutually_exclusive_group()
    device.add_argument("--adb")
    device.add_argument("--target-ssh", help="run target binaries on a POSIX SSH host")
    parser.add_argument("--serial")
    parser.add_argument("--target-ip", type=unicast, help="benchmark device IPv4 address")
    parser.add_argument("--peer-ip", type=unicast, help="traffic generator IPv4 address")
    parser.add_argument("--peer-ssh", help="POSIX peer host, defaults to local for remote targets")
    parser.add_argument("--peer-bin", help="path to io_compare_peer on the peer host")
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--boost-single", action="store_true", help="use Boost io_context(1)")
    parser.add_argument("--resume-mode", choices=["corral_fifo", "base_chained"],
                        default="base_chained",
                        help="base Executor mode (default: base_chained), ignored by other libraries")
    parser.add_argument("--filter", default="")
    parser.add_argument("--passes", type=int, default=3)
    parser.add_argument("--udp-batch", type=int, choices=(1, 16),
                        help="base UDP receive slots with a 1472-byte packet limit")
    parser.add_argument("--udp-small-packets", action="store_true",
                        help="send up to 256 bytes per UDP datagram instead of 1200")
    parser.add_argument("--udp-paced", action="store_true",
                        help="pace groups of three UDP datagrams within each frame")
    parser.add_argument("--resume", action="store_true", help="continue a stopped suite, preserving completed runs")
    args = parser.parse_args()
    if any(host and host.startswith("-") for host in (args.target_ssh, args.peer_ssh)):
        parser.error("invalid SSH host")
    if args.adb and not args.serial:
        parser.error("--adb requires --serial")
    groups = [(case, mode, period) for mode in ["callback", "coroutine"]
              for case in ["post_internal", "post_external", "delay", "timer",
                           "udp_send", "udp_receive", "tcp_send", "tcp_receive"]
              for period in ([1, 5, 10] if case in ["delay", "timer"] else [1])]
    if args.filter:
        groups = [g for g in groups if args.filter in "/".join(map(str, g))]
    udp_profile = args.udp_batch or args.udp_small_packets or args.udp_paced
    if udp_profile and {case for case, _, _ in groups} != {"udp_receive"}:
        parser.error("UDP receive experiments require --filter udp_receive")
    network = any(case.startswith(("udp_", "tcp_")) for case, _, _ in groups)
    if network:
        if not args.target_ip or not args.peer_ip or args.target_ip == args.peer_ip:
            parser.error("network tests require distinct --target-ip and --peer-ip on two hosts")
        if not args.peer_bin or not (args.peer_ssh or args.adb or args.target_ssh):
            parser.error("provide --peer-bin and a separate host via SSH or ADB")
        if args.target_ssh and args.target_ssh == args.peer_ssh:
            parser.error("target and peer must run on different hosts")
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
    binary_dir = PurePosixPath(args.bin) if adb or args.target_ssh else Path(args.bin)
    suffix = ".exe" if not (adb or args.target_ssh) and os.name == "nt" else ""
    libraries = ["base", "boost", "asio"]
    binaries = {lib: lib + "_io_compare" for lib in libraries}
    if args.boost_single:
        binaries["boost"] = "boost_single_io"
    samples, sample_ms, warmup_ms = (2, 200, 200) if args.smoke else (10, 2000, 2000)
    metadata = dict(platform=args.platform, host=platform.platform(), time=time.time(),
                    samples=samples, sample_ms=sample_ms, warmup_ms=warmup_ms,
                    passes=1 if args.smoke else args.passes, bin=args.bin,
                    adb_serial=args.serial, command=os.sys.argv, resume_mode=args.resume_mode,
                    target_ssh=args.target_ssh, boost_single=args.boost_single,
                    network=dict(target=args.target_ip, peer=args.peer_ip, peer_ssh=args.peer_ssh,
                                 peer_bin=args.peer_bin) if network else None)
    if args.target_ssh:
        metadata["device"] = subprocess.check_output(remote(args.target_ssh, ["uname", "-a"]),
                                                      stdin=subprocess.DEVNULL, text=True)
    if not adb:
        metadata["binary_sha256"] = {
            name: binary_hash(args.target_ssh, binary_dir / (name + suffix))
            for name in binaries.values()}
    else:
        metadata["device"] = subprocess.check_output(
            adb + ["shell", "uname -a; getprop ro.product.cpu.abi; cat /proc/cpuinfo"],
            stdin=subprocess.DEVNULL, text=True, errors="replace")
    if network:
        metadata["network"]["peer_sha256"] = binary_hash(args.peer_ssh, args.peer_bin)
        if udp_profile:
            metadata["network"].update(base_batch=args.udp_batch,
                                       packet_bytes=256 if args.udp_small_packets else 1200,
                                       paced=args.udp_paced)
    if args.resume:
        original = json.loads((output / "metadata.json").read_text(encoding="utf-8"))
        if original.get("resume_mode") != args.resume_mode:
            raise RuntimeError("resume configuration mismatch: resume_mode")
        for field in ("network", "target_ssh", "adb_serial", "boost_single"):
            if original.get(field) != metadata[field]:
                raise RuntimeError(f"resume configuration mismatch: {field}")
        for field in ["platform", "samples", "sample_ms", "warmup_ms", "passes", "bin"]:
            if original[field] != metadata[field]:
                raise RuntimeError(f"resume configuration mismatch: {field}")
        if original.get("binary_sha256") != metadata.get("binary_sha256"):
            raise RuntimeError("binaries changed since the original run")
        (output / "resume.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    else:
        (output / "metadata.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    passed = len(previous)
    with result_file.open("a" if args.resume else "w", encoding="utf-8") as results:
        for repetition in range(metadata["passes"]):
            order = groups.copy()
            random.Random(20261212 + repetition).shuffle(order)
            for case, mode, period in order:
                shift = repetition % len(libraries)
                libs = libraries[shift:] + libraries[:shift]
                if case == "delay":
                    libs = ["base"]
                for library in libs:
                    key = f"r{repetition + 1}-{case}-{period}-{mode}-{library}"
                    if key in completed:
                        continue
                    started = time.time()
                    print(f"START {args.platform} {key}", flush=True)
                    workload = [case, mode, str(period), str(samples), str(sample_ms), str(warmup_ms)]
                    command = [str(binary_dir / (binaries[library] + suffix)), *workload]

                    def start_peer(port):
                        peer_command = [args.peer_bin, *workload, str(port), args.peer_ip, args.target_ip]
                        if args.udp_small_packets:
                            peer_command.append("--udp-small-packets")
                        if args.udp_paced:
                            peer_command.append("--udp-paced")
                        return Child(remote(args.peer_ssh, peer_command), output / (key + "-peer.log"))

                    children = []
                    try:
                        peer = None
                        if case.endswith("_send"):
                            peer = start_peer(0)
                            children.append(peer)
                            command.extend([str(peer.port()), args.target_ip, args.peer_ip])
                        elif case.endswith("_receive"):
                            command.extend(["0", args.target_ip, args.peer_ip])
                        if library == "base" and args.resume_mode:
                            command.append("--resume-mode=" + args.resume_mode)
                        if library == "base" and args.udp_batch:
                            command.append(f"--udp-batch={args.udp_batch}")
                        target = Child(remote(args.target_ssh, command), output / (key + ".log"), adb)
                        children.append(target)
                        if case.endswith("_receive"):
                            peer = start_peer(target.port())
                            children.append(peer)
                        timeout = (warmup_ms + samples * sample_ms) / 1000 + 35
                        target.wait(timeout)
                        if peer:
                            peer.wait(15)
                        records = [x for x in target.json if "samples" in x]
                        if len(records) != 1:
                            raise RuntimeError("missing or duplicate target result")
                        record = records[0]
                        if library == "base" and args.udp_batch:
                            marker = f"UDP_BATCH {args.udp_batch} max_packet=1472"
                            if marker not in (output / (key + ".log")).read_text(encoding="utf-8").splitlines():
                                raise RuntimeError("base UDP batch confirmation missing")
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
                            record["network"] = metadata["network"]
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
