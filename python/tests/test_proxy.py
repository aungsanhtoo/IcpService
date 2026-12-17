"""Interfaces (@icp.interface), proxies (icp.proxy) and served implementations."""

from __future__ import annotations

import unittest
from concurrent.futures import ThreadPoolExecutor

import icpservice as icp
from icpservice import Client, IcpError, RemoteError, Server, Status

from . import _default
from .test_typed import Measure, MoveResult, measure_impl


@icp.interface
class BasicDevice:
    def Reset(self) -> None: ...


@icp.interface
class Device(BasicDevice):
    def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    def MoveTo(self, target: float, speed: float) -> MoveResult: ...

    @icp.method("Sum")
    def Add(self, a: int, b: int) -> int: ...

    def Split(self, text: str, count: icp.Out[int]) -> list[str]: ...


class MyDevice(Device):
    def __init__(self):
        self.resets = 0

    def Reset(self):
        self.resets += 1

    def Measure(self, channel, gain):
        return measure_impl(channel, gain)

    def MoveTo(self, target, speed):
        return MoveResult(1, 0.0) if speed <= 0 else MoveResult(0, target)

    def Add(self, a, b):
        return a + b

    def Split(self, text):
        parts = text.split(" ")
        return parts, len(parts)


class DuckDevice:
    """Not a subclass: any object with the methods works."""

    def Measure(self, channel, gain):
        return measure_impl(channel, gain)


@icp.interface
class MeasureOnly:
    def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...


@icp.interface
class MeasureV2:
    @icp.method("Measure", version=2)
    def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...


def start_device(workers=0):
    device = MyDevice()
    server = Server("tcp://127.0.0.1:0")
    server.register(Device, device)
    server.start(workers)
    return server, device


class ProxyTest(unittest.TestCase):
    def test_proxy_calls_like_a_local_object(self):
        server, device = start_device()
        with server:
            proxy = icp.proxy(Device, server.endpoint)
            self.assertIsInstance(proxy, Device)
            self.assertEqual(proxy.Measure(3, 20.0), (2400, 8.0, "mV"))
            self.assertEqual(proxy.MoveTo(4.5, 1.0), MoveResult(0, 4.5))
            self.assertEqual(proxy.Add(2, 3), 5)
            self.assertEqual(proxy.Split("a b c"), (["a", "b", "c"], 3))
            self.assertIsNone(proxy.Reset())   # from the base interface
            self.assertEqual(device.resets, 1)
            self.assertIn("Device proxy", repr(proxy))

    def test_proxy_through_a_client(self):
        server, _ = start_device()
        with server, Client(server.endpoint) as client:
            self.assertEqual(icp.proxy(Device, client).Add(3, 4), 7)

    def test_remote_error(self):
        server, _ = start_device()
        with server:
            with self.assertRaises(RemoteError) as ctx:
                icp.proxy(Device, server.endpoint).Measure(9, 1.0)
            self.assertIn("no channel 9", str(ctx.exception))

    def test_attribute_name_and_version(self):
        server, _ = start_device()
        with server:
            with self.assertRaises(IcpError) as ctx:   # Add is served as the typed method "Sum"
                icp.call(server.endpoint, "Add", 1, 2)
            self.assertEqual(ctx.exception.status, Status.NOT_FOUND)
            with self.assertRaises(IcpError) as ctx:
                icp.proxy(MeasureV2, server.endpoint).Measure(1, 1.0)
            self.assertEqual(ctx.exception.status, Status.PROTOCOL)

    def test_interface_and_method_definitions_interoperate(self):
        server, _ = start_device()
        with server:
            self.assertEqual(Measure.call(server.endpoint, 1, 2.0), (200, 2.0, "mV"))
        with Server("tcp://127.0.0.1:0") as server:
            server.register(Measure, measure_impl)
            server.start()
            self.assertEqual(icp.proxy(MeasureOnly, server.endpoint).Measure(1, 2.0), (200, 2.0, "mV"))

    def test_duck_typed_implementation(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.register(MeasureOnly, DuckDevice())
            server.start()
            self.assertEqual(icp.proxy(MeasureOnly, server.endpoint).Measure(2, 2.0), (400, 2.0, "mV"))

    def test_missing_implementation(self):
        class Partial(Device):
            def Measure(self, channel, gain):
                return 0, gain, ""

        with Server("tcp://127.0.0.1:0") as server:
            with self.assertRaises(TypeError) as ctx:
                server.register(Device, Partial())
            self.assertIn("does not implement Device.", str(ctx.exception))
            with self.assertRaises(TypeError):
                server.register(Device)   # needs an implementation

    def test_invalid_interfaces(self):
        with self.assertRaises(TypeError):
            @icp.interface
            class NoAnnotations:
                def Measure(self, channel): ...

        with self.assertRaises(TypeError):
            @icp.interface
            class Duplicate:
                def A(self) -> None: ...

                @icp.method("A")
                def B(self) -> None: ...

    def test_undecorated_class_works_too(self):
        class Plain:
            def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

        server, _ = start_device()
        with server:
            self.assertEqual(icp.proxy(Plain, server.endpoint).Measure(1, 1.0), (100, 1.0, "mV"))

    def test_service_on_the_default_server(self):
        icp.serve(Device, MyDevice())
        proxy = icp.proxy(Device, _default.endpoint(), timeout=2)
        self.assertEqual(proxy.Add(4, 5), 9)

    def test_proxy_is_thread_safe(self):
        server, _ = start_device(workers=4)
        with server:
            proxy = icp.proxy(Device, server.endpoint)

            def work(t):
                for i in range(50):
                    self.assertEqual(proxy.Add(t, i), t + i)

            with ThreadPoolExecutor(8) as pool:
                list(pool.map(work, range(8)))


if __name__ == "__main__":
    unittest.main()
