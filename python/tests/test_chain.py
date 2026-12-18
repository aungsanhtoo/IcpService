"""Call chaining (Phase 3, task 4): trace ID, hop and deadline travel with the calls a
handler makes, also from async def handlers after an await; loops stop; errors show
where they came from."""

import asyncio
import threading
import time
import unittest

import icpservice as icp
from icpservice import IcpError, RemoteError, Server, Status

ARROW = " \u2190 "


def describe() -> str:
    chain = icp.current_chain()
    if chain is None:
        return "none"
    left = -1 if chain.remaining is None else round(chain.remaining * 1000)
    return f"{chain.trace} {chain.hop} {left}"


def parse(part: str):
    trace, hop, left = part.split(" ")
    return trace, int(hop), int(left)


class ChainTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.loops = 0
        cls.nested = None
        cls.nested_done = threading.Event()
        server = Server("tcp://127.0.0.1:0")
        cls.server = server

        def relay():
            return describe() + ";" + icp.call(cls.peer, "Here")

        async def async_relay():
            own = describe()
            await asyncio.sleep(0.02)
            via_await = await icp.acall(cls.peer, "Here")
            via_task = await asyncio.create_task(icp.acall(cls.peer, "Here"))   # tasks copy the context
            return ";".join([own, via_await, via_task, describe()])

        def sleep(ms):
            time.sleep(ms / 1000)
            return ms

        async def deadline():
            start = time.perf_counter()
            try:
                await icp.acall(cls.peer, "Sleep", 2000, timeout=10)
                cls.nested = (Status.OK, time.perf_counter() - start)
            except IcpError as ex:
                cls.nested = (ex.status, time.perf_counter() - start)
                raise
            except asyncio.CancelledError:   # task 5: the deadline also cancels the handler
                cls.nested = (Status.CANCELLED, time.perf_counter() - start)
                raise
            finally:
                cls.nested_done.set()

        async def loop():
            cls.loops += 1
            return await icp.acall(cls.peer, "Loop", timeout=10)

        def detect():
            raise RuntimeError("model not loaded")

        async def inspect():
            return await icp.acall(cls.peer, "Detect")

        server.register("Here", describe)
        server.register("Relay", relay)
        server.register("AsyncRelay", async_relay)
        server.register("Sleep", sleep)
        server.register("Deadline", deadline)
        server.register("Loop", loop)
        server.register("Detect", detect)
        server.register("Inspect", inspect)
        server.start(4)
        cls.peer = server.endpoint

    @classmethod
    def tearDownClass(cls):
        cls.server.close()

    def test_outside_a_handler_there_is_no_chain(self):
        self.assertIsNone(icp.current_chain())

    def test_sync_handler_passes_the_chain_on(self):
        own, nested = (parse(p) for p in icp.call(self.peer, "Relay", timeout=5).split(";"))
        self.assertEqual(len(own[0]), 16)
        self.assertEqual(nested[0], own[0])
        self.assertEqual((own[1], nested[1]), (0, 1))
        self.assertTrue(0 < own[2] <= 5000, own)
        self.assertTrue(0 < nested[2] <= own[2], (own, nested))

    def test_async_handler_keeps_the_chain_across_await(self):
        parts = [parse(p) for p in icp.call(self.peer, "AsyncRelay").split(";")]
        self.assertEqual(len(parts), 4)
        self.assertEqual({p[0] for p in parts}, {parts[0][0]})
        self.assertEqual([p[1] for p in parts], [0, 1, 1, 0])

    def test_without_timeout_there_is_no_deadline(self):
        own, nested = (parse(p) for p in icp.call(self.peer, "Relay", timeout=None).split(";"))
        self.assertEqual(own[2], -1)
        self.assertTrue(0 < nested[2] <= 5000, nested)   # the nested call's own timeout

    def test_deadline_cuts_the_timeout_of_nested_calls(self):
        with self.assertRaises(IcpError) as ctx:
            icp.call(self.peer, "Deadline", timeout=0.5)
        self.assertIn(ctx.exception.status, (Status.TIMEOUT, Status.REMOTE))   # whichever reply came first
        self.assertTrue(self.nested_done.wait(10))
        status, took = self.nested
        self.assertIn(status, (Status.TIMEOUT, Status.CANCELLED))   # not the 2 s of Sleep
        self.assertLess(took, 1.5)

    def test_loop_stops_after_eight_hops(self):
        with self.assertRaises(RemoteError) as ctx:
            icp.call(self.peer, "Loop", timeout=10)
        self.assertIn("deeper than 8 hops", str(ctx.exception))
        self.assertEqual(type(self).loops, 9)

    def test_error_shows_where_it_came_from(self):
        with self.assertRaises(RemoteError) as direct:
            icp.call(self.peer, "Detect")
        self.assertEqual(str(direct.exception), "model not loaded")
        with self.assertRaises(RemoteError) as chained:
            icp.call(self.peer, "Inspect")
        self.assertEqual(str(chained.exception), "Inspect" + ARROW + "Detect: model not loaded")


if __name__ == "__main__":
    unittest.main()
