"""M2 demo: runs every sample client against every sample server (C++, C# and Python) and
prints the result matrix, optionally with the latency of a typed call for each pair.

    python samples/demo.py                      # build/bin/Release, TCP
    python samples/demo.py --transport both     # TCP and, on Windows, named pipes
    python samples/demo.py --bench 5000         # plus p50/p99 of a typed Measure call
    python samples/demo.py --bin build-linux/bin/Release --config Release

Needs the C++ samples built (cmake --build), Python 3.11+ with msgpack, and the .NET 10 SDK
for the C# sample (built here with dotnet build when missing). A language whose sample is
not available is left out. Exit code 0 if every pair passed.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_pair  # noqa: E402

NAMES = {"cpp": "C++", "dotnet": "C#", "python": "Python"}
BENCH = re.compile(r"bench: Measure p50 ([\d.]+) us p99 ([\d.]+) us")


def commands(bin_dir: Path, config: str) -> dict[str, tuple[list[str], list[str]]]:
    """Server and client command of every language whose sample is available."""
    found = {}
    exe = ".exe" if sys.platform == "win32" else ""
    server, client = bin_dir / f"measure_server{exe}", bin_dir / f"measure_client{exe}"
    if server.is_file() and client.is_file():
        found["cpp"] = ([str(server)], [str(client)])
    else:
        print(f"C++ sample not found in {bin_dir}: build it with cmake --build", file=sys.stderr)

    dotnet = shutil.which("dotnet")
    project = ROOT / "samples" / "dotnet" / "measure"
    dll = project / "bin" / config / "net10.0" / "MeasureSample.dll"
    if dotnet:
        print(f"building the C# sample ({config}) ...", flush=True)
        build = subprocess.run([dotnet, "build", str(project), "-c", config, "--nologo", "-v", "q"],
                               capture_output=True, text=True)
        if build.returncode == 0 and dll.is_file():
            found["dotnet"] = ([dotnet, str(dll), "server"], [dotnet, str(dll), "client"])
        else:
            print(f"C# sample did not build:\n{build.stdout}{build.stderr}", file=sys.stderr)
    else:
        print("dotnet not found: C# left out", file=sys.stderr)

    script = ROOT / "samples" / "python" / "measure" / "measure.py"
    found["python"] = ([sys.executable, str(script), "server"], [sys.executable, str(script), "client"])
    return found


def table(title: str, langs: list[str], cell) -> str:
    width = max(14, *(len(cell(s, c)) + 2 for s in langs for c in langs))
    lines = [title, "", f"{'server \\ client':<16}" + "".join(f"{NAMES[c]:>{width}}" for c in langs)]
    for s in langs:
        lines.append(f"{NAMES[s]:<16}" + "".join(f"{cell(s, c):>{width}}" for c in langs))
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--bin", default=str(ROOT / "build" / "bin" / "Release"),
                        help="folder with icpservice and the C++ samples (default build/bin/Release)")
    parser.add_argument("--config", default="Release", help="configuration of the C# sample (default Release)")
    parser.add_argument("--transport", choices=["tcp", "pipe", "both"], default="tcp")
    parser.add_argument("--bench", type=int, default=0, metavar="N", help="time N typed calls per pair")
    parser.add_argument("-v", "--verbose", action="store_true", help="print the output of every pair")
    args = parser.parse_args()

    bin_dir = Path(args.bin).resolve()
    library = bin_dir / ("icpservice.dll" if sys.platform == "win32" else "libicpservice.so")
    if not library.is_file():
        print(f"{library} not found: build first, or pass --bin", file=sys.stderr)
        return 2
    env = dict(os.environ, ICPSERVICE_DLL=str(library),
               PYTHONPATH=os.pathsep.join(filter(None, [str(ROOT / "python"), os.environ.get("PYTHONPATH")])))
    cmds = commands(bin_dir, args.config)
    langs = list(cmds)
    transports = ["tcp", "pipe"] if args.transport == "both" else [args.transport]
    if "pipe" in transports and sys.platform != "win32":
        print("named pipes are Windows only: TCP only", file=sys.stderr)
        transports = ["tcp"]

    failed = 0
    for transport in transports:
        results: dict[tuple[str, str], tuple[bool, str]] = {}
        for s in langs:
            for c in langs:
                endpoint = "tcp://127.0.0.1:0" if transport == "tcp" else f"pipe://IcpService.Demo.{s}.{c}"
                client = cmds[c][1] + (["--bench", str(args.bench)] if args.bench else [])
                code, output = run_pair.run(endpoint, cmds[s][0], client, capture=True, env=env)
                match = BENCH.search(output)
                results[s, c] = (code == 0, f"{match[1]} / {match[2]}" if match else "")
                failed += code != 0
                print(f"  {NAMES[s]:>6} server  <-  {NAMES[c]:<6} client   {'passed' if code == 0 else 'FAILED'}",
                      flush=True)
                if args.verbose or code:
                    print("    " + output.strip().replace("\n", "\n    "))
        label = "TCP loopback" if transport == "tcp" else "named pipe"
        print()
        print(table(f"Result, {label}", langs, lambda s, c: "passed" if results[s, c][0] else "FAILED"))
        if args.bench:
            print(table(f"Typed Measure call, {label}: p50 / p99 in microseconds ({args.bench} calls)", langs,
                        lambda s, c: results[s, c][1] or "-"))
    total = len(langs) ** 2 * len(transports)
    print(f"{total - failed} of {total} pairs passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
