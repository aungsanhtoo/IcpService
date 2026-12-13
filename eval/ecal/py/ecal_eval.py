"""eCAL evaluation, Python side.

    python ecal_eval.py server <service>
    python ecal_eval.py client <service> [iterations]

eCAL services carry raw bytes, so the Measure arguments are packed with msgpack:
    request  = [channel, gain]
    response = [code, newGain, unit]
The client checks the result and prints one line:
    RESULT lang=py ok=1 p50_us=.. p99_us=..
"""

import sys
import time

import msgpack
import ecal.nanobind_core as ecal

METHOD = ecal.ServiceMethodInformation("measure")


def on_measure(method_info, request):
    channel, gain = msgpack.unpackb(request)
    return 0, msgpack.packb([0, gain * 1.1, "mV"])


def run_server(service):
    server = ecal.ServiceServer(service)
    server.set_method_callback(METHOD, on_measure)
    print(f"READY py {service}", flush=True)
    while ecal.ok():
        time.sleep(0.2)
    return 0


def call(client, timeout_ms=2000):
    responses = client.call_with_response("measure", msgpack.packb([1, 2.0]), timeout_ms)
    if not responses:
        raise RuntimeError("no response")
    return msgpack.unpackb(responses[0].response)


def run_client(service, iterations):
    client = ecal.ServiceClient(service, {METHOD})
    deadline = time.monotonic() + 15
    while not client.is_connected():
        if time.monotonic() > deadline:
            raise RuntimeError(f"no server for service '{service}'")
        time.sleep(0.05)

    code, new_gain, unit = call(client)
    ok = code == 0 and abs(new_gain - 2.2) < 1e-9 and unit == "mV"

    us = []
    for _ in range(iterations):
        t0 = time.perf_counter()
        call(client)
        us.append((time.perf_counter() - t0) * 1e6)
    us.sort()

    def pct(p):
        return us[int(p * (len(us) - 1))] if us else 0.0

    print(f"RESULT lang=py ok={int(ok)} p50_us={pct(0.50):.1f} p99_us={pct(0.99):.1f}", flush=True)
    return 0 if ok else 1


def main(argv):
    if len(argv) < 3:
        print("usage: ecal_eval.py server|client <service> [iterations]", file=sys.stderr)
        return 2
    mode, service = argv[1], argv[2]
    iterations = int(argv[3]) if len(argv) > 3 else 2000
    ecal.initialize(f"ecal_eval_py_{mode}")
    try:
        return run_server(service) if mode == "server" else run_client(service, iterations)
    except Exception as ex:  # report any eCAL error as a failed run
        print(f"ERROR py: {ex}", file=sys.stderr)
        return 1
    finally:
        ecal.finalize()


if __name__ == "__main__":
    sys.exit(main(sys.argv))
