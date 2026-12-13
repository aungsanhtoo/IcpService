"""gRPC evaluation, Python side.

    python grpc_eval.py server <port>
    python grpc_eval.py client <port> [iterations]

Generated code (device_pb2*.py) is found through GRPC_EVAL_GEN (run_matrix.ps1 runs
grpc_tools.protoc into _deps/py-gen). The client prints one line:
    RESULT lang=py ok=1 p50_us=.. p99_us=..
"""

import os
import sys
import time
from concurrent import futures

sys.path.insert(0, os.environ.get("GRPC_EVAL_GEN", os.path.dirname(__file__)))

import grpc  # noqa: E402
import device_pb2  # noqa: E402
import device_pb2_grpc  # noqa: E402


class DeviceServicer(device_pb2_grpc.DeviceServicer):
    def Measure(self, request, context):
        return device_pb2.MeasureReply(code=0, gain=request.gain * 1.1, unit="mV")


def run_server(port):
    server = grpc.server(futures.ThreadPoolExecutor(max_workers=4))
    device_pb2_grpc.add_DeviceServicer_to_server(DeviceServicer(), server)
    server.add_insecure_port(f"127.0.0.1:{port}")
    server.start()
    print(f"READY py {port}", flush=True)
    server.wait_for_termination()
    return 0


def measure(stub, channel, gain):
    """The thin wrapper: Python has no ref/out, so return (code, gain, unit)."""
    reply = stub.Measure(device_pb2.MeasureRequest(channel=channel, gain=gain), timeout=2)
    return reply.code, reply.gain, reply.unit


def run_client(port, iterations):
    with grpc.insecure_channel(f"127.0.0.1:{port}") as channel:
        grpc.channel_ready_future(channel).result(timeout=15)
        stub = device_pb2_grpc.DeviceStub(channel)

        code, new_gain, unit = measure(stub, 1, 2.0)
        ok = code == 0 and abs(new_gain - 2.2) < 1e-9 and unit == "mV"

        us = []
        for _ in range(iterations):
            t0 = time.perf_counter()
            measure(stub, 1, 2.0)
            us.append((time.perf_counter() - t0) * 1e6)
    us.sort()

    def pct(p):
        return us[int(p * (len(us) - 1))] if us else 0.0

    print(f"RESULT lang=py ok={int(ok)} p50_us={pct(0.50):.1f} p99_us={pct(0.99):.1f}", flush=True)
    return 0 if ok else 1


def main(argv):
    if len(argv) < 3:
        print("usage: grpc_eval.py server|client <port> [iterations]", file=sys.stderr)
        return 2
    mode, port = argv[1], int(argv[2])
    iterations = int(argv[3]) if len(argv) > 3 else 2000
    try:
        return run_server(port) if mode == "server" else run_client(port, iterations)
    except Exception as ex:
        print(f"ERROR py: {ex}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
