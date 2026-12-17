"""Python binding for icpservice (ctypes): call C#, C++ and Python functions across processes.

Byte-level API (requests and replies are MessagePack payloads):

    import icpservice as icp

    icp.serve_raw("Echo", lambda request: request)
    icp.listen("tcp://127.0.0.1:5555")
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
    Type,
    call_raw,
    configure,
    listen,
    listen_endpoint,
    serve_raw,
    set_logger,
    shutdown,
)
from ._native import library_path
from ._native import last_error as _last_error
from ._native import lib as _lib

__all__ = [
    "DEFAULT_TIMEOUT", "Client", "Direction", "Handler", "IcpError", "LogLevel", "MethodDescription",
    "Param", "PassMode", "RemoteError", "Server", "Status", "Type", "call_raw", "configure", "last_error",
    "library_path", "listen", "listen_endpoint", "serve_raw", "set_logger", "shutdown", "version",
]


def version() -> str:
    """Version of the loaded library, for example '0.1.0'."""
    return _lib().icp_version().decode("utf-8")


def last_error() -> str:
    """Last error reported by the library on the calling thread, or ''."""
    return _last_error()
