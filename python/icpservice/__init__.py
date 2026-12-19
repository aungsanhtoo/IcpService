"""Python binding for icpservice (ctypes): call C#, C++ and Python functions across processes.

Plain functions (arguments and result as MessagePack values, no definition needed):

    import icpservice as icp

    @icp.serve
    def Add(a, b):
        return a + b

    icp.listen("tcp://127.0.0.1:5555")
    icp.call("tcp://127.0.0.1:5555", "Add", 2, 3)          # 5

Typed methods with in, out and in/out parameters, shared by caller and server; out values
come back after the result, as a tuple:

    @icp.method(version=1)
    def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    @icp.serve(Measure)
    def measure(channel, gain):
        return 100 * channel * gain, gain, "mV"

    value, gain, unit = Measure.call("tcp://127.0.0.1:5555", 1, 2.0)

Asynchronous calls return a concurrent.futures.Future; in asyncio code, await acall:

    future = icp.call_async("tcp://127.0.0.1:5555", "Add", 2, 3)    # future.result() == 5
    total = await icp.acall("tcp://127.0.0.1:5555", "Add", 2, 3)
    value, gain, unit = await Measure.acall("tcp://127.0.0.1:5555", 1, 2.0)

Handlers may be ``async def``: the worker thread is free while they wait (for example
for a call to another service), and the reply is sent when they finish. They run on an
event loop of the library's own, or on yours after icp.set_event_loop(loop):

    @icp.serve
    async def Inspect(path):
        defects = await icp.acall(ai_peer, "Detect", path)
        return len(defects)

Interfaces: a class of method stubs, served by an object and called through a proxy:

    @icp.interface
    class Device:
        def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    icp.serve(Device, MyDevice())
    device = icp.proxy(Device, "tcp://127.0.0.1:5555")
    value, gain, unit = device.Measure(1, 2.0)

Remote objects: a handler returns an object that stays in the server; the caller gets an
icp.Ref and calls the object's methods. The object is freed when the reference is
released, or when its caller has gone (leases):

    @icp.serve
    def OpenCamera(index):
        return icp.Object(Camera(index))

    with icp.call("tcp://127.0.0.1:5555", "OpenCamera", 0) as cam:
        image = cam.call("Grab", 20)

Byte-level API (requests and replies are MessagePack payloads you build yourself):

    import icpservice as icp

    icp.serve_raw("Echo", lambda request: request)
    reply = icp.call_raw("tcp://127.0.0.1:5555", "Echo", b"hello")

    with icp.Server("tcp://127.0.0.1:0", token="secret") as server:
        server.register_raw("Echo", lambda request: request)
        server.start()
        with icp.Client(server.endpoint, token="secret") as client:
            client.call_raw("Echo", b"hi")

Errors raise IcpError (``status`` is a Status) or, for errors of the remote handler,
RemoteError. Timeouts are in seconds; None waits without limit.

The library is looked up in this order:
  1. the path in the ICPSERVICE_DLL environment variable (used by the tests);
  2. icpservice.dll (Windows) or libicpservice.so (Linux) next to this package.
"""

from __future__ import annotations

from ._core import (
    DEFAULT_TIMEOUT,
    Chain,
    Client,
    Direction,
    Handler,
    IcpError,
    LogLevel,
    MethodDescription,
    Param,
    PassMode,
    RemoteError,
    Server,
    Status,
    Subscription,
    Tls,
    Type,
    call_raw,
    call_raw_async,
    configure,
    current_chain,
    listen,
    listen_endpoint,
    serve_raw,
    set_event_loop,
    set_heartbeat,
    set_logger,
    set_tls,
    shutdown,
    allow,
    set_require_tls,
)
from ._objects import Object, Ref
from ._typed import (InOut, Method, Out, Peer, acall, call, call_async, f64, i32, i64, interface, method, pack,
                     proxy, serve, struct, u64, unpack)
from ._native import library_path
from ._native import last_error as _last_error
from ._native import lib as _lib

__all__ = [
    "DEFAULT_TIMEOUT", "Client", "InOut", "Method", "Out", "Peer", "acall", "call", "call_async", "call_raw_async", "f64", "i32", "i64", "interface", "method", "proxy",
    "pack", "serve", "struct", "u64", "unpack", "Direction", "Handler", "IcpError", "LogLevel", "MethodDescription",
    "Param", "PassMode", "RemoteError", "Server", "Status", "Type", "call_raw", "configure", "last_error",
    "Chain", "current_chain", "Object", "Ref", "Subscription", "Tls", "set_tls", "allow", "set_require_tls",
    "library_path", "listen", "listen_endpoint", "serve_raw", "set_event_loop", "set_heartbeat", "set_logger", "shutdown",
    "version",
]


def version() -> str:
    """Version of the loaded library, for example '0.1.0'."""
    return _lib().icp_version().decode("utf-8")


def last_error() -> str:
    """Last error reported by the library on the calling thread, or ''."""
    return _last_error()
