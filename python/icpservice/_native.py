"""ctypes declarations of icpservice.h: all 45 functions. Internal to the binding."""

from __future__ import annotations

import ctypes
import os
import sys
from ctypes import POINTER, c_char_p, c_int, c_size_t, c_uint8, c_uint32, c_uint64, c_void_p
from pathlib import Path

LIB_NAME = "icpservice.dll" if sys.platform == "win32" else "libicpservice.so"


def library_path() -> str:
    """Path of the icpservice library that this package loads.

    1. the path in the ICPSERVICE_DLL environment variable (used by the tests);
    2. the library next to this package (how the wheel ships it).
    """
    override = os.environ.get("ICPSERVICE_DLL")
    if override:
        return override
    return str(Path(__file__).with_name(LIB_NAME))


class ParamDesc(ctypes.Structure):
    """icp_param_desc (the enum fields are int32_t in C)."""

    _fields_ = [
        ("name", c_char_p),
        ("type", ctypes.c_int32),
        ("type_name", c_char_p),
        ("type_text", c_char_p),
        ("dir", ctypes.c_int32),
        ("pass_mode", ctypes.c_int32),
        ("optional", ctypes.c_int32),
    ]


class TlsConfig(ctypes.Structure):
    """icp_tls_config (Phase 5)."""

    _fields_ = [
        ("struct_size", c_uint32),
        ("ca_file", c_char_p),
        ("cert_file", c_char_p),
        ("key_file", c_char_p),
        ("key_password", c_char_p),
        ("crl_file", c_char_p),
        ("peers", c_char_p),
    ]


class MethodDesc(ctypes.Structure):
    """icp_method_desc."""

    _fields_ = [
        ("struct_size", c_uint32),
        ("method", c_char_p),
        ("version", c_uint32),
        ("params", POINTER(ParamDesc)),
        ("param_count", c_size_t),
        ("result", ParamDesc),
    ]


# int handler(const uint8_t* req, size_t len, icp_reply* reply, void* user_data)
HANDLER = ctypes.CFUNCTYPE(c_int, POINTER(c_uint8), c_size_t, c_void_p, c_void_p)
# void on_result(int status, const uint8_t* data, size_t len, void* user_data)
RESULT_CB = ctypes.CFUNCTYPE(None, c_int, POINTER(c_uint8), c_size_t, c_void_p)
# void log(int level, const char* msg, void* user_data)
LOG_CB = ctypes.CFUNCTYPE(None, c_int, c_char_p, c_void_p)
# void (*icp_cancel_cb)(int cancelled, void* user_data)
CANCEL_CB = ctypes.CFUNCTYPE(None, c_int, c_void_p)
# int (*icp_object_handler)(void* object, const char* method, const uint8_t* req, size_t len, icp_reply* reply)
OBJECT_HANDLER = ctypes.CFUNCTYPE(c_int, c_void_p, c_char_p, POINTER(c_uint8), c_size_t, c_void_p)
# void (*icp_object_free)(void* object)
OBJECT_FREE = ctypes.CFUNCTYPE(None, c_void_p)
# void (*icp_event_cb)(const char* topic, const uint8_t* data, size_t len, uint64_t dropped, void* user_data)
EVENT_CB = ctypes.CFUNCTYPE(None, c_char_p, POINTER(c_uint8), c_size_t, c_uint64, c_void_p)

_SIGNATURES = {
    # basics
    "icp_version": ([], c_char_p),
    "icp_last_error": ([], c_char_p),
    "icp_set_logger": ([LOG_CB, c_int, c_void_p], None),
    "icp_buffer_free": ([POINTER(c_uint8)], None),
    # server
    "icp_server_create": ([c_char_p, c_char_p, POINTER(c_void_p)], c_int),
    "icp_server_register": ([c_void_p, c_char_p, HANDLER, c_void_p], c_int),
    "icp_server_start": ([c_void_p, c_int], c_int),
    "icp_server_endpoint": ([c_void_p], c_char_p),
    "icp_server_stop": ([c_void_p], c_int),
    "icp_server_destroy": ([c_void_p], None),
    "icp_reply_set": ([c_void_p, c_char_p, c_size_t], c_int),
    "icp_reply_error": ([c_void_p, c_char_p], c_int),
    "icp_reply_defer": ([c_void_p, POINTER(c_void_p)], c_int),
    # client
    "icp_client_connect": ([c_char_p, c_char_p, c_int, POINTER(c_void_p)], c_int),
    "icp_client_call": ([c_void_p, c_char_p, c_char_p, c_size_t, POINTER(POINTER(c_uint8)),
                         POINTER(c_size_t), c_int], c_int),
    "icp_client_call_async": ([c_void_p, c_char_p, c_char_p, c_size_t, c_int, RESULT_CB, c_void_p], c_int),
    "icp_client_notify": ([c_void_p, c_char_p, c_char_p, c_size_t], c_int),
    "icp_client_destroy": ([c_void_p], None),
    # one-line calls
    "icp_call": ([c_char_p, c_char_p, c_char_p, c_size_t, c_int, RESULT_CB, c_void_p], c_int),
    "icp_call_async": ([c_char_p, c_char_p, c_char_p, c_size_t, c_int, RESULT_CB, c_void_p], c_int),
    "icp_serve": ([c_char_p, HANDLER, c_void_p], c_int),
    "icp_listen": ([c_char_p, c_int], c_int),
    "icp_listen_endpoint": ([], c_char_p),
    "icp_configure": ([c_char_p], c_int),
    "icp_shutdown": ([], None),
    "icp_set_heartbeat": ([c_int, c_int], c_int),
    # call chaining
    "icp_context_get": ([], c_void_p),
    "icp_context_set": ([c_void_p], None),
    "icp_context_free": ([c_void_p], None),
    "icp_context_info": ([c_void_p, c_char_p, c_size_t, POINTER(c_int), POINTER(c_int)], c_int),
    "icp_context_create": ([c_int], c_void_p),
    "icp_context_cancel": ([c_void_p], c_int),
    "icp_context_cancelled": ([c_void_p], c_int),
    "icp_context_on_cancel": ([c_void_p, CANCEL_CB, c_void_p], c_int),
    # remote objects
    "icp_object_export": ([c_void_p, c_void_p, OBJECT_HANDLER, OBJECT_FREE, POINTER(c_uint64)], c_int),
    "icp_server_revoke": ([c_void_p, c_uint64], c_int),
    "icp_server_set_object_grace": ([c_void_p, c_int], c_int),
    "icp_server_object_count": ([c_void_p], c_int),
    # events
    "icp_server_publish": ([c_void_p, c_char_p, c_char_p, c_size_t], c_int),
    "icp_client_subscribe": ([c_void_p, c_char_p, EVENT_CB, c_void_p], c_int),
    "icp_client_unsubscribe": ([c_void_p, c_char_p], c_int),
    # pipe access
    "icp_server_set_pipe_access": ([c_void_p, c_char_p], c_int),
    # TLS
    "icp_server_set_tls": ([c_void_p, POINTER(TlsConfig)], c_int),
    "icp_client_connect_tls": ([c_char_p, POINTER(TlsConfig), c_char_p, c_int, POINTER(c_void_p)], c_int),
    "icp_set_tls": ([POINTER(TlsConfig)], c_int),
    # callers and permissions
    "icp_context_caller": ([c_void_p, c_char_p, c_size_t, c_char_p, c_size_t], c_int),
    "icp_server_allow": ([c_void_p, c_char_p, c_char_p], c_int),
    "icp_allow": ([c_char_p, c_char_p], c_int),
    "icp_set_require_tls": ([c_int], c_int),
    # typed methods
    "icp_method_signature": ([POINTER(MethodDesc), POINTER(c_uint64)], c_int),
    "icp_server_register_typed": ([c_void_p, POINTER(MethodDesc), HANDLER, c_void_p], c_int),
    "icp_serve_typed": ([POINTER(MethodDesc), HANDLER, c_void_p], c_int),
}

_lib: ctypes.CDLL | None = None


def lib() -> ctypes.CDLL:
    """The loaded library, with argument and result types set (loaded on first use)."""
    global _lib
    if _lib is None:
        if sys.maxsize <= 2**32:
            raise ImportError("icpservice needs 64-bit Python: the library is built for x64")
        path = library_path()
        if not Path(path).is_file():
            raise ImportError(f"{LIB_NAME} not found at {path}; set ICPSERVICE_DLL or install the wheel")
        loaded = ctypes.CDLL(path)  # CDLL releases the GIL during every call
        for name, (argtypes, restype) in _SIGNATURES.items():
            fn = getattr(loaded, name)
            fn.argtypes = argtypes
            fn.restype = restype
        _lib = loaded
    return _lib


def last_error() -> str:
    return (lib().icp_last_error() or b"").decode("utf-8", "replace")


def utf8(text: str | None) -> bytes | None:
    return None if text is None else text.encode("utf-8")


def as_bytes(data: bytes | bytearray | memoryview | None) -> bytes:
    """Request payloads as bytes (c_char_p passes a bytes object without copying)."""
    if data is None:
        return b""
    return data if isinstance(data, bytes) else bytes(data)


def timeout_ms(timeout: float | None) -> int:
    """Seconds (None: no limit) to the C interface's milliseconds (negative: no limit)."""
    if timeout is None:
        return -1
    if timeout < 0:
        raise ValueError("timeout must be >= 0 seconds, or None for no limit")
    return min(int(round(timeout * 1000)), 2**31 - 1)
