"""Run separate demo processes, including mixed callback/coroutine peers."""

import argparse
import concurrent.futures
import pathlib
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=pathlib.Path)
    parser.add_argument("--no-coroutines", action="store_true")
    args = parser.parse_args()
    suffix = ".exe" if (args.directory / "base_tcp_server_example.exe").exists() else ""
    modes = [False] if args.no_coroutines else [False, True]
    for protocol in ("tcp", "udp"):
        for server_coro in modes:
            for client_coro in modes:
                server = subprocess.Popen(
                    [str(args.directory / f"base_{protocol}_server_example{suffix}"), "0"]
                    + (["--coroutine"] if server_coro else []),
                    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL, text=True)
                try:
                    with concurrent.futures.ThreadPoolExecutor() as reader:
                        pending = reader.submit(server.stdout.readline)
                        try:
                            line = pending.result(timeout=15)
                        except TimeoutError:
                            server.kill()
                            raise
                    assert line.startswith("LISTEN "), line
                    port = line.split()[1]
                    subprocess.run(
                        [str(args.directory / f"base_{protocol}_client_example{suffix}"), port]
                        + (["--coroutine"] if client_coro else []),
                        check=True, timeout=20, stdin=subprocess.DEVNULL,
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    assert server.wait(timeout=20) == 0
                    print(protocol, "server coroutine", server_coro,
                          "client coroutine", client_coro, "PASS", flush=True)
                finally:
                    if server.poll() is None:
                        server.kill()
                    server.wait()


if __name__ == "__main__":
    main()
