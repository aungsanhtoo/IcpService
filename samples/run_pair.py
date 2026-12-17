"""Runs one server/client pair of the samples: starts the server on a free port (or the
given endpoint), runs the client against it, then stops the server. Used by ctest for the
language matrix (interop.<server>.<client>): any sample client works with any sample server.

    python run_pair.py [--endpoint E] --server <command...> --client <command...>

The endpoint (default tcp://127.0.0.1:0, a free port; pipe://Name works too) is added as
the last argument of the server command. The server prints "listening on <endpoint>" and
stops when its input is closed; the client gets the actual endpoint as its last argument.
Exit code: the client's, or 1 if the server did not start or did not stop.
"""
import subprocess
import sys


def parse(argv: list[str]) -> tuple[str, list[str], list[str]]:
    endpoint, server, client, current = "tcp://127.0.0.1:0", [], [], None
    args = iter(argv)
    for arg in args:
        if arg == "--endpoint":
            endpoint = next(args)
        elif arg == "--server":
            current = server
        elif arg == "--client":
            current = client
        elif current is not None:
            current.append(arg)
        else:
            raise SystemExit(f"unexpected argument {arg!r}\n{__doc__}")
    if not server or not client:
        raise SystemExit(__doc__)
    return endpoint, server, client


def run(endpoint: str, server_cmd: list[str], client_cmd: list[str], capture: bool = False,
        env: dict[str, str] | None = None) -> tuple[int, str]:
    """Runs one pair; returns the exit code and, with capture, the combined output."""
    out: list[str] = []

    def say(text: str, error: bool = False) -> None:
        if capture:
            out.append(text + "\n")
        else:
            print(text, file=sys.stderr if error else sys.stdout, flush=True)

    server = subprocess.Popen(server_cmd + [endpoint], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT if capture else None, text=True, env=env)
    result = 1
    try:
        line = server.stdout.readline().strip()   # "listening on tcp://127.0.0.1:<port>"
        say(f"server: {line}")
        if not line.startswith("listening on "):
            say("server did not start", error=True)
            return 1, "".join(out)
        client = subprocess.run(client_cmd + [line.removeprefix("listening on ")], timeout=300, env=env,
                                capture_output=capture, text=True)
        if capture:
            out.append(client.stdout + client.stderr)
        result = client.returncode
    finally:
        server.stdin.close()   # end of input stops the server
        try:
            server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            say("server did not stop", error=True)
            result = 1
        server.stdout.close()
    if server.returncode:
        say(f"server exited with {server.returncode}", error=True)
        result = result or 1
    return result, "".join(out)


def main() -> int:
    endpoint, server_cmd, client_cmd = parse(sys.argv[1:])
    return run(endpoint, server_cmd, client_cmd)[0]


if __name__ == "__main__":
    sys.exit(main())
