"""Python sample of the device service (idl/device.toml), interchangeable with the C++ and C#
samples: any client works with any server.

    python measure.py server [endpoint]    serves until its input is closed or Enter is pressed;
                                           prints "listening on <endpoint>" once it accepts calls
    python measure.py client [--bench N] [endpoint]
                                           calls the server; exit code 0 if every check passed.
                                           --bench N then times N typed Measure calls and prints
                                           "bench: Measure p50 <us> us p99 <us> us (N calls)"

The endpoint defaults to tcp://127.0.0.1:5555. Needs the icpservice package (python/) and
msgpack. device_icp.py is generated:
    python tools/icpgen.py idl/device.toml --python samples/python/measure/device_icp.py
"""

import sys
import time

import icpservice as icp

from device_icp import Device, MoveResult   # generated from idl/device.toml


class DeviceImpl(Device):
    """The device. In/out and out parameters: the method receives the in and in/out values
    and returns the result followed by the in/out and out values."""

    def Measure(self, channel: int, gain: float) -> tuple[int, float, str]:
        if not 0 <= channel <= 7:
            raise ValueError(f"no channel {channel}")
        gain = min(max(gain, 1.0), 8.0)   # the device supports gains 1 to 8
        return int(100 * channel * gain), gain, "mV"

    def MoveTo(self, target: float, speed: float) -> MoveResult:
        return MoveResult(1, 0.0) if speed <= 0 else MoveResult(0, target)


def serve(endpoint: str) -> int:
    icp.serve(Device, DeviceImpl())
    icp.serve("Add", lambda a, b: a + b)   # a plain function: no definition needed
    icp.listen(endpoint)
    print(f"listening on {icp.listen_endpoint()}", flush=True)
    sys.stdin.readline()   # Enter or end of input stops the server
    icp.shutdown()
    return 0


failures = 0


def expect(ok: bool, what: str) -> None:
    global failures
    print(f"  {what:<48} {'ok' if ok else 'FAILED'}")
    failures += not ok


def client(peer: str, bench_calls: int = 0) -> int:
    print(f"calling {peer}")

    # 1. One-line call of a plain function.
    total = icp.call(peer, "Add", 2, 3)
    print(f"Add(2, 3) = {total}")
    expect(total == 5, "plain call")

    # 2. Typed call through the generated interface: the result, then in/out and out values.
    device = icp.proxy(Device, peer)
    value, gain, unit = device.Measure(3, 12.0)   # more gain than the device supports
    print(f"Measure(3, gain) = {value} {unit}, gain used {gain:.1f}")
    expect((value, gain, unit) == (2400, 8.0, "mV"), "in/out and out parameters")

    # 3. A struct as result.
    move = device.MoveTo(12.5, 100.0)
    print(f"MoveTo(12.5, 100) = code {move.code}, position {move.position:.1f}")
    expect(move == MoveResult(0, 12.5), "struct result")

    # 4. An error in the handler arrives as icp.RemoteError.
    try:
        device.Measure(42, 2.0)
        expect(False, "remote error")
    except icp.RemoteError as ex:
        print(f"Measure(42, gain) failed: {ex}")
        expect(True, "remote error")

    # 5. A peer keeps the endpoint and the timeout.
    expect(icp.Peer(peer, timeout=1.0).call("Add", 40, 2) == 42, "peer with timeout")

    print("all checks passed" if not failures else f"{failures} check(s) failed")
    if bench_calls and not failures:
        bench(device, bench_calls)
    return 1 if failures else 0


def bench(device: Device, calls: int) -> None:
    """Times typed calls after a warm-up; prints the median and the 99th percentile."""
    for _ in range(200):
        device.Measure(1, 2.0)
    us = []
    for _ in range(calls):
        start = time.perf_counter_ns()
        device.Measure(1, 2.0)
        us.append((time.perf_counter_ns() - start) / 1000)
    us.sort()
    print(f"bench: Measure p50 {us[calls // 2]:.1f} us p99 {us[calls * 99 // 100]:.1f} us ({calls} calls)")


def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] not in ("server", "client"):
        print("usage: measure.py server|client [--bench N] [endpoint]", file=sys.stderr)
        return 2
    endpoint, bench_calls, rest = "tcp://127.0.0.1:5555", 0, sys.argv[2:]
    while rest:
        arg = rest.pop(0)
        if arg == "--bench" and rest:
            bench_calls = max(1, int(rest.pop(0)))
        else:
            endpoint = arg
    try:
        return serve(endpoint) if sys.argv[1] == "server" else client(endpoint, bench_calls)
    except icp.IcpError as ex:
        print(f"measure.py: {ex}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
