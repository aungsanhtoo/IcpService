"""Remote objects (Phase 3, task 6): a handler returns an object that stays in the server,
and the caller calls its methods through an icp.Ref.

    class Camera:
        def __init__(self, index): self.index = index
        def Grab(self, exposure_ms): return ...

    @icp.serve
    def OpenCamera(index):
        return icp.Object(Camera(index))

    with icp.call(peer, "OpenCamera", 0) as cam:    # an icp.Ref
        image = cam.call("Grab", 20)

Same wire conventions as icp.hpp and the C# binding: a reference travels as MessagePack
extension type 1 holding the object's ID (8 bytes, big-endian); a call on the object is a
call of the method "#<id as 16 hex digits>.<name>", and "#<id>.~" releases it.
"""

from __future__ import annotations

import asyncio
import ctypes
import itertools
import queue
import threading
from concurrent.futures import Future
from dataclasses import dataclass
from typing import Any, Callable

from . import _native
from ._core import (
    DEFAULT_TIMEOUT,
    Client,
    IcpError,
    Status,
    _error,
    _reply_error,
    _run,
    _then,
    _tls,
    call_raw,
    call_raw_async,
)
from ._native import lib

EXT_TYPE = 1
"""MessagePack extension type of an object reference."""


class Object:
    """An object to return from a handler: it stays in the server, and the caller gets an
    icp.Ref to call its public methods (names not starting with "_", and not the close()
    that frees it) by name, with the
    arguments of a plain function. Methods may be ``async def``, and may return further
    icp.Objects. Calls may run at the same time: the object must be thread-safe.

        @server.register("OpenCamera")
        def open_camera(index):
            return icp.Object(Camera(index))

    The object is leased to the calling client: it lives while that client is connected
    (and for a grace period after, see Server.set_object_grace), and is freed when the
    caller releases it, the server revokes it or stops. Then ``on_free()`` runs, once, after
    the last call on the object has finished; without on_free, ``target.close()`` runs if
    the object has one. Return it as the result of a handler, or as part of the result.
    """

    __slots__ = ("target", "on_free")

    def __init__(self, target: Any, on_free: Callable[[], Any] | None = None):
        if target is None:
            raise TypeError("icp.Object: the object is None")
        if on_free is not None and not callable(on_free):
            raise TypeError("icp.Object: on_free must be callable")
        self.target = target
        self.on_free = on_free

    def __repr__(self) -> str:
        return f"icp.Object({self.target!r})"


@dataclass(frozen=True)
class RefSource:
    """Where a reference calls: a peer through the connection pool, or a Client."""

    peer: str | None
    client: Client | None
    timeout: float | None


class Ref:
    """A reference to an object in a server (see icp.Object).

    Read from a reply, it calls the peer or Client the reply came through, and holds the
    object's lease: ``release()``, leaving a ``with`` block, or garbage collection of the
    reference releases the object (one-way: it never waits). A reference received as an
    argument is not bound to a peer (bind it with ``on(peer)``) and never releases the
    object, which belongs to another client. Calls on an object that no longer exists
    raise IcpError (NOT_FOUND).

        cam = icp.call(peer, "OpenCamera", 0)
        cam.call("Grab", 20)                       # blocking
        await cam.acall("Grab", 20)                # asyncio
        cam.release()
    """

    __slots__ = ("_id", "_source", "_owner", "__weakref__")

    def __init__(self, object_id: int, source: RefSource | None = None, owner: bool = False):
        self._id = object_id
        self._source = source
        self._owner = [True] if owner and source is not None else []   # pop() is the atomic release
        if self._owner:
            _start_releaser()

    @property
    def id(self) -> int:
        """The object's ID in its server."""
        return self._id

    @property
    def bound(self) -> bool:
        """True if calls know where to go."""
        return self._source is not None

    @property
    def owner(self) -> bool:
        """True while this reference holds the object's lease (until it is released)."""
        return bool(self._owner)

    def on(self, peer: str, timeout: float | None = DEFAULT_TIMEOUT) -> "Ref":
        """The same object through ``peer`` (for a reference passed on to this process).
        The new reference does not hold the lease."""
        return Ref(self._id, RefSource(peer, None, timeout), owner=False)

    def method_name(self, method: str) -> str:
        """The name a call of ``method`` on this object is sent as: "#<id>.<method>"."""
        return f"#{self._id:016x}.{method}"

    def _target(self) -> RefSource:
        if self._source is None:
            raise IcpError(Status.STATE, "the reference is not bound to a peer: use ref.on(peer)")
        return self._source

    def call_raw(self, method: str, request: bytes | bytearray | memoryview = b"") -> bytes:
        """Call a method of the object with a request payload; returns the reply payload."""
        s = self._target()
        if s.client is not None:
            return s.client.call_raw(self.method_name(method), request, timeout=s.timeout)
        return call_raw(s.peer, self.method_name(method), request, s.timeout)

    def call_raw_async(self, method: str, request: bytes | bytearray | memoryview = b"") -> Future:
        """Asynchronous call_raw: a concurrent.futures.Future of the reply payload."""
        s = self._target()
        if s.client is not None:
            return s.client.call_raw_async(self.method_name(method), request, timeout=s.timeout)
        return call_raw_async(s.peer, self.method_name(method), request, s.timeout)

    def call(self, method: str, *args: Any) -> Any:
        """Call a method of the object and return its decoded result (None for a method
        that returns nothing). References in the result call the same peer or Client."""
        from ._typed import _plain_result, pack

        return _plain_result(self.call_raw(method, pack(list(args))), method, self._source)

    def call_async(self, method: str, *args: Any) -> Future:
        """Asynchronous call: a concurrent.futures.Future of the decoded result."""
        from ._typed import _plain_result, pack

        source = self._source
        return _then(self.call_raw_async(method, pack(list(args))),
                     lambda reply: _plain_result(reply, method, source))

    async def acall(self, method: str, *args: Any) -> Any:
        """For asyncio: ``image = await cam.acall("Grab", 20)``."""
        return await asyncio.wrap_future(self.call_async(method, *args))

    def release(self) -> None:
        """Release the object now (one-way: returns at once). Does nothing for a reference
        that does not hold the lease, or was released already."""
        try:
            self._owner.pop()
        except IndexError:
            return
        _send_release(self._id, self._source)

    def __enter__(self) -> "Ref":
        return self

    def __exit__(self, *exc) -> None:
        self.release()

    def __del__(self) -> None:
        # Garbage collection may run on any thread, inside any lock of this package: the
        # release is queued (SimpleQueue.put is safe here) and sent by a thread of its own.
        try:
            owner = self._owner.pop()
        except (IndexError, AttributeError):
            return
        if owner:
            try:
                _pending.put((self._id, self._source))
            except BaseException:  # noqa: BLE001 - interpreter shutting down
                pass

    def __eq__(self, other: object) -> bool:
        return isinstance(other, Ref) and other._id == self._id

    def __hash__(self) -> int:
        return hash(self._id)

    def __repr__(self) -> str:
        return f"icp.Ref({self._id:016x})"


def ref_from_wire(object_id: int) -> Ref:
    """A reference read from MessagePack: bound to the source of the reply being decoded
    (and holding the lease), or unbound in a request."""
    source = getattr(_tls, "ref_source", None)
    return Ref(object_id, source, owner=source is not None)


# ---- releasing ------------------------------------------------------------------------------


def _send_release(object_id: int, source: RefSource) -> None:
    name = f"#{object_id:016x}.~"
    try:
        if source.client is not None:
            source.client.notify_raw(name)
        else:   # no one-line one-way call: an asynchronous call whose result is ignored
            call_raw_async(source.peer, name, b"", source.timeout)
    except BaseException:  # noqa: BLE001 - e.g. the client is closed: its lease ends without us
        pass


_pending: "queue.SimpleQueue[tuple[int, RefSource]]" = queue.SimpleQueue()
_releaser_lock = threading.Lock()
_releaser: threading.Thread | None = None


def _release_loop() -> None:
    while True:
        object_id, source = _pending.get()
        _send_release(object_id, source)


def _start_releaser() -> None:
    global _releaser
    if _releaser is not None:
        return
    with _releaser_lock:
        if _releaser is None:
            thread = threading.Thread(target=_release_loop, name="icp-release", daemon=True)
            thread.start()
            _releaser = thread


# ---- exporting and serving objects ------------------------------------------------------------


class _Exported:
    """One exported object and the handlers of the methods called so far."""

    __slots__ = ("target", "on_free", "server_id", "methods")

    def __init__(self, value: Object, server_id: int):
        self.target = value.target
        self.on_free = value.on_free
        self.server_id = server_id
        self.methods: dict[str, Callable] = {}

    def handler(self, method: str) -> Callable:
        handler = self.methods.get(method)
        if handler is None:
            hidden = not method or method.startswith("_") or (method == "close" and self.on_free is None)
            fn = None if hidden else getattr(self.target, method, None)
            if fn is None or not callable(fn) or isinstance(fn, type):
                raise IcpError(Status.NOT_FOUND, f"the object has no method '{method}'")
            from ._typed import _plain_handler

            handler = self.methods.setdefault(method, _plain_handler(method, fn))
        return handler

    def free(self) -> None:
        if self.on_free is not None:
            self.on_free()
            return
        close = getattr(self.target, "close", None)
        if callable(close):
            close()


_exported: dict[int, _Exported] = {}   # by the object pointer given to the library
_exported_keys = itertools.count(1)
_exported_lock = threading.Lock()


def export(value: Object) -> int:
    """Exports ``value`` through the reply whose result is being encoded; returns its ID."""
    slot = getattr(_tls, "encoding", None)
    if slot is None:
        raise IcpError(Status.STATE, "an icp.Object can only be returned as (part of) the result of a handler")
    key = next(_exported_keys)
    with _exported_lock:
        _exported[key] = _Exported(value, slot.server_id)
    out = ctypes.c_uint64()
    with slot.lock:
        if slot.open:
            status = lib().icp_object_export(slot.reply, key, _on_object_call, _on_object_free, ctypes.byref(out))
            error = _error(status) if status != 0 else None
        else:
            error = IcpError(Status.STATE, "the reply was already sent")
    if error is not None:
        with _exported_lock:
            _exported.pop(key, None)
        raise error
    return out.value


@_native.OBJECT_HANDLER
def _on_object_call(obj, method, req, length, reply):
    # The native entry point of every call on a Python object. Nothing may raise out of it.
    try:
        exported = _exported[obj]
        handler = exported.handler((method or b"").decode("utf-8", "replace"))
        return _run(handler, exported.server_id, ctypes.string_at(req, length) if length else b"", reply)
    except BaseException as ex:  # noqa: BLE001 - must not cross into native code
        _reply_error(reply, ex)
        return 0


@_native.OBJECT_FREE
def _on_object_free(obj):
    # Exactly once per exported object: on a worker thread, or the thread stopping the server.
    try:
        with _exported_lock:
            exported = _exported.pop(obj, None)
        if exported is not None:
            exported.free()
    except BaseException:  # noqa: BLE001 - nothing may escape into native code
        pass


def exported_count() -> int:
    """Objects of this process still exported (for leak tests)."""
    with _exported_lock:
        return len(_exported)
