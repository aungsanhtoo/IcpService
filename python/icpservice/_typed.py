"""Typed API: plain functions (call / serve) and typed methods with in, out and in/out
parameters. Same wire conventions as icp.hpp and the C# binding:

    plain function   request: MessagePack array of the arguments   reply: the result value
    typed method     request: {"sig": hash, "a": [in, in/out]}      reply: {"r": result, "o": [in/out, out]}
"""

from __future__ import annotations

import asyncio
import dataclasses
import inspect
import typing
from collections.abc import Mapping, Sequence
from concurrent.futures import Future
from typing import Any, Callable

import msgpack

from ._objects import EXT_TYPE, Object, Ref, RefSource, export, ref_from_wire
from ._core import (
    DEFAULT_TIMEOUT,
    Client,
    Direction,
    IcpError,
    MethodDescription,
    Param,
    Status,
    Type,
    _Exporting,
    _then,
    _tls,
    call_raw,
    call_raw_async,
    serve_raw,
)

# ---- MessagePack -------------------------------------------------------------------------


def _default(value: Any) -> Any:
    """Structs travel as an array of their fields in declaration order (like C++
    MSGPACK_DEFINE and C# [Key(0)], [Key(1)] ...); tuples, sets and bytearrays as their
    MessagePack counterparts."""
    if getattr(type(value), "__icp_struct__", None) is not None:
        return [getattr(value, f.name) for f in dataclasses.fields(value)]
    if isinstance(value, (Ref, Object)):   # remote objects: extension type 1 with the ID
        return msgpack.ExtType(EXT_TYPE, (value.id if isinstance(value, Ref) else export(value)).to_bytes(8, "big"))
    if isinstance(value, (tuple, set, frozenset)):
        return list(value)
    if isinstance(value, (bytearray, memoryview)):
        return bytes(value)
    raise TypeError(f"cannot send a {type(value).__name__} value: use numbers, str, bytes, lists, "
                    "dicts, an @icp.struct dataclass, icp.Object or icp.Ref")


def pack(value: Any) -> bytes:
    """One value as MessagePack (str as str, bytes as bin)."""
    return msgpack.packb(value, default=_default, use_bin_type=True)


def unpack(data: bytes) -> Any:
    """One MessagePack value (str as str, bin as bytes, arrays as lists, object references
    as icp.Ref)."""
    return msgpack.unpackb(data, raw=False, strict_map_key=False, ext_hook=_ext_hook)


def _ext_hook(code: int, data: bytes) -> Any:
    if code == EXT_TYPE and len(data) == 8:
        return ref_from_wire(int.from_bytes(data, "big"))
    return msgpack.ExtType(code, data)


# ---- wire types --------------------------------------------------------------------------


class _Scalar:
    """An integer or float wire type for annotations: icp.i32, icp.i64, icp.u64, icp.f64."""

    def __init__(self, name: str, wire: Type, low: int | None = None, high: int | None = None):
        self.name, self.wire, self.low, self.high = name, wire, low, high

    def __repr__(self) -> str:
        return f"icp.{self.name}"


i32 = _Scalar("i32", Type.I32, -2**31, 2**31 - 1)
i64 = _Scalar("i64", Type.I64, -2**63, 2**63 - 1)
u64 = _Scalar("u64", Type.U64, 0, 2**64 - 1)
f64 = _Scalar("f64", Type.F64)


class _Directed:
    def __init__(self, direction: Direction, value_type: Any):
        self.direction, self.value_type = direction, value_type


class InOut:
    """In/out parameter in a typed method definition: ``gain: icp.InOut[float]``. The handler
    receives it and returns its new value; the caller gets the new value back."""

    def __class_getitem__(cls, value_type: Any) -> _Directed:
        return _Directed(Direction.INOUT, value_type)


class Out:
    """Out parameter: ``unit: icp.Out[str]``. The handler does not receive it, it returns it;
    the caller passes nothing for it and gets it back."""

    def __class_getitem__(cls, value_type: Any) -> _Directed:
        return _Directed(Direction.OUT, value_type)


def struct(name: str) -> Callable[[type], type]:
    """Name a dataclass used in typed methods; the name is part of the signature and must be
    the same in every language (C++ ICP_STRUCT_NAME, C# [IcpStruct]). Fields travel as an
    array in declaration order.

        @icp.struct("MoveResult")
        @dataclass
        class MoveResult:
            code: int
            position: float
    """

    def decorate(cls: type) -> type:
        if not dataclasses.is_dataclass(cls):
            raise TypeError(f"@icp.struct needs a dataclass: put @dataclass below @icp.struct on {cls.__name__}")
        cls.__icp_struct__ = name
        return cls

    return decorate


class _Spec:
    """How one annotated type travels: wire description, encoding and checked decoding."""

    wire: Type
    type_name: str | None = None

    @property
    def text(self) -> str:
        """Full wire type (icp_param_desc.type_text): "f64", "array<struct:Point>", ..."""
        return _WORDS[self.wire]

    def encode(self, value: Any) -> Any:
        return value

    def decode(self, value: Any, what: str) -> Any:
        return value


_WORDS = {Type.VOID: "void", Type.BOOL: "bool", Type.I32: "i32", Type.I64: "i64", Type.U64: "u64",
          Type.F64: "f64", Type.STRING: "string", Type.BYTES: "bytes"}


class _Wrong(Exception):
    pass


class _VoidSpec(_Spec):
    wire = Type.VOID


class _BoolSpec(_Spec):
    wire = Type.BOOL

    def decode(self, value, what):
        if not isinstance(value, bool):
            raise _Wrong(what)
        return value


class _IntSpec(_Spec):
    def __init__(self, scalar: _Scalar):
        self.scalar, self.wire = scalar, scalar.wire

    def _check(self, value, what):
        if not isinstance(value, int) or isinstance(value, bool) or not self.scalar.low <= value <= self.scalar.high:
            raise _Wrong(what)
        return value

    def encode(self, value):
        if isinstance(value, int) and not isinstance(value, bool) and not self.scalar.low <= value <= self.scalar.high:
            raise ValueError(f"{value} does not fit in {self.scalar.name}")
        return value

    def decode(self, value, what):
        return self._check(value, what)


class _FloatSpec(_Spec):
    wire = Type.F64

    def encode(self, value):
        return float(value) if isinstance(value, int) and not isinstance(value, bool) else value

    def decode(self, value, what):
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise _Wrong(what)
        return float(value)


class _StrSpec(_Spec):
    wire = Type.STRING

    def decode(self, value, what):
        if value is not None and not isinstance(value, str):
            raise _Wrong(what)
        return value


class _BytesSpec(_Spec):
    wire = Type.BYTES

    def encode(self, value):
        return bytes(value) if isinstance(value, (bytearray, memoryview)) else value

    def decode(self, value, what):
        if value is not None and not isinstance(value, bytes):
            raise _Wrong(what)
        return value


class _ListSpec(_Spec):
    wire = Type.ARRAY

    def __init__(self, item: _Spec):
        self.item = item

    @property
    def text(self):
        return f"array<{self.item.text}>"

    def encode(self, value):
        return None if value is None else [self.item.encode(v) for v in value]

    def decode(self, value, what):
        if value is None:
            return None
        if not isinstance(value, list):
            raise _Wrong(what)
        return [self.item.decode(v, what) for v in value]


class _MapSpec(_Spec):
    wire = Type.MAP

    def __init__(self, key: _Spec, val: _Spec):
        if key.wire not in (Type.STRING, Type.I32, Type.I64, Type.U64, Type.BOOL):
            raise TypeError(f"map keys must be str, bool or an integer type, not {key.text}")
        self.key, self.val = key, val

    @property
    def text(self):
        return f"map<{self.key.text},{self.val.text}>"

    def encode(self, value):
        return None if value is None else {self.key.encode(k): self.val.encode(v) for k, v in value.items()}

    def decode(self, value, what):
        if value is None:
            return None
        if not isinstance(value, dict):
            raise _Wrong(what)
        return {self.key.decode(k, what): self.val.decode(v, what) for k, v in value.items()}


class _StructSpec(_Spec):
    wire = Type.STRUCT

    def __init__(self, cls: type):
        self.cls, self.type_name = cls, cls.__icp_struct__
        self.fields: list[tuple[str, _Spec]] = []   # filled after creation (recursive types)

    @property
    def text(self):
        return f"struct:{self.type_name}"

    def encode(self, value):
        if value is None:
            return None
        if not isinstance(value, self.cls):
            raise TypeError(f"expected a {self.cls.__name__}, got a {type(value).__name__}")
        return [spec.encode(getattr(value, name)) for name, spec in self.fields]

    def decode(self, value, what):
        if value is None:
            return None
        if isinstance(value, list) and len(value) == len(self.fields):   # array form (default)
            return self.cls(*[spec.decode(v, what) for (_, spec), v in zip(self.fields, value)])
        if isinstance(value, dict):                                         # map form, string keys
            try:
                return self.cls(**{name: spec.decode(value[name], what) for name, spec in self.fields})
            except KeyError:
                pass
        raise _Wrong(what)


_struct_specs: dict[type, _StructSpec] = {}


def _spec(annotation: Any) -> _Spec:
    """The spec of a type annotation (rules of icp.hpp: int is i32 unless icp.i64 / icp.u64)."""
    if annotation is None or annotation is type(None):
        return _VoidSpec()
    if annotation is bool:
        return _BoolSpec()
    if annotation is int:
        return _IntSpec(i32)
    if annotation is float:
        return _FloatSpec()
    if isinstance(annotation, _Scalar):
        return _FloatSpec() if annotation is f64 else _IntSpec(annotation)
    if annotation is str:
        return _StrSpec()
    if annotation in (bytes, bytearray):
        return _BytesSpec()
    if isinstance(annotation, type) and getattr(annotation, "__icp_struct__", None) is not None:
        spec = _struct_specs.get(annotation)
        if spec is None:
            spec = _struct_specs[annotation] = _StructSpec(annotation)
            hints = typing.get_type_hints(annotation)
            spec.fields = [(f.name, _spec(hints[f.name])) for f in dataclasses.fields(annotation)]
        return spec
    origin, args = typing.get_origin(annotation), typing.get_args(annotation)
    if args and (origin in (list, Sequence, typing.Sequence) or (origin is tuple and len(args) == 2 and args[1] is Ellipsis)):
        return _ListSpec(_spec(args[0]))
    if args and origin in (dict, Mapping, typing.Mapping):
        return _MapSpec(_spec(args[0]), _spec(args[1]))
    if annotation in (list, dict, Sequence, Mapping) or origin in (list, dict):
        raise TypeError(f"{annotation!r} needs its element types in a typed method: list[T] or dict[K, V] "
                        "(the types are part of the signature)")
    raise TypeError(f"type {annotation!r} cannot be used in a typed method: use bool, int, float, str, bytes, "
                    "icp.i64, icp.u64, list[T], dict[K, V] or an @icp.struct dataclass")


# ---- typed methods ------------------------------------------------------------------------


class Method(MethodDescription):
    """A typed method: name, version, parameters with directions, result. Usually defined
    from an annotated stub with @icp.method; caller and server share the definition.

        @icp.method(version=1)
        def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    The caller passes in and in/out arguments and gets back the result followed by the new
    in/out and out values (a tuple, or the single value when there is only one):

        value, gain, unit = Measure.call("tcp://pc-b:5555", 1, 2.0)

    The handler receives in and in/out arguments and returns values in the same order:

        @icp.serve(Measure)
        def measure(channel, gain):
            return 100 * channel * gain, gain, "mV"
    """

    def __init__(self, name: str, params: Sequence[tuple[str, Any]], result: Any = None, version: int = 1):
        self._params: list[tuple[str, Direction, _Spec]] = []
        for pname, annotation in params:
            direction = Direction.IN
            if isinstance(annotation, _Directed):
                direction, annotation = annotation.direction, annotation.value_type
            self._params.append((pname, direction, _spec(annotation)))
        self._result = _spec(result)
        super().__init__(
            name, version,
            Param("", self._result.wire, Direction.OUT, self._result.type_name,
                  None if self._result.wire == Type.VOID else self._result.text),
            [Param(pname, spec.wire, direction, spec.type_name, spec.text) for pname, direction, spec in self._params])
        self._sent = [(pname, spec) for pname, d, spec in self._params if d != Direction.OUT]
        self._returned = ([("result", self._result)] if self._result.wire != Type.VOID else []) + \
                         [(pname, spec) for pname, d, spec in self._params if d != Direction.IN]
        self._labels = [f"'{name}' result" if pname == "result" and i == 0 and self._result.wire != Type.VOID
                        else f"'{name}' value {pname!r}" for i, (pname, _) in enumerate(self._returned)]
        self.timeout = DEFAULT_TIMEOUT
        """Timeout of calls, in seconds (None: no limit)."""
        self._is_async = False   # declared with async def: proxies return coroutines

    @classmethod
    def from_function(cls, fn: Callable, name: str | None = None, version: int = 1) -> "Method":
        hints = _annotations(fn)
        params = []
        for i, p in enumerate(inspect.signature(fn).parameters.values()):
            if i == 0 and p.name == "self":   # a method stub in an interface class
                continue
            if p.name not in hints:
                raise TypeError(f"{fn.__name__}: parameter '{p.name}' needs a type annotation")
            params.append((p.name, hints[p.name]))
        m = cls(name or fn.__name__, params, hints.get("return"), version)
        m._is_async = inspect.iscoroutinefunction(fn)
        return m

    # ---- caller side

    def call(self, target: "str | Client", *args: Any, timeout: float | None = ...) -> Any:  # type: ignore[assignment]
        """Call through the connection pool (target is a peer endpoint) or a Client."""
        request = self._request(args)
        t = self.timeout if timeout is ... else timeout
        if isinstance(target, Client):
            reply = target.call_raw(self.name, request, timeout=t)
        else:
            reply = call_raw(target, self.name, request, timeout=t)
        return self._read_reply(reply)

    def call_async(self, target: "str | Client", *args: Any, timeout: float | None = ...) -> Future:  # type: ignore[assignment]
        """Asynchronous call: a concurrent.futures.Future of what call() returns. Argument
        errors raise at once; call errors come from the future."""
        request = self._request(args)
        t = self.timeout if timeout is ... else timeout
        if isinstance(target, Client):
            reply = target.call_raw_async(self.name, request, timeout=t)
        else:
            reply = call_raw_async(target, self.name, request, timeout=t)
        return _then(reply, self._read_reply)

    async def acall(self, target: "str | Client", *args: Any, timeout: float | None = ...) -> Any:  # type: ignore[assignment]
        """For asyncio: ``value, gain, unit = await Measure.acall(peer, 1, 2.0)``."""
        return await asyncio.wrap_future(self.call_async(target, *args, timeout=timeout))

    def _request(self, args: Sequence[Any]) -> bytes:
        if len(args) != len(self._sent):
            raise TypeError(f"{self.name}() takes {len(self._sent)} argument(s) "
                            f"({', '.join(n for n, _ in self._sent)}), {len(args)} given")
        return pack({"sig": self.signature, "a": [spec.encode(v) for (_, spec), v in zip(self._sent, args)]})

    def bind(self, target: "str | Client", timeout: float | None = ...) -> Callable[..., Any]:  # type: ignore[assignment]
        """A function that calls this method on target: ``measure = Measure.bind(peer)``."""
        self.signature   # an invalid description fails here, not at the first call

        def bound(*args: Any) -> Any:
            return self.call(target, *args, timeout=timeout)

        bound.__name__ = self.name
        return bound

    def _read_reply(self, reply: bytes) -> Any:
        try:
            d = unpack(reply)
            r, o = d["r"], d["o"]
            if not isinstance(o, list) or len(o) != len(self._returned) - (1 if self._has_result else 0):
                raise ValueError
        except Exception:
            raise IcpError(Status.PROTOCOL, f"'{self.name}': malformed typed reply") from None
        values = ([r] if self._has_result else []) + o
        try:
            decoded = [spec.decode(v, label) for (_, spec), v, label in zip(self._returned, values, self._labels)]
        except _Wrong as ex:
            raise IcpError(Status.PROTOCOL, f"{ex} has the wrong type") from None
        return _shape(decoded)

    @property
    def _has_result(self) -> bool:
        return self._result.wire != Type.VOID

    # ---- server side

    def _handler(self, fn: Callable[..., Any]) -> Callable[[bytes], bytes]:
        if not callable(fn):
            raise TypeError("handler must be callable")
        expected = len(self._returned)
        names = ", ".join(n for n, _ in self._returned)

        def handle(request: bytes) -> bytes:
            a = unpack(request)["a"]   # layout and argument count checked by the library
            try:
                args = [spec.decode(v, f"'{self.name}' argument {pname!r}") for (pname, spec), v in zip(self._sent, a)]
            except _Wrong as ex:
                raise IcpError(Status.INVALID_ARG, f"{ex} has the wrong type") from None
            result = fn(*args)
            if inspect.isawaitable(result):   # async def handler: encoded when it completes
                return _then_encode(result, encode)
            return encode(result)

        def encode(result: Any) -> bytes:
            if expected == 0:
                values = []
            elif expected == 1:
                values = [result]
            else:
                if not isinstance(result, (tuple, list)) or len(result) != expected:
                    raise TypeError(f"'{self.name}' handler must return {expected} values ({names})")
                values = list(result)
            encoded = [spec.encode(v) for (_, spec), v in zip(self._returned, values)]
            r = encoded[0] if self._has_result else None
            with _Exporting():
                return pack({"r": r, "o": encoded[1:] if self._has_result else encoded})

        return handle

    def __repr__(self) -> str:
        return f"Method({self.name!r}@{self.version})"


def _shape(values: list) -> Any:
    return None if not values else values[0] if len(values) == 1 else tuple(values)


def _annotations(fn: Callable) -> dict[str, Any]:
    # typing.get_type_hints refuses icp.InOut[...] (not a type), so string annotations
    # (from __future__ import annotations) are evaluated in the function's globals.
    hints = {}
    for key, value in getattr(fn, "__annotations__", {}).items():
        if isinstance(value, str):
            value = eval(value, fn.__globals__)  # noqa: S307 - the program's own annotations
        hints[key] = value
    return hints


def method(name: str | Callable | None = None, *, version: int = 1) -> Any:
    """Define a typed method from an annotated stub (the body is never run):

        @icp.method                       # name: the function name
        def Add(a: int, b: int) -> int: ...

        @icp.method("Measure", version=1)
        def measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...
    """
    if callable(name):
        return Method.from_function(name, version=version)

    def decorate(fn: Callable) -> Method:
        return Method.from_function(fn, name, version)

    return decorate


# ---- plain functions ---------------------------------------------------------------------


def _plain_handler(method_name: str, fn: Callable[..., Any]) -> Callable[[bytes], bytes | None]:
    if not callable(fn):
        raise TypeError("handler must be callable")
    try:
        signature = inspect.signature(fn)
    except (TypeError, ValueError):
        signature = None

    def handle(request: bytes) -> bytes | None:
        try:
            args = unpack(request) if request else []
        except Exception:
            raise IcpError(Status.INVALID_ARG, f"'{method_name}': request is not MessagePack") from None
        if not isinstance(args, list):
            raise IcpError(Status.INVALID_ARG, f"'{method_name}' expects its arguments in a MessagePack array")
        if signature is not None:
            try:
                signature.bind(*args)
            except TypeError:
                count = sum(1 for p in signature.parameters.values()
                            if p.kind in (p.POSITIONAL_ONLY, p.POSITIONAL_OR_KEYWORD) and p.default is p.empty)
                raise IcpError(Status.INVALID_ARG,
                               f"'{method_name}' expects {count} argument(s) in a MessagePack array") from None
        result = fn(*args)
        if inspect.isawaitable(result):   # async def handler: encoded when it completes
            return _then_encode(result, _encode_plain)
        return _encode_plain(result)

    return handle


def _encode_plain(result: Any) -> bytes | None:
    if result is None:
        return None
    with _Exporting():   # an icp.Object in the result is exported through the reply
        return pack(result)


async def _then_encode(awaitable: Any, encode: Callable[[Any], Any]) -> Any:
    return encode(await awaitable)


def _plain_result(reply: bytes, method_name: str, source: RefSource | None = None) -> Any:
    """The decoded result; an icp.Ref in it calls ``source``, where the reply came from."""
    if not reply:
        return None   # a void function
    previous = getattr(_tls, "ref_source", None)
    _tls.ref_source = source
    try:
        return unpack(reply)
    except Exception:
        raise IcpError(Status.PROTOCOL, f"'{method_name}': reply is not MessagePack") from None
    finally:
        _tls.ref_source = previous


def call(peer: str, method: str, *args: Any, timeout: float | None = DEFAULT_TIMEOUT) -> Any:
    """Call a plain function on a peer through the connection pool:
    ``icp.call("tcp://pc-b:5555", "Add", 2, 3)``. Returns the decoded result (None for a
    void function). Raises RemoteError if the handler failed, IcpError otherwise."""
    return _plain_result(call_raw(peer, method, pack(list(args)), timeout), method, RefSource(peer, None, timeout))


def call_async(peer: str, method: str, *args: Any, timeout: float | None = DEFAULT_TIMEOUT) -> Future:
    """Asynchronous call(): returns a concurrent.futures.Future of the decoded result at once.
    ``icp.call_async(peer, "Add", 2, 3).result()`` gives 5; errors come from the future."""
    source = RefSource(peer, None, timeout)
    return _then(call_raw_async(peer, method, pack(list(args)), timeout),
                 lambda reply: _plain_result(reply, method, source))


async def acall(peer: str, method: str, *args: Any, timeout: float | None = DEFAULT_TIMEOUT) -> Any:
    """For asyncio: ``total = await icp.acall(peer, "Add", 2, 3)``. Waiting does not block the
    event loop; the call runs on library threads."""
    return await asyncio.wrap_future(call_async(peer, method, *args, timeout=timeout))


def _register(name_or_method: Any, fn: Callable | None, add_raw: Callable[[Any, Callable], None]) -> Any:
    """Shared by serve() and Server.register(): direct call or decorator, plain or typed,
    or every method of an interface class."""
    if isinstance(name_or_method, type):
        if fn is None:
            raise TypeError(f"pass an object that implements {name_or_method.__name__}: "
                            f"serve({name_or_method.__name__}, implementation)")
        contract = _contract(name_or_method)
        for attr, m in contract.items():
            add_raw(m, m._handler(_implementation_of(name_or_method, fn, attr)))
        return fn
    if callable(name_or_method) and not isinstance(name_or_method, Method) and fn is None:
        fn, name_or_method = name_or_method, name_or_method.__name__   # bare @serve

    def add(handler: Callable) -> Callable:
        if isinstance(name_or_method, Method):
            add_raw(name_or_method, name_or_method._handler(handler))
        elif isinstance(name_or_method, str):
            add_raw(name_or_method, _plain_handler(name_or_method, handler))
        else:
            raise TypeError("expected a method name or an icp.Method")
        return handler

    return add(fn) if fn is not None else add


def serve(name_or_method: Any, fn: Any = None) -> Any:
    """Serve a plain function, a typed method or an interface on the default server. Direct
    or as a decorator; the function is returned unchanged:

        icp.serve("Add", lambda a, b: a + b)

        @icp.serve                 # name: the function name
        def Add(a, b): return a + b

        @icp.serve(Measure)        # typed method
        def measure(channel, gain): return 100 * channel * gain, gain, "mV"

        icp.serve(Device, DeviceImpl())   # every method of an @icp.interface class
    """
    return _register(name_or_method, fn, serve_raw)


class Peer:
    """A peer with a fixed timeout, for plain-function calls through the connection pool
    (C++ icp::proxy, C# IcpPeer): ``Peer("tcp://pc-b:5555", timeout=1).call("Add", 2, 3)``."""

    def __init__(self, peer: str, timeout: float | None = DEFAULT_TIMEOUT):
        self.peer, self.timeout = peer, timeout

    def call(self, method: str, *args: Any) -> Any:
        return call(self.peer, method, *args, timeout=self.timeout)

    def call_async(self, method: str, *args: Any) -> Future:
        return call_async(self.peer, method, *args, timeout=self.timeout)

    async def acall(self, method: str, *args: Any) -> Any:
        return await acall(self.peer, method, *args, timeout=self.timeout)

    def __repr__(self) -> str:
        return f"Peer({self.peer!r}, timeout={self.timeout!r})"


# ---- interfaces and proxies -------------------------------------------------------------


def interface(cls: type) -> type:
    """Mark a class of annotated method stubs as a service interface. Each public method is a
    typed method (named after the method, version 1, unless decorated with @icp.method):

        @icp.interface
        class Device:
            def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...
            def MoveTo(self, target: float, speed: float) -> MoveResult: ...

            @icp.method("Sum", version=2)
            def Add(self, a: int, b: int) -> int: ...

    Callers use icp.proxy(Device, peer); servers serve an object with the same methods:
    icp.serve(Device, DeviceImpl()). Methods of base interfaces are included.
    """
    methods: dict[str, Method] = {}
    for klass in reversed(cls.__mro__[:-1]):   # bases first, object excluded
        for attr, value in vars(klass).items():
            if attr.startswith("_"):
                continue
            if isinstance(value, Method):
                methods[attr] = value
            elif inspect.isfunction(value):
                methods[attr] = Method.from_function(value)
    names = [m.name for m in methods.values()]
    duplicate = next((n for n in names if names.count(n) > 1), None)
    if duplicate is not None:
        raise TypeError(f"{cls.__name__}: more than one method is named {duplicate!r}")
    for m in methods.values():
        m.signature   # an invalid description fails now
    cls.__icp_methods__ = methods
    return cls


def _contract(cls: type) -> dict[str, Method]:
    if "__icp_methods__" not in vars(cls):
        interface(cls)
    return cls.__icp_methods__


def _implementation_of(cls: type, implementation: Any, attr: str) -> Callable:
    fn = getattr(implementation, attr, None)
    stub = next((vars(k)[attr] for k in cls.__mro__ if attr in vars(k)), None)
    if fn is None or isinstance(fn, Method) or getattr(fn, "__func__", None) is stub:
        raise TypeError(f"{type(implementation).__name__} does not implement {cls.__name__}.{attr}")
    return fn


_proxy_types: dict[type, type] = {}


def proxy(cls: type, target: "str | Client", timeout: float | None = DEFAULT_TIMEOUT) -> Any:
    """An object whose methods call the interface's typed methods on ``target`` (a peer
    endpoint, through the connection pool, or a Client). It is an instance of ``cls``.
    In/out and out values come back after the result, as with Method.call:

        device = icp.proxy(Device, "tcp://pc-b:5555")
        value, gain, unit = device.Measure(1, 2.0)

    Methods declared with ``async def`` in the interface are awaited:
    ``value, gain, unit = await device.Measure(1, 2.0)``.
    """
    methods = _contract(cls)
    proxy_type = _proxy_types.get(cls)
    if proxy_type is None:
        def make(attr: str, m: Method) -> Callable:
            if m._is_async:   # async def stub: the proxy method is a coroutine function
                async def call(self, *args: Any) -> Any:
                    return await m.acall(self._icp_target, *args, timeout=self._icp_timeout)
            else:
                def call(self, *args: Any) -> Any:
                    return m.call(self._icp_target, *args, timeout=self._icp_timeout)

            call.__name__ = attr
            call.__doc__ = f"Remote call of {m.name}@{m.version}."
            return call

        namespace = {attr: make(attr, m) for attr, m in methods.items()}
        namespace["__repr__"] = lambda self: f"<{cls.__name__} proxy for {self._icp_target!r}>"
        proxy_type = _proxy_types.setdefault(cls, type(f"{cls.__name__}Proxy", (cls,), namespace))
    instance = object.__new__(proxy_type)
    instance._icp_target = target
    instance._icp_timeout = timeout
    return instance
