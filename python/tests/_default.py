"""The process-wide default server, started once for every test module that needs it."""

import threading

import icpservice as icp

_lock = threading.Lock()
_endpoint = None


def endpoint() -> str:
    """Endpoint of the default server; listens on the first call."""
    global _endpoint
    with _lock:
        if _endpoint is None:
            icp.listen("tcp://127.0.0.1:0")
            _endpoint = icp.listen_endpoint()
        return _endpoint
