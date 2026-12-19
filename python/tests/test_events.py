"""Events (Phase 4, task 1): Server.publish, Client.subscribe (callbacks, drop counts,
close), Client.events (async iterator)."""

from __future__ import annotations

import asyncio
import threading
import time
import unittest

import icpservice as icp
from icpservice import Client, IcpError, Server, Status


def eventually(condition, timeout: float = 5.0) -> bool:
    until = time.monotonic() + timeout
    while not condition() and time.monotonic() < until:
        time.sleep(0.01)
    return condition()


class EventsTest(unittest.TestCase):
    def setUp(self):
        self.server = Server("tcp://127.0.0.1:0")
        self.server.start()
        self.client = Client(self.server.endpoint)

    def tearDown(self):
        self.client.close()
        self.server.close()

    def test_values_arrive_in_order(self):
        got = []
        with self.client.subscribe("temp", got.append) as sub:
            self.assertIsInstance(sub, icp.Subscription)
            self.assertEqual(sub.topic, "temp")
            for i in range(100):
                self.server.publish("temp", i)
            self.server.publish("temp", {"unit": "C", "values": [21.5, 22.0]})
            self.assertTrue(eventually(lambda: len(got) == 101))
        self.assertEqual(got[:100], list(range(100)))
        self.assertEqual(got[100], {"unit": "C", "values": [21.5, 22.0]})
        self.assertTrue(sub.closed)

    def test_raw_and_drop_count(self):
        got = []
        self.client.subscribe("raw", lambda data, dropped: got.append((data, dropped)), raw=True)
        self.server.publish_raw("raw", b"\x01\x02")
        self.server.publish_raw("raw")
        self.assertTrue(eventually(lambda: len(got) == 2))
        self.assertEqual(got, [(b"\x01\x02", 0), (b"", 0)])

    def test_close_stops_the_callback(self):
        got, marker = [], []
        sub = self.client.subscribe("t", got.append)
        self.server.publish("t", 1)
        self.assertTrue(eventually(lambda: got == [1]))
        sub.close()
        sub.close()   # idempotent
        for _ in range(20):
            self.server.publish("t", 2)
        self.client.subscribe("marker", marker.append)
        self.server.publish("marker", "m")   # after the marker a "t" event would have arrived
        self.assertTrue(eventually(lambda: marker == ["m"]))
        self.assertEqual(got, [1])
        self.client.subscribe("t", got.append)   # again
        self.server.publish("t", 3)
        self.assertTrue(eventually(lambda: got == [1, 3]))

    def test_callback_may_close_its_subscription(self):
        calls = []
        holder = {}

        def once(value):
            calls.append(value)
            holder["sub"].close()

        holder["sub"] = self.client.subscribe("t", once)
        for i in range(10):
            self.server.publish("t", i)
        marker = []
        self.client.subscribe("marker", marker.append)
        self.server.publish("marker", "m")
        self.assertTrue(eventually(lambda: marker == ["m"]))
        self.assertEqual(calls, [0])

    def test_errors(self):
        with self.assertRaises(IcpError) as e:
            self.server.publish("", 1)
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        self.client.subscribe("t", print)
        with self.assertRaises(IcpError) as e:
            self.client.subscribe("t", print)
        self.assertEqual(e.exception.status, Status.STATE)
        idle = Server("tcp://127.0.0.1:0")
        with self.assertRaises(IcpError) as e:
            idle.publish("t", 1)
        self.assertEqual(e.exception.status, Status.STATE)
        idle.close()

    def test_an_exception_in_the_callback_does_not_stop_the_events(self):
        got = []

        def flaky(value):
            if value == 1:
                raise ValueError("boom")
            got.append(value)

        import sys

        reported = []
        old_hook = sys.unraisablehook
        sys.unraisablehook = lambda u: reported.append(u.exc_value)
        try:
            self.client.subscribe("t", flaky)
            for i in range(3):
                self.server.publish("t", i)
            self.assertTrue(eventually(lambda: got == [0, 2]))
        finally:
            sys.unraisablehook = old_hook
        self.assertTrue(any(isinstance(e, ValueError) for e in reported))

    def test_closing_the_client_ends_its_subscriptions(self):
        from icpservice import _core

        running = threading.Event()
        release = threading.Event()
        done = []

        def slow(value):
            running.set()
            release.wait(5)
            done.append(value)

        client = Client(self.server.endpoint)
        sub = client.subscribe("t", slow)
        self.server.publish("t", 1)
        self.assertTrue(running.wait(5))
        threading.Timer(0.2, release.set).start()
        client.close()   # waits for the running callback
        self.assertEqual(done, [1])
        self.assertTrue(sub.closed)
        sub.close()   # nothing left to do
        self.assertNotIn(sub._key, _core._event_callbacks)

    def test_async_iterator(self):
        async def main():
            got = []

            async def consume():
                async for value in self.client.events("temp"):
                    got.append(value)
                    if len(got) == 3:
                        break

            task = asyncio.create_task(consume())
            # Publish until the subscription is in place, then three events.
            while not task.done() and not got:
                self.server.publish("temp", -1)
                await asyncio.sleep(0.02)
            for v in (1, 2, 3):
                self.server.publish("temp", v)
            await asyncio.wait_for(task, 5)
            return got

        got = asyncio.run(main())
        self.assertEqual(len(got), 3)
        self.assertEqual(got[0], -1)
        # Leaving the loop unsubscribed: the topic can be subscribed again.
        self.client.subscribe("temp", print).close()


if __name__ == "__main__":
    unittest.main()
