"""Check the two-host launch contract without opening sockets."""

import contextlib
import io
import json
from pathlib import Path
import shlex
import tempfile
import unittest
from unittest.mock import patch

import run


class NetworkRunnerTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.out = Path(folder.name)
        self.args = ["run.py", "--platform", "linux", "--bin", "/bench",
                     "--out", folder.name, "--smoke", "--boost-single",
                     "--peer-bin", "peer", "--target-ssh", "device"]
        self.addresses = ["--target-ip", "192.0.2.10", "--peer-ip", "192.0.2.20"]

    def test_invalid_routes(self):
        for route in [[], ["--target-ip", "127.0.0.2"], ["--peer-ip", "0.0.0.0"],
                      ["--peer-ip", "224.0.0.1"], ["--peer-ip", "192.0.2.10"],
                      ["--peer-ssh", "device"]]:
            args = self.args + (self.addresses + route if route else [])
            with self.subTest(route=route), patch("sys.argv", args), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                run.main()
            self.assertEqual(error.exception.code, 2)
        self.assertFalse((self.out / "results.jsonl").exists())

    def test_profile_requires_udp_receive(self):
        for flag in ("--udp-batch=16", "--udp-paced", "--udp-small-packets"):
            with self.subTest(flag=flag), patch("sys.argv", self.args + self.addresses + [flag]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                run.main()

    def check_direction(self, case, profile=False):
        calls = []

        class Process:
            def __init__(self, command, log, adb=None):
                if command[0] == "ssh":
                    command = shlex.split(command[-1])[1:]
                    self.json = [{"samples": [{"bytes": 250000, "wall_ms": 200, "cpu_ms": 1}] * 2}]
                    log.write_text("RESUME_MODE base_chained bound=1\nUDP_BATCH 16 max_packet=1472\n")
                else:
                    self.json = [{"bytes": 2000000}]
                calls.append(command)

            def port(self):
                return 41302

            def wait(self, timeout):
                pass

            def close(self):
                pass

        extra = ["--udp-batch=16", "--udp-small-packets", "--udp-paced"] if profile else []
        with patch("sys.argv", self.args + self.addresses + ["--filter", case + "/callback"] + extra), \
                patch.object(run, "Child", Process), patch("subprocess.check_output", return_value="Linux"), \
                patch.object(run, "binary_hash", return_value="a" * 64), \
                contextlib.redirect_stdout(io.StringIO()):
            run.main()
        self.assertEqual(len(calls), 6)
        for first, second in zip(calls[::2], calls[1::2]):
            self.assertEqual(first[7], "0")
            self.assertEqual(second[7], "41302")
            target, peer = (first, second) if case.endswith("_receive") else (second, first)
            self.assertEqual(peer[0], "peer")
            self.assertEqual(target[1:7], peer[1:7])
            self.assertEqual(target[8:10], ["192.0.2.10", "192.0.2.20"])
            self.assertEqual(peer[8:], ["192.0.2.20", "192.0.2.10"] + extra[1:])
            self.assertEqual("--udp-batch=16" in target,
                             profile and target[0] == "/bench/base_io_compare")
        self.assertIn("/bench/boost_single_io", [cmd[0] for cmd in calls])
        metadata = json.loads((self.out / "metadata.json").read_text())
        self.assertEqual(metadata["network"]["peer"], "192.0.2.20")
        self.assertTrue(metadata["boost_single"])
        if profile:
            self.assertEqual(metadata["network"]["base_batch"], 16)
            self.assertEqual(metadata["network"]["packet_bytes"], 256)
            self.assertTrue(metadata["network"]["paced"])

    def test_udp_receive_profile(self):
        self.check_direction("udp_receive", profile=True)

    def test_receiver_listens_on_target(self):
        self.check_direction("tcp_receive")

    def test_sender_waits_for_peer(self):
        self.check_direction("udp_send")


if __name__ == "__main__":
    unittest.main()
