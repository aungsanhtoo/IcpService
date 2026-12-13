"""Python binding for icpservice.dll (ctypes).

Phase 0 skeleton: loads the DLL and reports its version. Calling and serving
functions (icp.call, icp.serve, proxies) follow in Phase 2.

The DLL is looked up in this order:
  1. the path in the ICPSERVICE_DLL environment variable (used by the tests);
  2. icpservice.dll next to this file (how the wheel ships it).
"""

from __future__ import annotations

import ctypes
import os
import sys
from pathlib import Path

__all__ = ["version", "last_error", "library_path"]

_lib: ctypes.CDLL | None = None


def library_path() -> str:
    """Path of the icpservice DLL that this package loads."""
    override = os.environ.get("ICPSERVICE_DLL")
    if override:
        return override
    return str(Path(__file__).with_name("icpservice.dll"))


def _load() -> ctypes.CDLL:
    global _lib
    if _lib is None:
        if sys.maxsize <= 2**32:
            raise ImportError("icpservice needs 64-bit Python: icpservice.dll is an x64 library")
        path = library_path()
        if not Path(path).is_file():
            raise ImportError(f"icpservice.dll not found at {path}; set ICPSERVICE_DLL or install the wheel")
        lib = ctypes.CDLL(path)  # CDLL releases the GIL during calls
        lib.icp_version.argtypes = []
        lib.icp_version.restype = ctypes.c_char_p
        lib.icp_last_error.argtypes = []
        lib.icp_last_error.restype = ctypes.c_char_p
        _lib = lib
    return _lib


def version() -> str:
    """Version of the loaded icpservice.dll, for example '0.0.1'."""
    return _load().icp_version().decode("utf-8")


def last_error() -> str:
    """Last error reported by the DLL on the calling thread, or ''."""
    return _load().icp_last_error().decode("utf-8")
