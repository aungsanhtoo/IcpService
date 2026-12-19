"""Asynchronous calls (Phase 3, task 1): futures, asyncio and async interface methods."""

from __future__ import annotations

import asyncio
import threading
import time
import unittest

import icpservice as icp
from icpservice import Client, IcpError, RemoteError, Server, Status

from .test_proxy import Device, MyDevice
from .test_typed import Measure, MoveResult


@icp.interface
class DeviceAsync:
    """The asynchronous view of Device: same wire names and signatures."""

    async def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    async def MoveTo(self, target: float, speed: float) -> MoveResult: ...

    @icp.method("Sum")
    async def Add(self, a: int, b: int) -> int: ...


def start_server():
    server = Server("tcp://127.0.0.1:0")
    server.register("Add", lambda a, b: a + b)

    def sleep(ms):
        time.sleep(ms / 1000)
        return ms

    server.register("Sleep", sleep)

    def fail(x):
        raise ValueError("sensor 3 is offline")

    server.register("Fail", fail)
    server.register(Device, MyDevice())   # Measure, MoveTo, Sum, Split, Reset
    server.start(4)
    return server


class FutureTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = start_server()
        cls.peer = cls.server.endpoint

    @classmethod
    def tearDownClass(cls):
        cls.server.close()

    def test_one_line_calls(self):
        futures = [icp.call_async(self.peer, "Add", i, 1000) for i in range(50)]
        self.assertEqual([f.result(5) for f in futures], list(range(1000, 1050)))
        self.assertEqual(icp.call_raw_async(self.peer, "Add", icp.pack([1, 2])).result(5), icp.pack(3))
        self.assertEqual(icp.Peer(self.peer, timeout=2).call_async("Add", 40, 2).result(5), 42)

    def test_returns_before_the_reply(self):
        with Client(self.peer) as client:
            start = time.perf_counter()
            a = client.call_async("Sleep", 200)
            b = client.call_async("Sleep", 200)
            self.assertLess(time.perf_counter() - start, 0.1)
            self.assertEqual(a.result(5) + b.result(5), 400)
            self.assertLess(time.perf_counter() - start, 0.38)   # ran at the same time

    def test_typed(self):
        value, gain, unit = Measure.call_async(self.peer, 2, 4.0).result(5)
        self.assertEqual((value, gain, unit), (800, 4.0, "mV"))
        with Client(self.peer) as client:
            self.assertEqual(Measure.call_async(client, 1, 2.0).result(5), (200, 2.0, "mV"))
        with self.assertRaises(TypeError):
            Measure.call_async(self.peer, 1)   # argument count: raised at once

    def test_errors_come_from_the_future(self):
        with self.assertRaises(RemoteError) as ctx:
            icp.call_async(self.peer, "Fail", 1).result(5)
        self.assertIn("sensor 3 is offline", str(ctx.exception))
        with self.assertRaises(IcpError) as ctx:
            icp.call_async(self.peer, "Missing").result(5)
        self.assertEqual(ctx.exception.status, Status.NOT_FOUND)
        with self.assertRaises(IcpError) as ctx:
            icp.call_async("pc-b", "Add", 1, 2).result(5)   # not started: still a future
        self.assertEqual(ctx.exception.status, Status.NOT_FOUND)
        with Client(self.peer, timeout=0.05) as client:
            with self.assertRaises(IcpError) as ctx:
                client.call_async("Sleep", 300).result(5)
            self.assertEqual(ctx.exception.status, Status.TIMEOUT)

    def test_close_completes_running_calls(self):
        client = Client(self.peer, timeout=None)
        future = client.call_async("Sleep", 500)
        client.close()
        with self.assertRaises(IcpError) as ctx:
            future.result(5)
        self.assertEqual(ctx.exception.status, Status.DISCONNECTED)

    def test_done_callbacks_run_off_the_calling_thread(self):
        seen = []
        done = threading.Event()
        future = icp.call_async(self.peer, "Add", 1, 2)
        future.add_done_callback(lambda f: (seen.append(f.result()), done.set()))
        self.assertTrue(done.wait(5))
        self.assertEqual(seen, [3])


class AsyncioTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = start_server()
        cls.peer = cls.server.endpoint

    @classmethod
    def tearDownClass(cls):
        cls.server.close()

    def test_acall(self):
        async def main():
            results = await asyncio.gather(*(icp.acall(self.peer, "Add", i, 1) for i in range(20)))
            self.assertEqual(results, [i + 1 for i in range(20)])
            self.assertEqual(await Measure.acall(self.peer, 1, 3.0), (300, 3.0, "mV"))
            self.assertEqual(await icp.Peer(self.peer).acall("Add", 2, 2), 4)
            with self.assertRaises(RemoteError):
                await icp.acall(self.peer, "Fail", 1)

        asyncio.run(main())

    def test_event_loop_keeps_running_while_waiting(self):
        async def main():
            ticks = 0

            async def ticker():
                nonlocal ticks
                while True:
                    await asyncio.sleep(0.01)
                    ticks += 1

            task = asyncio.create_task(ticker())
            self.assertEqual(await icp.acall(self.peer, "Sleep", 200), 200)
            task.cancel()
            self.assertGreater(ticks, 5)

        asyncio.run(main())

    def test_async_interface_methods(self):
        async def main():
            device = icp.proxy(DeviceAsync, self.peer)   # the server serves the plain Device
            self.assertEqual(await device.Measure(1, 2.0), (200, 2.0, "mV"))
            self.assertEqual(await device.MoveTo(4.5, 1.0), MoveResult(0, 4.5))
            self.assertEqual(await device.Add(2, 3), 5)

        asyncio.run(main())



# ---- asynchronous handlers (Phase 3, task 2) -----------------------------------------------


class MyDeviceAsync(DeviceAsync):
    async def Measure(self, channel, gain):
        await asyncio.sleep(0.01)
        if channel == 99:
            raise ValueError("no channel 99")
        return 100 * channel, gain, "mV"

    async def MoveTo(self, target, speed):
        return MoveResult(0, target)

    async def Add(self, a, b):
        return a + b


class AsyncHandlerTest(unittest.TestCase):
    def test_async_handlers_free_the_worker(self):
        server = Server("tcp://127.0.0.1:0")

        async def slow_add(a, b):
            await asyncio.sleep(0.2)
            return a + b

        async def ping():
            await asyncio.sleep(0)

        async def fails(x):
            await asyncio.sleep(0)
            raise RuntimeError("failed later")

        async def raw_later(request):
            await asyncio.sleep(0)
            return request[::-1]

        server.register("SlowAdd", slow_add)
        server.register("Ping", ping)
        server.register("Fails", fails)
        server.register_raw("RawLater", raw_later)
        server.register("Lambda", lambda x: slow_add(x, 1))   # returns a coroutine: also async
        server.start(1)   # four 200 ms calls overlap only if the worker is free
        try:
            with Client(server.endpoint) as client:
                start = time.perf_counter()
                futures = [client.call_async("SlowAdd", i, 10) for i in range(4)]
                self.assertEqual([f.result(5) for f in futures], [10, 11, 12, 13])
                self.assertLess(time.perf_counter() - start, 0.6)
                self.assertIsNone(client.call("Ping"))
                with self.assertRaises(RemoteError) as ctx:
                    client.call("Fails", 1)
                self.assertIn("failed later", str(ctx.exception))
                self.assertEqual(client.call_raw("RawLater", b"abc"), b"cba")
                self.assertEqual(client.call("Lambda", 4), 5)
        finally:
            server.close()

    def test_async_typed_and_interface_handlers(self):
        server = Server("tcp://127.0.0.1:0")
        server.register(DeviceAsync, MyDeviceAsync())
        server.start(1)
        try:
            # A synchronous caller sees no difference.
            self.assertEqual(Measure.call(server.endpoint, 2, 3.0), (200, 3.0, "mV"))
            device = icp.proxy(Device, server.endpoint)   # only the methods it calls must exist
            self.assertEqual(device.MoveTo(1.5, 1.0), MoveResult(0, 1.5))
            with self.assertRaises(RemoteError):
                Measure.call(server.endpoint, 99, 1.0)

            async def main():
                proxy = icp.proxy(DeviceAsync, server.endpoint)
                self.assertEqual(await proxy.Add(2, 3), 5)

            asyncio.run(main())
        finally:
            server.close()

    def test_chain_calls_back_into_the_caller(self):
        # A -> B -> A with one worker on A (report Section 25.4).
        a = Server("tcp://127.0.0.1:0")
        b = Server("tcp://127.0.0.1:0")
        endpoints = {}
        a.register("Inner", lambda x: x + 1)

        async def outer(x):
            return 10 * await icp.acall(endpoints["b"], "Middle", x)

        a.register("Outer", outer)
        b.register("Middle", lambda x: icp.call(endpoints["a"], "Inner", x * 2))
        a.start(1)
        b.start(1)
        endpoints.update(a=a.endpoint, b=b.endpoint)
        try:
            self.assertEqual(icp.call(endpoints["a"], "Outer", 5), 110)
        finally:
            b.close()
            a.close()

    def test_handlers_run_on_the_application_loop(self):
        server = Server("tcp://127.0.0.1:0")
        seen = []

        async def where():
            seen.append(asyncio.get_running_loop())
            return 1

        server.register("Where", where)
        server.start()

        async def main():
            icp.set_event_loop(asyncio.get_running_loop())
            try:
                self.assertEqual(await icp.acall(server.endpoint, "Where"), 1)
                self.assertIs(seen[-1], asyncio.get_running_loop())
            finally:
                icp.set_event_loop(None)

        try:
            asyncio.run(main())
            self.assertEqual(icp.call(server.endpoint, "Where"), 1)   # the library's loop again
            self.assertIsNot(seen[-1], seen[0])
        finally:
            server.close()


if __name__ == "__main__":
    unittest.main()
