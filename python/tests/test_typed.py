"""Plain functions (call / serve) and typed methods (icp.method, icp.Method)."""

from __future__ import annotations

import gc
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass

import icpservice as icp
from icpservice import Client, IcpError, RemoteError, Server, Status, Type

from . import _default


@icp.struct("MoveResult")
@dataclass
class MoveResult:
    code: int
    position: float


@icp.method(version=1)
def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...


@icp.method
def MoveTo(target: float, speed: float) -> MoveResult: ...


@icp.method
def Split(text: str, head: icp.Out[str], tail: icp.Out[str]) -> None: ...


def measure_impl(channel, gain):
    if not 0 <= channel <= 7:
        raise ValueError(f"no channel {channel}")
    gain = min(max(gain, 1.0), 8.0)
    return int(100 * channel * gain), gain, "mV"


def started(register, workers=0):
    server = Server("tcp://127.0.0.1:0")
    register(server)
    server.start(workers)
    return server


class PlainFunctionTest(unittest.TestCase):
    def test_common_types(self):
        def register(s):
            s.register("Add", lambda a, b: a + b)
            s.register("Concat", lambda a, b: a + b)
            s.register("Scale", lambda values, f: [v * f for v in values])
            s.register("Count", lambda m: sum(m.values()))
            s.register("Reverse", lambda data: data[::-1])
            s.register("Big", lambda a, b: a + b)
            s.register("Flag", lambda b: not b)
            s.register("Move", lambda target: MoveResult(0, target))
            s.register("Nothing", lambda: None)

        with started(register) as server, Client(server.endpoint) as client:
            self.assertEqual(client.call("Add", 2, 3), 5)
            self.assertEqual(client.call("Concat", "a", "b"), "ab")
            self.assertEqual(client.call("Scale", [1.0, 2.0], 2.0), [2.0, 4.0])
            self.assertEqual(client.call("Count", {"a": 1, "b": 5}), 6)
            self.assertEqual(client.call("Reverse", b"\x01\x02\x03"), b"\x03\x02\x01")
            self.assertEqual(client.call("Big", 0, 2**64 - 1), 2**64 - 1)
            self.assertIs(client.call("Flag", False), True)
            self.assertEqual(client.call("Move", 12.5), [0, 12.5])   # structs travel as arrays
            self.assertIsNone(client.call("Nothing"))
            self.assertEqual(icp.call(server.endpoint, "Add", 4, 5), 9)
            self.assertEqual(icp.Peer(server.endpoint, timeout=2).call("Add", 1, 1), 2)

    def test_decorator_forms(self):
        server = Server("tcp://127.0.0.1:0")

        @server.register
        def Double(x):
            return 2 * x

        @server.register("Triple")
        def triple(x):
            return 3 * x

        self.assertEqual(Double(2), 4)   # the function stays usable
        with server:
            server.start()
            self.assertEqual(icp.call(server.endpoint, "Double", 5), 10)
            self.assertEqual(icp.call(server.endpoint, "Triple", 5), 15)

    def test_default_server(self):
        @icp.serve
        def PlainOnDefault(a, b=10):
            return a * b

        endpoint = _default.endpoint()
        self.assertEqual(icp.call(endpoint, "PlainOnDefault", 3), 30)
        self.assertEqual(icp.call(endpoint, "PlainOnDefault", 3, 2), 6)

    def test_argument_count_error(self):
        with started(lambda s: s.register("Add", lambda a, b: a + b)) as server:
            with self.assertRaises(RemoteError) as ctx:
                icp.call(server.endpoint, "Add", 1)
            self.assertIn("expects 2 argument(s)", str(ctx.exception))

    def test_handler_exception(self):
        with started(lambda s: s.register("Div", lambda a, b: a // b)) as server:
            with self.assertRaises(RemoteError) as ctx:
                icp.call(server.endpoint, "Div", 1, 0)
            self.assertIn("division", str(ctx.exception))

    def test_unsendable_argument(self):
        with started(lambda s: s.register("Echo", lambda x: x)) as server, self.assertRaises(TypeError):
            icp.call(server.endpoint, "Echo", object())

    def test_notify(self):
        received = threading.Event()
        seen = []

        def log(text, level):
            seen.append(f"{level}:{text}")
            received.set()

        with started(lambda s: s.register("Log", log)) as server, Client(server.endpoint) as client:
            client.notify("Log", "started", 2)
            self.assertTrue(received.wait(5))
        self.assertEqual(seen, ["2:started"])


class TypedMethodTest(unittest.TestCase):
    def test_same_signature_as_cpp_and_csharp(self):
        self.assertEqual(Measure.signature, 0x32CA1932FCE7092F)
        self.assertEqual([p.name for p in Measure.params], ["channel", "gain", "unit"])

    def test_struct_is_described_by_name(self):
        hand_written = icp.MethodDescription("MoveTo", 1, icp.Param("", Type.STRUCT, icp.Direction.OUT, "MoveResult"),
                                             [icp.Param("target", Type.F64), icp.Param("speed", Type.F64)])
        self.assertEqual(MoveTo.signature, hand_written.signature)

    def test_type_mapping(self):
        m = icp.Method("Types", [("a", bool), ("b", int), ("c", icp.i64), ("d", icp.u64), ("e", float),
                                 ("f", str), ("g", bytes), ("h", list[int]), ("i", list[list[float]]),
                                 ("j", list[MoveResult]), ("k", dict[str, float])], result=None)
        self.assertEqual([p.type for p in m.params],
                         [Type.BOOL, Type.I32, Type.I64, Type.U64, Type.F64, Type.STRING, Type.BYTES,
                          Type.ARRAY, Type.ARRAY, Type.ARRAY, Type.MAP])
        self.assertEqual([p.type_text for p in m.params[7:]],
                         ["array<i32>", "array<array<f64>>", "array<struct:MoveResult>", "map<string,f64>"])
        self.assertEqual(m.result.type, Type.VOID)

    def test_nested_types_are_in_the_signature(self):
        # The same golden value as the native (test_signature.cpp, test_wrapper.cpp) and C# tests.
        lists = icp.Method("Lists", [("a", list[int]), ("b", list[list[int]]), ("c", list[MoveResult]),
                                     ("d", dict[str, float])], result=bytes)
        self.assertEqual(lists.signature, 0xC001B71998440F86)
        other = icp.Method("Lists", [("a", list[int]), ("b", list[list[icp.i64]]), ("c", list[MoveResult]),
                                     ("d", dict[str, float])], result=bytes)
        self.assertNotEqual(other.signature, lists.signature)

    def test_containers_need_element_types(self):
        for bare in (list, dict):
            with self.assertRaisesRegex(TypeError, "element types"):
                icp.Method("Bare", [("x", bare)])
        with self.assertRaisesRegex(TypeError, "map keys"):
            icp.Method("BadKey", [("x", dict[float, int])])

    def test_unsupported_types(self):
        with self.assertRaises(TypeError):
            icp.Method("Bad", [("x", complex)])

        class NotAStruct:
            pass

        with self.assertRaises(TypeError):
            icp.Method("Bad", [("x", NotAStruct)])
        with self.assertRaises(TypeError):
            icp.struct("X")(NotAStruct)   # not a dataclass
        with self.assertRaises(TypeError):
            @icp.method
            def NoAnnotation(x) -> int: ...

    def test_typed_call_returns_outs_as_a_tuple(self):
        with started(lambda s: s.register(Measure, measure_impl)) as server:
            self.assertEqual(Measure.call(server.endpoint, 3, 20.0), (2400, 8.0, "mV"))
            with Client(server.endpoint) as client:
                measure = Measure.bind(client)
                value, gain, unit = measure(1, 2)   # an int for a float parameter is converted
                self.assertEqual((value, gain, unit), (200, 2.0, "mV"))
                self.assertIsInstance(gain, float)

    def test_wrong_argument_count_on_the_caller(self):
        with self.assertRaises(TypeError) as ctx:
            Measure.call("tcp://127.0.0.1:1", 1)
        self.assertIn("channel, gain", str(ctx.exception))

    def test_handler_error(self):
        with started(lambda s: s.register(Measure, measure_impl)) as server:
            with self.assertRaises(RemoteError) as ctx:
                Measure.call(server.endpoint, 9, 1.0)
            self.assertIn("no channel 9", str(ctx.exception))

    def test_handler_must_return_every_value(self):
        with started(lambda s: s.register(Measure, lambda ch, g: 1)) as server:
            with self.assertRaises(RemoteError) as ctx:
                Measure.call(server.endpoint, 1, 1.0)
            self.assertIn("must return 3 values (result, gain, unit)", str(ctx.exception))

    def test_wrong_argument_type_reaches_the_caller(self):
        @icp.method("Measure")
        def LooseMeasure(channel: str, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

        # Same name, other signature: the library rejects it before any handler runs.
        with started(lambda s: s.register(Measure, measure_impl)) as server:
            with self.assertRaises(IcpError) as ctx:
                LooseMeasure.call(server.endpoint, "one", 1.0)
            self.assertEqual(ctx.exception.status, Status.PROTOCOL)
            self.assertIn("signature mismatch", str(ctx.exception))

    def test_void_method_with_two_outs(self):
        with started(lambda s: s.register(Split, lambda text: tuple(text.split(" ", 1)))) as server:
            self.assertEqual(Split.call(server.endpoint, "hello typed world"), ("hello", "typed world"))

    def test_struct_round_trip(self):
        def move_to(target, speed):
            return MoveResult(1, 0.0) if speed <= 0 else MoveResult(0, target)

        with started(lambda s: s.register(MoveTo, move_to)) as server:
            self.assertEqual(MoveTo.call(server.endpoint, 42.5, 10.0), MoveResult(0, 42.5))
            self.assertEqual(MoveTo.call(server.endpoint, 42.5, 0.0), MoveResult(1, 0.0))

    def test_wrong_result_type_is_refused_by_the_handler_side(self):
        with started(lambda s: s.register(MoveTo, lambda t, sp: "not a struct")) as server:
            with self.assertRaises(RemoteError):
                MoveTo.call(server.endpoint, 1.0, 1.0)

    def test_integer_range_is_checked(self):
        @icp.method
        def Echo32(x: int) -> int: ...

        with started(lambda s: s.register(Echo32, lambda x: x)) as server:
            self.assertEqual(Echo32.call(server.endpoint, 2**31 - 1), 2**31 - 1)
            with self.assertRaises(ValueError):
                Echo32.call(server.endpoint, 2**31)

    def test_version_mismatch(self):
        @icp.method("Measure", version=2)
        def MeasureV2(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

        with started(lambda s: s.register(Measure, measure_impl)) as server:
            with self.assertRaises(IcpError) as ctx:
                MeasureV2.call(server.endpoint, 1, 1.0)
            self.assertEqual(ctx.exception.status, Status.PROTOCOL)

    def test_typed_method_on_the_default_server(self):
        @icp.method
        def Scale(values: list[float], factor: float, total: icp.Out[float]) -> list[float]: ...

        @icp.serve(Scale)
        def scale(values, factor):
            scaled = [v * factor for v in values]
            return scaled, sum(scaled)

        self.assertEqual(Scale.call(_default.endpoint(), [1.0, 2.0], 3.0), ([3.0, 6.0], 9.0))

    def test_garbage_collection_and_threads(self):
        with started(lambda s: s.register(Measure, measure_impl), workers=4) as server:
            measure = Measure.bind(server.endpoint)

            def work(t):
                for i in range(50):
                    if i % 10 == 0:
                        gc.collect()
                    gain = float(1 + i % 7)
                    self.assertEqual(measure(t % 8, gain), (int(100 * (t % 8) * gain), gain, "mV"))

            with ThreadPoolExecutor(8) as pool:
                list(pool.map(work, range(8)))


if __name__ == "__main__":
    unittest.main()
