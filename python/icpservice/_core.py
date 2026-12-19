"""Core of the Python binding: the whole C interface at byte level.

Requests and replies are bytes (MessagePack payloads); the typed API builds on this.
"""

from __future__ import annotations

import asyncio
import atexit
import collections
import contextvars
import ctypes
import inspect
import itertools
import os
import threading
import weakref
from concurrent.futures import Future, InvalidStateError
from dataclasses import dataclass, field
from enum import IntEnum
from typing import Any, Callable, Sequence, Union

from . import _native
from ._native import TlsConfig, as_bytes, last_error, lib, timeout_ms, utf8

DEFAULT_TIMEOUT = 5.0
"""Default timeout of calls and connecting, in seconds."""

# ---- status codes and errors ----------------------------------------------------------


class Status(IntEnum):
    """Status codes of icpservice.h (icp_status), with the same numbers."""

    OK = 0
    INVALID_ARG = 1
    TIMEOUT = 2
    NOT_FOUND = 3
    DISCONNECTED = 4
    REMOTE = 5
    PROTOCOL = 6
    AUTH = 7
    STATE = 8
    BUSY = 9
    CANCELLED = 10
    INTERNAL = 99


class IcpError(Exception):
    """Any failure reported by icpservice; ``status`` says what kind, the message is the
    library's error text."""

    def __init__(self, status: int, message: str = ""):
        try:
            self.status: Status | int = Status(status)
        except ValueError:
            self.status = status
        name = self.status.name if isinstance(self.status, Status) else str(status)
        super().__init__(message or f"icpservice error {name}")

    @property
    def message(self) -> str:
        return str(self)


class RemoteError(IcpError):
    """The remote handler reported an error (it raised, or replied with an error);
    the message is its text. ``status`` is always Status.REMOTE."""

    def __init__(self, message: str = ""):
        super().__init__(Status.REMOTE, message)


def _error(status: int, text: str | None = None) -> IcpError:
    if text is None:
        text = last_error()
    return RemoteError(text) if status == Status.REMOTE else IcpError(status, text)


def _check(status: int) -> None:
    """Raises unless status is ICP_OK. Call right after the native function, on the same
    thread, so the error text belongs to it."""
    if status != 0:
        raise _error(status)


# ---- typed method descriptions ----------------------------------------------------------


class Type(IntEnum):
    """Wire types (icp_type)."""

    VOID = 0
    BOOL = 1
    I32 = 2
    I64 = 3
    U64 = 4
    F64 = 5
    STRING = 6
    BYTES = 7
    ARRAY = 8
    MAP = 9
    STRUCT = 10
    OBJECT = 11


class Direction(IntEnum):
    """Parameter direction (icp_param_dir)."""

    IN = 0
    OUT = 1
    INOUT = 2


class PassMode(IntEnum):
    """How a parameter travels (icp_pass_mode); only VALUE is accepted for now."""

    VALUE = 0
    REMOTE_REF = 1
    SHARED_BUFFER = 2
    CALLBACK = 3


@dataclass(frozen=True)
class Param:
    """One parameter of a typed method (icp_param_desc). The name is not part of the
    signature; ``type_name`` names structs and objects, the same in every language;
    ``type_text`` is the full wire type, required for arrays and maps
    ("array<f64>", "map<string,array<i64>>", "array<struct:MoveResult>")."""

    name: str
    type: Type
    direction: Direction = Direction.IN
    type_name: str | None = None
    type_text: str | None = None
    pass_mode: PassMode = PassMode.VALUE
    optional: bool = False


class MethodDescription:
    """Name, version, parameters and result of a typed method (icp_method_desc). The
    library derives the signature hash from it; servers reject callers whose hash differs.

        Measure = MethodDescription("Measure", 1, Type.I32, [
            Param("channel", Type.I32),
            Param("gain", Type.F64, Direction.INOUT),
            Param("unit", Type.STRING, Direction.OUT),
        ])
    """

    def __init__(self, name: str, version: int, result: Type | Param, params: Sequence[Param] = ()):
        if not name:
            raise ValueError("method name must not be empty")
        self.name = name
        self.version = version
        self.result = result if isinstance(result, Param) else Param("", Type(result), Direction.OUT)
        self.params: tuple[Param, ...] = tuple(params)
        self._signature: int | None = None

    def _native(self) -> tuple[_native.MethodDesc, list]:
        """The C description; the second item keeps the memory it points to alive."""

        def param(p: Param) -> _native.ParamDesc:
            return _native.ParamDesc(utf8(p.name or ""), int(p.type), utf8(p.type_name), utf8(p.type_text),
                                     int(p.direction), int(p.pass_mode), 1 if p.optional else 0)

        params = (_native.ParamDesc * max(1, len(self.params)))(*[param(p) for p in self.params])
        desc = _native.MethodDesc(ctypes.sizeof(_native.MethodDesc), utf8(self.name), self.version,
                                  params, len(self.params), param(self.result))
        return desc, [params]

    @property
    def signature(self) -> int:
        """Signature hash (FNV-1a 64), computed by the library; callers send it as "sig".
        Raises IcpError for an invalid description."""
        if self._signature is None:
            desc, keep = self._native()
            out = ctypes.c_uint64()
            _check(lib().icp_method_signature(ctypes.byref(desc), ctypes.byref(out)))
            del keep
            self._signature = out.value
        return self._signature

    def __repr__(self) -> str:
        return f"MethodDescription({self.name!r}@{self.version})"


# ---- handlers -----------------------------------------------------------------------------

Handler = Callable[[bytes], Union[bytes, bytearray, memoryview, None]]
"""A byte-level handler: request payload in, reply payload out (None: empty reply).
An exception is sent to the caller as RemoteError. Runs on a library worker thread.
A handler that returns an awaitable (an ``async def`` handler) is asynchronous: the
worker is free at once, the awaitable runs on the event loop (see set_event_loop) and
its result is the reply."""

_DEFAULT_SERVER_ID = -1
_tls = threading.local()            # per thread: running server id, call_raw result
_handlers: dict[int, tuple[Handler, int]] = {}   # user_data key -> (handler, server id)
_keys = itertools.count(1)
_server_ids = itertools.count(1)
_handlers_lock = threading.Lock()


def _pin(handler: Handler, server_id: int) -> int:
    if not callable(handler):
        raise TypeError("handler must be callable")
    key = next(_keys)
    with _handlers_lock:
        _handlers[key] = (handler, server_id)
    return key


def _unpin(keys: Sequence[int]) -> None:
    with _handlers_lock:
        for key in keys:
            _handlers.pop(key, None)


def _exception_text(ex: BaseException) -> str:
    return str(ex) or type(ex).__name__


# ---- asynchronous handlers: the event loop --------------------------------------------------

_loop_lock = threading.Lock()
_user_loop: asyncio.AbstractEventLoop | None = None
_own_loop: asyncio.AbstractEventLoop | None = None


def set_event_loop(loop: asyncio.AbstractEventLoop | None) -> None:
    """Run asynchronous handlers on ``loop`` (for example the running loop of an asyncio
    application: ``icp.set_event_loop(asyncio.get_running_loop())``). None: on a loop the
    library runs on its own thread (the default)."""
    global _user_loop
    with _loop_lock:
        _user_loop = loop


def _event_loop() -> asyncio.AbstractEventLoop:
    global _own_loop
    with _loop_lock:
        if _user_loop is not None and not _user_loop.is_closed():
            return _user_loop
        if _own_loop is None:
            loop = asyncio.new_event_loop()
            threading.Thread(target=loop.run_forever, name="icp-asyncio", daemon=True).start()
            _own_loop = loop
        return _own_loop


async def _await(awaitable, chain: "_ChainRef | None", slot: "_ReplySlot"):
    if chain is not None:
        _chain.set(chain)   # this task's own context: the handler's awaits keep it
    _slot.set(slot)         # objects in the result are exported through the deferred reply
    return await awaitable


def _finish(slot: "_ReplySlot", future) -> None:
    """Send a deferred reply from the handler's finished future, exactly once."""
    slot.close()   # no exports through a sent reply
    deferred = slot.reply
    try:
        if future.cancelled():
            raise asyncio.CancelledError("the handler was cancelled")
        ex = future.exception()
        if ex is None:
            data = as_bytes(future.result() or b"")
            if lib().icp_reply_set(deferred, data, len(data)) == 0:
                return
            text = last_error()   # e.g. reply too large: the handle is still ours
        else:
            text = _exception_text(ex)
        lib().icp_reply_error(deferred, utf8(text))
    except BaseException as ex:  # noqa: BLE001 - runs on the event loop
        lib().icp_reply_error(deferred, utf8(_exception_text(ex)))


def _defer_to_loop(awaitable, reply, chain: "_ChainRef | None", server_id: int) -> None:
    deferred = ctypes.c_void_p()
    if lib().icp_reply_defer(reply, ctypes.byref(deferred)) != 0:
        if inspect.iscoroutine(awaitable):
            awaitable.close()   # never awaited
        raise IcpError(Status.INTERNAL, last_error())
    handle = deferred.value
    slot = _ReplySlot(handle, server_id)
    try:
        future = asyncio.run_coroutine_threadsafe(_await(awaitable, chain, slot), _event_loop())
    except BaseException as ex:  # noqa: BLE001 - e.g. the loop is closed
        if inspect.iscoroutine(awaitable):
            awaitable.close()
        lib().icp_reply_error(handle, utf8(_exception_text(ex)))
        return
    if chain is not None:   # the task is cancelled with the request's chain
        key = next(_cancel_keys)
        with _cancel_lock:
            _cancel_tasks[key] = future
        if lib().icp_context_on_cancel(chain.ptr, _on_cancel, key) != 0:
            with _cancel_lock:
                _cancel_tasks.pop(key, None)
    future.add_done_callback(lambda f: _finish(slot, f))


_cancel_lock = threading.Lock()
_cancel_keys = itertools.count(1)
_cancel_tasks: dict[int, Future] = {}   # running async handlers, by on_cancel user_data


@_native.CANCEL_CB
def _on_cancel(cancelled, user_data):
    # Exactly once per registration, on a DLL callback thread.
    with _cancel_lock:
        future = _cancel_tasks.pop(user_data, None)
    if future is not None and cancelled:
        try:
            future.cancel()   # cancels the handler's task on its event loop
        except BaseException:  # noqa: BLE001 - nothing may escape into the DLL
            pass


@_native.HANDLER
def _on_request(req, length, reply, user_data):
    # The native entry point of every registered Python handler. Nothing may raise out of it.
    try:
        handler, server_id = _handlers[user_data]
        return _run(handler, server_id, ctypes.string_at(req, length) if length else b"", reply)
    except BaseException as ex:  # noqa: BLE001 - must not cross into native code
        _reply_error(reply, ex)
        return 0


def _reply_error(reply, ex: BaseException) -> None:
    try:
        lib().icp_reply_error(reply, utf8(_exception_text(ex)))
    except BaseException:  # noqa: BLE001
        pass


def _run(handler: Handler, server_id: int, request: bytes, reply) -> int:
    """Runs a handler and replies: a registered method, or a method of a remote object.
    Raises when the reply is still to be sent with icp_reply_error."""
    previous = getattr(_tls, "server", 0)
    _tls.server = server_id
    chain = _ChainRef.of_thread()
    slot = _ReplySlot(reply, server_id)   # objects in the result are exported through 'reply'
    token = _chain.set(chain)
    slot_token = _slot.set(slot)
    try:
        result = handler(request)
    finally:
        slot.close()
        _slot.reset(slot_token)
        _chain.reset(token)
        _tls.server = previous
    if inspect.isawaitable(result):
        _defer_to_loop(result, reply, chain, server_id)
        return 0
    if result:
        data = as_bytes(result)
        if lib().icp_reply_set(reply, data, len(data)) != 0:   # e.g. reply too large
            lib().icp_reply_error(reply, utf8(last_error()))
    return 0   # ICP_OK without a reply: empty result


# ---- remote objects: the reply a result is exported through (see _objects.py) -------------


class _ReplySlot:
    """The reply of the running handler, open for exports until the reply is sent."""

    __slots__ = ("reply", "server_id", "open", "lock")

    def __init__(self, reply: int, server_id: int):
        self.reply, self.server_id, self.open, self.lock = reply, server_id, True, threading.Lock()

    def close(self) -> None:
        with self.lock:
            self.open = False


# The reply of the running handler; flows with its asyncio task.
_slot: contextvars.ContextVar[_ReplySlot | None] = contextvars.ContextVar("icp_reply_slot", default=None)


class _Exporting:
    """Set only while a handler's result is encoded: an icp.Object in it is exported through
    the handler's reply. Arguments of calls the handler makes never export objects."""

    __slots__ = ("previous",)

    def __enter__(self) -> None:
        self.previous = getattr(_tls, "encoding", None)
        _tls.encoding = _slot.get()

    def __exit__(self, *exc) -> None:
        _tls.encoding = self.previous


# ---- call chaining (Phase 3) -------------------------------------------------------------


class _ChainRef:
    """A reference to a call chain of the library (icp_context_get), freed with the object."""

    __slots__ = ("ptr",)

    def __init__(self, ptr: int):
        self.ptr = ptr

    @staticmethod
    def of_thread() -> "_ChainRef | None":
        ptr = lib().icp_context_get()
        return _ChainRef(ptr) if ptr else None

    def __del__(self) -> None:
        try:
            lib().icp_context_free(self.ptr)
        except BaseException:  # noqa: BLE001 - e.g. at interpreter exit
            pass


# The chain of the running handler; flows into the tasks it starts, like any ContextVar.
_chain: contextvars.ContextVar[_ChainRef | None] = contextvars.ContextVar("icp_chain", default=None)


class _InChain:
    """Around a native call: the chain of the calling code becomes the library's chain of
    this thread, which differs after an await (asyncio) or on a thread the code started."""

    __slots__ = ("previous", "active")

    def __enter__(self) -> None:
        chain = _chain.get()
        self.active = chain is not None
        if self.active:
            self.previous = lib().icp_context_get()
            lib().icp_context_set(chain.ptr)   # the library keeps its own reference

    def __exit__(self, *exc) -> None:
        if self.active:
            lib().icp_context_set(self.previous)
            lib().icp_context_free(self.previous)


@dataclass(frozen=True)
class Chain:
    """Where the running handler is in a call chain (see current_chain)."""

    trace: str
    """Trace ID made by the first call of the chain."""
    hop: int
    """Depth: 0 in the handler of a call from outside any handler, 1 one call deeper ..."""
    remaining: float | None
    """Seconds left before the chain's deadline when this was read; None: no deadline."""
    caller: str = ""
    """The verified name of the caller of the request (Phase 5): the name in its certificate
    over tls://, its Windows account over pipe:// ("PC1\\alice"), "" over tcp://."""
    origin: str = ""
    """The first caller of the chain, as the callers in between report it: for logs and
    diagnostics, never for decisions (only as trustworthy as those servers)."""
    _ref: "_ChainRef" = field(repr=False, compare=False, default=None)  # type: ignore[assignment]

    @property
    def cancelled(self) -> bool:
        """True once the chain is cancelled: by its caller, because its deadline passed,
        its caller's connection closed or its server is stopping. A synchronous handler
        checks it and stops; an async handler's task is cancelled for it."""
        return self._ref is not None and lib().icp_context_cancelled(self._ref.ptr) == 1


def current_chain() -> Chain | None:
    """The call chain of the running handler, or None outside handlers.

    A handler's calls continue its chain on their own: same trace ID, one hop deeper, and
    a timeout cut to the time left. A call deeper than 8 hops raises IcpError (STATE); a
    call when no time is left raises IcpError (TIMEOUT) at once. The chain flows into
    tasks and threads started with the handler's context (asyncio tasks,
    contextvars.copy_context().run), and an error the handler passes on shows where it
    came from: "Inspect \u2190 Detect: model not loaded"."""
    chain = _chain.get()
    ref = chain if chain is not None else _ChainRef.of_thread()
    if ref is None:
        return None
    trace = ctypes.create_string_buffer(128)
    remaining, hop = ctypes.c_int(), ctypes.c_int()
    _check(lib().icp_context_info(ref.ptr, trace, len(trace), ctypes.byref(remaining), ctypes.byref(hop)))
    caller, origin = ctypes.create_string_buffer(512), ctypes.create_string_buffer(512)
    _check(lib().icp_context_caller(ref.ptr, caller, len(caller), origin, len(origin)))
    return Chain(trace.value.decode("utf-8", "replace"), hop.value,
                 None if remaining.value < 0 else remaining.value / 1000,
                 caller.value.decode("utf-8", "replace"), origin.value.decode("utf-8", "replace"), ref)


# ---- handle lifetime ---------------------------------------------------------------------


class _Handle:
    """A native pointer that is destroyed once: after close() and when no call on another
    thread still uses it, so no function ever receives a freed pointer."""

    def __init__(self, ptr: int, destroy: Callable[[int], None], what: str):
        self._ptr = ptr
        self._destroy = destroy
        self._what = what
        self._lock = threading.Lock()
        self._users = 0
        self._closed = False

    def acquire(self) -> int:
        with self._lock:
            if self._closed:
                raise ValueError(f"{self._what} is closed")
            self._users += 1
            return self._ptr

    def release(self) -> None:
        with self._lock:
            self._users -= 1
            ptr = self._take_if_done()
        if ptr:
            self._destroy(ptr)

    def close(self) -> None:
        with self._lock:
            if self._closed:
                return
            self._closed = True
            ptr = self._take_if_done()
        if ptr:
            self._destroy(ptr)

    @property
    def closed(self) -> bool:
        return self._closed

    def _take_if_done(self) -> int:
        if self._closed and self._users == 0 and self._ptr:
            ptr, self._ptr = self._ptr, 0
            return ptr
        return 0


_live_servers: "weakref.WeakSet[Server]" = weakref.WeakSet()


class Server:
    """A server on one endpoint (level 2, icp_server_*): register methods, then start.

        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Echo", lambda req: req)
            server.start()
            print(server.endpoint)        # tcp://127.0.0.1:50123

    endpoint: "tcp://host:port" (port 0 picks a free port) or "pipe://Name" (Windows: this
    PC and the same user only). token: secret every client must present, or None.
    Keep a reference while it serves: close(), or garbage collection, stops it.
    """

    def __init__(self, endpoint: str, token: str | None = None):
        out = ctypes.c_void_p()
        _check(lib().icp_server_create(utf8(endpoint), utf8(token), ctypes.byref(out)))
        self._id = next(_server_ids)
        self._keys: list[int] = []
        self._handle = _Handle(out.value, self._make_destroy(self._id, self._keys), "server")
        _live_servers.add(self)

    @staticmethod
    def _make_destroy(server_id: int, keys: list[int]) -> Callable[[int], None]:
        def destroy(ptr: int) -> None:
            # icp_server_destroy waits for running handlers, so they can be dropped after
            # it. Inside one of this server's own handlers the library finishes the destroy
            # later on a helper thread: the handlers may still run until then, so they stay.
            deferred = getattr(_tls, "server", 0) == server_id
            lib().icp_server_destroy(ptr)
            if not deferred:
                _unpin(keys)

        return destroy

    def register_raw(self, method: str | MethodDescription, handler: Handler) -> None:
        """Register a byte-level handler before start(). With a MethodDescription the
        library checks the signature hash and the argument count before the handler runs:
        requests are {"sig": hash, "a": [...]}, the handler replies {"r": ..., "o": [...]}.
        A name can be registered once."""
        key = _pin(handler, self._id)
        ptr = self._handle.acquire()
        try:
            if isinstance(method, MethodDescription):
                desc, keep = method._native()
                status = lib().icp_server_register_typed(ptr, ctypes.byref(desc), _on_request, key)
                del keep
            else:
                status = lib().icp_server_register(ptr, utf8(method), _on_request, key)
            if status != 0:
                error = _error(status)
                _unpin([key])
                raise error
            self._keys.append(key)
        finally:
            self._handle.release()

    def register(self, name_or_method, fn=None):
        """Register a plain function or a typed method (icp.Method) before start(); directly
        or as a decorator, like icp.serve:

            server.register("Add", lambda a, b: a + b)

            @server.register(Measure)
            def measure(channel, gain): return 100 * channel * gain, gain, "mV"

            server.register(Device, MyDevice())   # every method of an @icp.interface class
        """
        from ._typed import _register

        return _register(name_or_method, fn, self.register_raw)

    def start(self, workers: int = 0) -> None:
        """Start listening with ``workers`` handler threads (0: the default, 2). A failed
        start, for example a port in use, may be retried."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_start(ptr, workers))
        finally:
            self._handle.release()

    @property
    def endpoint(self) -> str | None:
        """Actual endpoint after start(), with the chosen port; None before."""
        ptr = self._handle.acquire()
        try:
            ep = lib().icp_server_endpoint(ptr)
            return ep.decode("utf-8") if ep else None
        finally:
            self._handle.release()

    def stop(self) -> None:
        """Stop accepting, close connections, drop queued requests and wait for running
        handlers. A stopped server cannot be started again. Raises IcpError (STATE) inside
        one of its own handlers."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_stop(ptr))
        finally:
            self._handle.release()

    def revoke(self, object_id: int) -> None:
        """Free an exported object (icp.Object) now, whoever holds its lease, e.g. because
        its device was unplugged. Later calls on it fail with IcpError (NOT_FOUND); its
        on_free runs once the running calls on it have finished. IcpError (NOT_FOUND) if
        the server has no such object."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_revoke(ptr, object_id))
        finally:
            self._handle.release()

    @property
    def object_count(self) -> int:
        """The number of objects the server holds (for leak checks)."""
        ptr = self._handle.acquire()
        try:
            return lib().icp_server_object_count(ptr)
        finally:
            self._handle.release()

    def publish(self, topic: str, value: Any) -> None:
        """Send an event to every client subscribed to ``topic`` (``Client.subscribe``):
        ``server.publish("temp", 21.5)``. Never waits for subscribers; a slow one loses
        its oldest events and is told how many. IcpError (STATE) if the server is not
        running, (INVALID_ARG) for a bad topic."""
        from ._typed import pack

        self.publish_raw(topic, pack(value))

    def publish_raw(self, topic: str, data: bytes | bytearray | memoryview = b"") -> None:
        """publish() with the event's bytes, for your own serialization."""
        payload = as_bytes(data)
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_publish(ptr, utf8(topic), payload, len(payload)))
        finally:
            self._handle.release()

    def set_pipe_access(self, accounts: str | None) -> None:
        """Before start(), for a pipe:// server: also admit these accounts as clients
        (``r"BUILTIN\\Users;CONTOSO\\svc-icp"``), besides the server's own user and SYSTEM.
        They cannot create instances of the pipe, so they cannot pose as the server. A string
        starting with "D:" is a complete DACL (SDDL) that replaces the default. None or "":
        the default again. IcpError (INVALID_ARG) for an unknown account, invalid SDDL, a
        tcp:// server or off Windows; (STATE) once started."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_set_pipe_access(ptr, utf8(accounts)))
        finally:
            self._handle.release()

    def set_tls(self, tls: Tls) -> None:
        """Before start(), for a tls:// server: its certificate, and which clients it admits
        (tls.peers; None: any certificate of the CA). Reads the files now. IcpError
        (INVALID_ARG) for a server that is not tls:// or a file that cannot be used; (STATE)
        once started."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_set_tls(ptr, ctypes.byref(tls._native())))
        finally:
            self._handle.release()

    def allow(self, method: str, names: str | None) -> None:
        """Who may call the methods matching 'method' (Phase 5): a method name, a prefix ending
        in '*' ("Motion.*"), or "*" for every method without a more specific rule. 'names' lists
        verified caller names, comma-separated and compared without case ("pc-a, pc-b"); "*"
        admits any verified caller, "" nobody, None removes the rule. Methods without a rule are
        open to every connected client; callers a rule does not admit get IcpError (AUTH).
        Allowed at any time. IcpError (INVALID_ARG) for an invalid pattern."""
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_allow(ptr, utf8(method), utf8(names)))
        finally:
            self._handle.release()

    def set_object_grace(self, seconds: float) -> None:
        """How long a client's objects outlive its last connection (default 10 s); 0: they
        are freed when it closes. For connections that close after this call."""
        if seconds < 0:
            raise ValueError("the grace period must be >= 0 seconds")
        ptr = self._handle.acquire()
        try:
            _check(lib().icp_server_set_object_grace(ptr, min(round(seconds * 1000), 2**31 - 1)))
        finally:
            self._handle.release()

    def close(self) -> None:
        """Stop if needed and release the server. Allowed inside one of its own handlers:
        the release then completes after that handler returns. Idempotent."""
        self._handle.close()

    @property
    def closed(self) -> bool:
        return self._handle.closed

    def __enter__(self) -> "Server":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __del__(self) -> None:
        handle = getattr(self, "_handle", None)
        if handle is not None:
            try:
                handle.close()
            except Exception:  # noqa: BLE001 - interpreter shutting down
                pass


# ---- asynchronous calls ------------------------------------------------------------------

_async_lock = threading.Lock()
_async_ids = itertools.count(1)
_async_calls: dict[int, Future] = {}   # calls in flight, by the user_data given to the DLL


@_native.RESULT_CB
def _on_async_result(status, data, length, user_data):
    # Runs exactly once per started call, on a DLL callback thread.
    with _async_lock:
        future = _async_calls.pop(user_data, None)
    if future is None:
        return
    try:
        if status == 0:
            future.set_result(ctypes.string_at(data, length) if length else b"")
        else:
            future.set_exception(_error(status, last_error()))
    except BaseException as ex:  # noqa: BLE001 - nothing may escape into the DLL
        if not future.done():
            future.set_exception(ex)


def _start_async(start: Callable[[int], int]) -> Future:
    """Start an asynchronous call; ``start(user_data)`` calls icp_*_async and returns its
    status. Every error, also one that stops the call from starting, comes from the future.

    The call runs in a context of its own (icp_context_create, in the caller's chain):
    ``future.cancel()`` (also cancelling an asyncio task that awaits it) cancels that
    context, so the call ends and its server is told."""
    future: Future = Future()   # left pending: cancel() works until the result is in
    context = _ChainRef(lib().icp_context_create(-1) or 0)
    if not context.ptr:
        raise MemoryError("icp_context_create failed")
    key = next(_async_ids)
    with _async_lock:
        _async_calls[key] = future
    previous = lib().icp_context_get()
    lib().icp_context_set(context.ptr)
    try:
        status = start(key)
    except BaseException:
        with _async_lock:
            _async_calls.pop(key, None)
        raise
    finally:
        lib().icp_context_set(previous)
        lib().icp_context_free(previous)
    if status != 0:
        with _async_lock:
            _async_calls.pop(key, None)
        future.set_exception(_error(status))
        return future

    def on_done(f: Future) -> None:
        if f.cancelled():
            with _async_lock:
                _async_calls.pop(key, None)
            lib().icp_context_cancel(context.ptr)

    future.add_done_callback(on_done)   # keeps 'context' until the call ends
    return future


def _then(future: Future, fn: Callable) -> Future:
    """A future with fn(result of future); exceptions pass through."""
    out: Future = Future()   # cancelling it cancels 'future'

    def done(f: Future) -> None:
        if f.cancelled():
            out.cancel()
            return
        try:
            result = fn(f.result())
        except BaseException as ex:  # noqa: BLE001
            _settle(out, ex)
            return
        _settle(out, None, result)

    future.add_done_callback(done)
    out.add_done_callback(lambda o: future.cancel() if o.cancelled() else None)
    return out


def _settle(future: Future, ex: BaseException | None, result: Any = None) -> None:
    """Complete 'future' unless it was cancelled meanwhile."""
    try:
        if ex is None:
            future.set_result(result)
        else:
            future.set_exception(ex)
    except InvalidStateError:   # cancelled
        pass


# ---- events (Phase 4) ---------------------------------------------------------------------

_MAX_ASYNC_EVENTS = 1000
_events_lock = threading.Lock()
_event_ids = itertools.count(1)
_event_callbacks: dict[int, Callable[[bytes, int], Any]] = {}   # by the user_data given to the DLL


@_native.EVENT_CB
def _on_event(_topic, data, length, dropped, user_data):
    # On a client's event thread. An exception propagates to ctypes, which reports it
    # through sys.unraisablehook; the next event still comes.
    with _events_lock:
        fn = _event_callbacks.get(user_data)
    if fn is not None:
        fn(ctypes.string_at(data, length) if length else b"", dropped)


def _takes_two(callback: Callable[..., Any]) -> bool:
    """Whether callback accepts (value, dropped)."""
    try:
        inspect.signature(callback).bind(None, 0)
        return True
    except (TypeError, ValueError):
        return False


def _make_client_destroy(event_keys: set[int]) -> Callable[[int], None]:
    def destroy(ptr: int) -> None:
        lib().icp_client_destroy(ptr)   # no event callback runs after it
        with _events_lock:
            for key in event_keys:
                _event_callbacks.pop(key, None)
            event_keys.clear()

    return destroy


class Subscription:
    """A subscription made with Client.subscribe. close() (or leaving ``with``)
    unsubscribes; when it returns the callback no longer runs, unless close() is called
    from that callback. Idempotent; closing the client closes it too."""

    def __init__(self, client: "Client", topic: str, key: int):
        self._client = client
        self.topic = topic
        self._key = key
        self._closed = False

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        client = self._client
        try:
            ptr = client._handle.acquire()
        except ValueError:   # the client is closed: its destroy unsubscribed
            return
        try:
            status = lib().icp_client_unsubscribe(ptr, utf8(self.topic))
        finally:
            client._handle.release()
        with _events_lock:
            _event_callbacks.pop(self._key, None)
            client._event_keys.discard(self._key)
        if status not in (0, Status.NOT_FOUND):
            raise _error(status)

    @property
    def closed(self) -> bool:
        return self._closed or self._client.closed

    def __enter__(self) -> "Subscription":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


@dataclass(frozen=True)
class Tls:
    """The certificate of this side of a tls:// connection (TLS 1.3, mutual; Phase 5): PEM
    files of the CA, this side's certificate and its key, made by tools/icpcert.py.

    ``peers``: names, as a list or separated by ';'. A server admits only these clients (None:
    any certificate of the CA); a client accepts only a server with one of these names (None:
    the host of the endpoint). ``crl``: the CA's revocation list, if any."""

    ca: str | os.PathLike
    cert: str | os.PathLike
    key: str | os.PathLike
    password: str | None = None
    crl: str | os.PathLike | None = None
    peers: str | Sequence[str] | None = None

    def _native(self) -> TlsConfig:
        def path(p):
            return None if p is None else os.fsencode(p)
        peers = self.peers if self.peers is None or isinstance(self.peers, str) else ";".join(self.peers)
        return TlsConfig(ctypes.sizeof(TlsConfig), path(self.ca), path(self.cert), path(self.key),
                         utf8(self.password), path(self.crl), utf8(peers))


def set_tls(tls: Tls | None) -> None:
    """The process's certificate for one-line calls to tls:// peers (each server is checked
    against the host of its endpoint) and a later listen() on a tls:// endpoint (admitting the
    clients in tls.peers). None removes it."""
    _check(lib().icp_set_tls(None if tls is None else ctypes.byref(tls._native())))


def allow(method: str, names: str | None) -> None:
    """Server.allow for the default server, before or after listen()."""
    _check(lib().icp_allow(utf8(method), utf8(names)))


def set_require_tls(on: bool) -> None:
    """True: plain tcp:// to or on an address that is not loopback is refused in this process
    with IcpError (INVALID_ARG), for servers at start and clients at connect. tls://, pipe://
    and loopback are not affected."""
    _check(lib().icp_set_require_tls(1 if on else 0))


class Client:
    """A connection to one server (level 2, icp_client_*). Thread-safe. Most programs use
    call_raw() (or the typed calls) instead, which keep connections in a pool.

        with Client("tcp://127.0.0.1:5555") as client:
            reply = client.call_raw("Echo", b"hello")

    For a tls:// endpoint pass this side's certificate: ``Client("tls://pc-b:5555", tls=Tls(...))``.
    IcpError (AUTH) when the server's certificate is not accepted or it refuses this one.
    """

    def __init__(self, endpoint: str, token: str | None = None, timeout: float | None = DEFAULT_TIMEOUT,
                 *, tls: Tls | None = None):
        out = ctypes.c_void_p()
        if tls is not None:
            _check(lib().icp_client_connect_tls(utf8(endpoint), ctypes.byref(tls._native()), utf8(token),
                                                timeout_ms(timeout), ctypes.byref(out)))
        else:
            _check(lib().icp_client_connect(utf8(endpoint), utf8(token), timeout_ms(timeout), ctypes.byref(out)))
        self._event_keys: set[int] = set()
        self._handle = _Handle(out.value, _make_client_destroy(self._event_keys), "client")
        self.timeout = timeout
        """Timeout of calls through this client, in seconds (None: no limit)."""

    def call_raw(self, method: str, request: bytes | bytearray | memoryview = b"",
                 timeout: float | None = ...) -> bytes:  # type: ignore[assignment]
        """Call a method with a request payload and return the reply payload. Blocks only
        the calling thread. Raises RemoteError if the handler failed, IcpError otherwise."""
        data = as_bytes(request)
        resp = ctypes.POINTER(ctypes.c_uint8)()
        length = ctypes.c_size_t()
        ms = timeout_ms(self.timeout if timeout is ... else timeout)
        ptr = self._handle.acquire()
        try:
            with _InChain():
                status = lib().icp_client_call(ptr, utf8(method), data, len(data), ctypes.byref(resp),
                                               ctypes.byref(length), ms)
            if status != 0:
                raise _error(status)
        finally:
            self._handle.release()
        try:
            return ctypes.string_at(resp, length.value) if length.value else b""
        finally:
            lib().icp_buffer_free(resp)

    def call(self, method: str, *args):
        """Call a plain function: ``client.call("Add", 2, 3)``. Returns the decoded result
        (None for a void function)."""
        from ._typed import _plain_result, pack

        return _plain_result(self.call_raw(method, pack(list(args))), method, self._source())

    def call_raw_async(self, method: str, request: bytes | bytearray | memoryview = b"",
                       timeout: float | None = ...) -> Future:  # type: ignore[assignment]
        """Asynchronous call_raw: returns a concurrent.futures.Future of the reply payload at
        once (``await asyncio.wrap_future(f)`` in asyncio code). Closing the client completes
        calls still running with IcpError (DISCONNECTED)."""
        data = as_bytes(request)
        ms = timeout_ms(self.timeout if timeout is ... else timeout)
        ptr = self._handle.acquire()
        try:
            with _InChain():
                return _start_async(lambda key: lib().icp_client_call_async(ptr, utf8(method), data, len(data),
                                                                            ms, _on_async_result, key))
        finally:
            self._handle.release()

    def call_async(self, method: str, *args) -> Future:
        """Asynchronous call: a Future of the decoded result."""
        from ._typed import _plain_result, pack

        source = self._source()
        return _then(self.call_raw_async(method, pack(list(args))), lambda reply: _plain_result(reply, method, source))

    def notify(self, method: str, *args) -> None:
        """One-way call of a plain function: no reply, no remote error."""
        from ._typed import pack

        self.notify_raw(method, pack(list(args)))

    def notify_raw(self, method: str, request: bytes | bytearray | memoryview = b"") -> None:
        """One-way call: returns once the request is queued; no reply, no remote error."""
        data = as_bytes(request)
        ptr = self._handle.acquire()
        try:
            with _InChain():
                _check(lib().icp_client_notify(ptr, utf8(method), data, len(data)))
        finally:
            self._handle.release()

    def subscribe(self, topic: str, callback: Callable[..., Any], raw: bool = False) -> "Subscription":
        """Receive the events the server publishes on ``topic``: ``callback(value)``, or
        ``callback(value, dropped)`` if it takes two arguments (events of the topic lost
        before this one, 0 normally). It runs on the client's event thread, one event at a
        time, in order; an exception in it is reported like any ctypes callback's and the
        next event still comes. raw: pass the event's bytes instead of the decoded value.
        Returns once the server confirmed. If the connection closes the client connects and
        subscribes again by itself. Close the returned Subscription (or use ``with``) to
        stop; closing the client stops all. IcpError (STATE) if already subscribed."""
        if raw:
            decode: Callable[[bytes], Any] = lambda data: data
        else:
            from ._typed import unpack as decode
        fn = (lambda data, dropped: callback(decode(data), dropped)) if _takes_two(callback) \
            else (lambda data, _dropped: callback(decode(data)))
        key = next(_event_ids)
        with _events_lock:
            _event_callbacks[key] = fn
        ptr = self._handle.acquire()
        try:
            status = lib().icp_client_subscribe(ptr, utf8(topic), _on_event, key)
            if status == 0:
                with _events_lock:
                    self._event_keys.add(key)
        finally:
            self._handle.release()
        if status != 0:
            with _events_lock:
                _event_callbacks.pop(key, None)
            raise _error(status)
        return Subscription(self, topic, key)

    async def events(self, topic: str, raw: bool = False):
        """The events of ``topic`` as an async iterator, on the running event loop:

            async for temp in client.events("temp"):
                show(temp)

        Leaving the loop unsubscribes. If the loop falls behind, at most 1000 events wait
        and the oldest are dropped."""
        loop = asyncio.get_running_loop()
        queue: "collections.deque[Any]" = collections.deque()
        ready = asyncio.Event()

        def put(value: Any) -> None:   # on the event loop
            if len(queue) >= _MAX_ASYNC_EVENTS:
                queue.popleft()
            queue.append(value)
            ready.set()

        def on_event(value: Any) -> None:   # on the client's event thread
            try:
                loop.call_soon_threadsafe(put, value)
            except RuntimeError:   # the loop is closed
                pass

        subscription = await loop.run_in_executor(None, lambda: self.subscribe(topic, on_event, raw))
        try:
            while True:
                while not queue:
                    ready.clear()
                    await ready.wait()
                yield queue.popleft()
        finally:
            subscription.close()

    def _source(self):
        """Where an icp.Ref in a reply calls: this client (which it keeps alive)."""
        from ._objects import RefSource

        return RefSource(None, self, self.timeout)

    def close(self) -> None:
        """Close the connection once no call is running on it. Idempotent."""
        self._handle.close()

    @property
    def closed(self) -> bool:
        return self._handle.closed

    def __enter__(self) -> "Client":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __del__(self) -> None:
        handle = getattr(self, "_handle", None)
        if handle is not None:
            try:
                handle.close()
            except Exception:  # noqa: BLE001
                pass


# ---- one-line calls and the default server ------------------------------------------------


@_native.RESULT_CB
def _on_result(status, data, length, _user_data):
    # icp_call runs this on the calling thread before it returns.
    try:
        if status == 0:
            _tls.result = ctypes.string_at(data, length) if length else b""
        else:
            _tls.error = last_error()
    except BaseException as ex:  # noqa: BLE001
        _tls.error = _exception_text(ex)


def call_raw(peer: str, method: str, request: bytes | bytearray | memoryview = b"",
             timeout: float | None = DEFAULT_TIMEOUT) -> bytes:
    """Call a method on a peer through the process-wide connection pool and return the
    reply payload. ``peer`` is an endpoint such as "tcp://pc-b:5555" (peer names come with
    the configuration file). ``timeout`` (seconds, None: no limit) covers connecting and the
    call. A call whose connection drops is not repeated: it raises IcpError (DISCONNECTED),
    since it may already have run."""
    data = as_bytes(request)
    _tls.result = None
    _tls.error = None
    with _InChain():
        status = lib().icp_call(utf8(peer), utf8(method), data, len(data), timeout_ms(timeout), _on_result, None)
    result, error = _tls.result, _tls.error
    _tls.result = _tls.error = None
    if status != 0:
        raise _error(status, error)
    return result if result is not None else b""


def call_raw_async(peer: str, method: str, request: bytes | bytearray | memoryview = b"",
                   timeout: float | None = DEFAULT_TIMEOUT) -> Future:
    """Asynchronous call_raw: returns a concurrent.futures.Future of the reply payload at
    once. A peer without an open connection is connected on a library thread."""
    data = as_bytes(request)
    ms = timeout_ms(timeout)
    with _InChain():
        return _start_async(lambda key: lib().icp_call_async(utf8(peer), utf8(method), data, len(data), ms,
                                                             _on_async_result, key))


_default_server_used = False


def serve_raw(method: str | MethodDescription, handler: Handler) -> None:
    """Serve a byte-level handler on the process-wide default server. Before listen() it
    waits for it; afterwards it is served at once. Handlers live as long as the process."""
    global _default_server_used
    key = _pin(handler, _DEFAULT_SERVER_ID)
    if isinstance(method, MethodDescription):
        desc, keep = method._native()
        status = lib().icp_serve_typed(ctypes.byref(desc), _on_request, key)
        del keep
    else:
        status = lib().icp_serve(utf8(method), _on_request, key)
    if status != 0:
        error = _error(status)
        _unpin([key])
        raise error
    _default_server_used = True


def listen(endpoint: str, workers: int = 0) -> None:
    """Start the default server, once per process (a failed listen may be retried). It
    requires no auth token yet: listen on 127.0.0.1, or use Server with a token to accept
    other PCs."""
    global _default_server_used
    _check(lib().icp_listen(utf8(endpoint), workers))
    _default_server_used = True


def listen_endpoint() -> str | None:
    """Actual endpoint of the default server, or None before listen()."""
    ep = lib().icp_listen_endpoint()
    return ep.decode("utf-8") if ep else None


def configure(config_path: str) -> None:
    """Load peer names, addresses and tokens from a configuration file.
    Not available before Phase 5: raises IcpError (STATE)."""
    _check(lib().icp_configure(utf8(config_path)))


def set_heartbeat(interval: float, timeout: float) -> None:
    """Heartbeats of connections opened after this call, one-line calls and Client alike,
    in seconds. An idle connection sends a heartbeat every `interval`; a connection that
    has received nothing for `timeout` is closed, and calls waiting on it fail at once with
    Status.DISCONNECTED. The next call opens a new connection; a call is never sent again
    by itself. Defaults: 1 and 3 s. set_heartbeat(0, 0) turns heartbeats off; otherwise
    0 < interval < timeout, or IcpError (INVALID_ARG)."""
    _check(lib().icp_set_heartbeat(round(interval * 1000), round(timeout * 1000)))


def shutdown() -> None:
    """Stop the default server and close pooled connections; one-line calls fail
    afterwards. Runs by itself at interpreter exit."""
    lib().icp_shutdown()


# ---- logging ---------------------------------------------------------------------------------


class LogLevel(IntEnum):
    DEBUG = 0
    INFO = 1
    WARN = 2
    ERROR = 3


_logger: Callable[[LogLevel, str], None] | None = None


@_native.LOG_CB
def _on_log(level, msg, _user_data):
    try:
        if _logger is not None:
            _logger(LogLevel(level), (msg or b"").decode("utf-8", "replace"))
    except BaseException:  # noqa: BLE001
        pass


def set_logger(logger: Callable[[LogLevel, str], None] | None, min_level: LogLevel = LogLevel.INFO) -> None:
    """Route library log messages at or above ``min_level`` to ``logger(level, text)``,
    which may run on any thread; None switches logging off. Exceptions are ignored."""
    global _logger
    _logger = logger
    lib().icp_set_logger(_on_log if logger is not None else _native.LOG_CB(), int(min_level), None)


# ---- interpreter exit -------------------------------------------------------------------------


def _at_exit() -> None:
    # Library threads must not call into Python while the interpreter finalizes: stop
    # every server (waits for running handlers) and the default server first.
    if _native._lib is None:
        return
    for server in list(_live_servers):
        try:
            server.close()
        except Exception:  # noqa: BLE001
            pass
    if _default_server_used:
        lib().icp_shutdown()
    set_logger(None)


atexit.register(_at_exit)
