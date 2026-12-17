"""IcpService benchmark, Python side: ctypes over the C interface of icpservice.dll.

    python icp_bench.py server <endpoint>
    python icp_bench.py client <endpoint> [iterations]

The typed Measure method of the M0 evaluation (report Section 22.5), with the request and
reply layout of report 22.4:
    request  { "sig": <signature hash>, "a": [channel, gain] }
    reply    { "r": code, "o": [gain, unit] }
The signature hash comes from icp_method_signature, so it is the same as in C++ and C#.
The DLL is taken from ICPSERVICE_DLL. This stands in for the Python binding of Phase 2.
"""

import ctypes
import os
import sys
import time

import msgpack

# ---- C interface ---------------------------------------------------------------------

ICP_OK = 0
ICP_T_I32, ICP_T_F64, ICP_T_STRING = 2, 5, 6
ICP_DIR_IN, ICP_DIR_OUT, ICP_DIR_INOUT = 0, 1, 2


class ParamDesc(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("type", ctypes.c_int), ("type_name", ctypes.c_char_p),
                ("type_text", ctypes.c_char_p), ("dir", ctypes.c_int), ("pass_mode", ctypes.c_int),
                ("optional", ctypes.c_int)]


class MethodDesc(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_uint32), ("method", ctypes.c_char_p), ("version", ctypes.c_uint32),
                ("params", ctypes.POINTER(ParamDesc)), ("param_count", ctypes.c_size_t), ("result", ParamDesc)]


HANDLER = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t, ctypes.c_void_p,
                           ctypes.c_void_p)

lib = ctypes.CDLL(os.environ["ICPSERVICE_DLL"])
lib.icp_last_error.restype = ctypes.c_char_p
lib.icp_method_signature.argtypes = [ctypes.POINTER(MethodDesc), ctypes.POINTER(ctypes.c_uint64)]
lib.icp_server_create.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
lib.icp_server_register_typed.argtypes = [ctypes.c_void_p, ctypes.POINTER(MethodDesc), HANDLER, ctypes.c_void_p]
lib.icp_server_start.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.icp_server_endpoint.argtypes = [ctypes.c_void_p]
lib.icp_server_endpoint.restype = ctypes.c_char_p
lib.icp_reply_set.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
lib.icp_reply_error.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
lib.icp_client_connect.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)]
lib.icp_client_call.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t,
                                ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)), ctypes.POINTER(ctypes.c_size_t),
                                ctypes.c_int]
lib.icp_buffer_free.argtypes = [ctypes.POINTER(ctypes.c_uint8)]


def check(status):
    if status != ICP_OK:
        raise RuntimeError(f"icpservice error {status}: {lib.icp_last_error().decode()}")


# int Measure(int channel, ref double gain, out string unit)
_PARAMS = (ParamDesc * 3)(ParamDesc(b"channel", ICP_T_I32, None, None, ICP_DIR_IN, 0, 0),
                          ParamDesc(b"gain", ICP_T_F64, None, None, ICP_DIR_INOUT, 0, 0),
                          ParamDesc(b"unit", ICP_T_STRING, None, None, ICP_DIR_OUT, 0, 0))
MEASURE = MethodDesc(ctypes.sizeof(MethodDesc), b"Measure", 1, _PARAMS, 3,
                     ParamDesc(b"", ICP_T_I32, None, None, ICP_DIR_OUT, 0, 0))
_sig = ctypes.c_uint64()
check(lib.icp_method_signature(ctypes.byref(MEASURE), ctypes.byref(_sig)))
SIG = _sig.value

# ---- server --------------------------------------------------------------------------


@HANDLER
def on_measure(req, req_len, reply, _user):
    try:
        args = msgpack.unpackb(ctypes.string_at(req, req_len))["a"]
        out = msgpack.packb({"r": 0, "o": [args[1] * 1.1, "mV"]})
        return lib.icp_reply_set(reply, out, len(out))
    except Exception as ex:  # never let an exception reach the DLL
        lib.icp_reply_error(reply, str(ex).encode())
        return ICP_OK


def run_server(endpoint):
    server = ctypes.c_void_p()
    check(lib.icp_server_create(endpoint.encode(), None, ctypes.byref(server)))
    check(lib.icp_server_register_typed(server, ctypes.byref(MEASURE), on_measure, None))
    check(lib.icp_server_start(server, 0))
    print(f"READY py {lib.icp_server_endpoint(server).decode()}", flush=True)
    while True:
        time.sleep(3600)  # stopped by the runner


# ---- client --------------------------------------------------------------------------

def connect(endpoint):
    deadline = time.monotonic() + 15
    client = ctypes.c_void_p()
    while lib.icp_client_connect(endpoint.encode(), None, 2000, ctypes.byref(client)) != ICP_OK:
        if time.monotonic() > deadline:
            raise RuntimeError(f"no server at {endpoint}: {lib.icp_last_error().decode()}")
        time.sleep(0.05)
    return client


def measure(client, channel, gain):
    req = msgpack.packb({"sig": SIG, "a": [channel, gain]})
    resp = ctypes.POINTER(ctypes.c_uint8)()
    n = ctypes.c_size_t()
    check(lib.icp_client_call(client, b"Measure", req, len(req), ctypes.byref(resp), ctypes.byref(n), 5000))
    try:
        reply = msgpack.unpackb(ctypes.string_at(resp, n.value))
    finally:
        lib.icp_buffer_free(resp)
    new_gain, unit = reply["o"]
    return reply["r"], new_gain, unit


def run_client(endpoint, iterations):
    client = connect(endpoint)
    code, new_gain, unit = measure(client, 1, 2.0)
    ok = code == 0 and abs(new_gain - 2.2) < 1e-9 and unit == "mV"
    us = []
    for _ in range(iterations):
        t0 = time.perf_counter()
        measure(client, 1, 2.0)
        us.append((time.perf_counter() - t0) * 1e6)
    us.sort()

    def pct(p):
        return us[int(p * (len(us) - 1))] if us else 0.0

    print(f"RESULT lang=py ok={int(ok)} p50_us={pct(0.50):.1f} p99_us={pct(0.99):.1f}", flush=True)
    return 0 if ok else 1


def main(argv):
    if len(argv) < 3:
        print("usage: icp_bench.py server|client <endpoint> [iterations]", file=sys.stderr)
        return 2
    mode, endpoint = argv[1], argv[2]
    try:
        if mode == "server":
            return run_server(endpoint)
        return run_client(endpoint, int(argv[3]) if len(argv) > 3 else 2000)
    except Exception as ex:
        print(f"ERROR py: {ex}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
