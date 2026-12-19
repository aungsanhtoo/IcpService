"""Runs the Inspect demo (samples/inspect.md): starts D (C++ motion), C (Python AI) and B (C#
service) on free ports, runs A (C# UI) against them, then stops the services. Used by ctest
as demo.inspect.

    python run_inspect.py --motion <command...> --ai <command...> --service <command...>
                          --ui <command...> [--bench N]

Each service command gets tcp://127.0.0.1:0 as its last argument, prints "listening on
<endpoint>" and stops when its input is closed. The UI command gets the endpoints of B, C
and D (and --bench N) as its last arguments.
Exit code: the UI's, or 1 if a service did not start or did not stop.
"""
from __future__ import annotations

import subprocess
import sys

ROLES = ("--motion", "--ai", "--service", "--ui")


def parse(argv: list[str]) -> tuple[dict[str, list[str]], list[str]]:
    commands: dict[str, list[str]] = {role: [] for role in ROLES}
    extra: list[str] = []
    current: list[str] | None = None
    args = iter(argv)
    for arg in args:
        if arg in commands:
            current = commands[arg]
        elif arg == "--bench":
            extra = ["--bench", next(args)]
        elif current is not None:
            current.append(arg)
        else:
            raise SystemExit(f"unexpected argument {arg!r}\n{__doc__}")
    if not all(commands.values()):
        raise SystemExit(__doc__)
    return commands, extra


def main() -> int:
    commands, extra = parse(sys.argv[1:])
    started: list[tuple[str, subprocess.Popen]] = []
    endpoints: dict[str, str] = {}
    result = 1
    try:
        for role in ("--motion", "--ai", "--service"):
            name = role[2:]
            process = subprocess.Popen(commands[role] + ["tcp://127.0.0.1:0"], stdin=subprocess.PIPE,
                                       stdout=subprocess.PIPE, text=True)
            started.append((name, process))
            line = process.stdout.readline().strip()   # "listening on tcp://127.0.0.1:<port>"
            print(f"{name}: {line}", flush=True)
            if not line.startswith("listening on "):
                print(f"{name} did not start", file=sys.stderr)
                return 1
            endpoints[name] = line.removeprefix("listening on ")
        ui = commands["--ui"] + [endpoints["service"], endpoints["ai"], endpoints["motion"]] + extra
        result = subprocess.run(ui, timeout=600).returncode
    finally:
        for name, process in reversed(started):
            process.stdin.close()   # end of input stops the service
            try:
                process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                print(f"{name} did not stop", file=sys.stderr)
                result = 1
            process.stdout.close()
            if process.returncode:
                print(f"{name} exited with {process.returncode}", file=sys.stderr)
                result = result or 1
    return result


if __name__ == "__main__":
    sys.exit(main())
