"""Cancellation (Phase 3, task 5): future.cancel() and asyncio task cancellation end a
call and tell the server; async handler tasks are cancelled, sync handlers check
icp.current_chain().cancelled."""

import asyncio
import threading
import time
import unittest

import icpservice as icp
from icpservice import Client, IcpError, Server, Status


class CancelTest(unittest.TestCase):
    def setUp(self):
        self.started = threading.Event()
        self.saw_cancel = threading.Event()
        self.runs = 0
        server = Server("tcp://127.0.0.1:0")
        self.server = server

        async def wait():
            self.runs += 1
            self.started.set()
            try:
                await asyncio.sleep(5)
            except asyncio.CancelledError:
                self.saw_cancel.set()
                raise
            return 0

        def poll():
            self.runs += 1
            self.started.set()
            chain = icp.current_chain()
            until = time.monotonic() + 5
            while not chain.cancelled and time.monotonic() < until:
                time.sleep(0.005)
            if chain.cancelled:
                self.saw_cancel.set()
            return 0

        async def relay():
            return await icp.acall(self.peer, "Wait", timeout=10)

        def count():
            self.runs += 1
            return 0

        server.register("Wait", wait)
        server.register("Poll", poll)
        server.register("Relay", relay)
        server.register("Count", count)
        server.start(4)
        self.peer = server.endpoint

    def tearDown(self):
        self.server.close()

    def test_status_value(self):
        self.assertEqual(Status.CANCELLED, 10)

    def test_future_cancel_ends_the_call_and_the_async_handler_task(self):
        future = icp.call_async(self.peer, "Wait", timeout=10)
        self.assertTrue(self.started.wait(5))
        self.assertTrue(future.cancel())
        self.assertTrue(future.cancelled())
        self.assertTrue(self.saw_cancel.wait(2), "the handler's task was not cancelled")

    def test_sync_handler_polls_cancelled(self):
        with Client(self.peer) as client:
            future = client.call_async("Poll")
            self.assertTrue(self.started.wait(5))
            future.cancel()
            self.assertTrue(self.saw_cancel.wait(2))

    def test_asyncio_task_cancel(self):
        async def main():
            task = asyncio.create_task(icp.acall(self.peer, "Wait", timeout=10))
            await asyncio.get_running_loop().run_in_executor(None, self.started.wait, 5)
            start = time.monotonic()
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task
            return time.monotonic() - start

        self.assertLess(asyncio.run(main()), 1)
        self.assertTrue(self.saw_cancel.wait(2))

    def test_cancel_travels_down_the_chain(self):
        future = icp.call_async(self.peer, "Relay", timeout=10)   # Relay awaits Wait
        self.assertTrue(self.started.wait(5))
        future.cancel()
        self.assertTrue(self.saw_cancel.wait(2), "the handler one hop down was not cancelled")

    def test_deadline_cancels_the_handler_task(self):
        start = time.monotonic()
        with self.assertRaises(IcpError) as caught:
            icp.call(self.peer, "Wait", timeout=0.3)
        # The caller's timer and the server's deadline end at about the same time: either the
        # call times out here, or the handler's "cancelled" reply arrives first (busy machines).
        error = caught.exception
        self.assertTrue(error.status == Status.TIMEOUT or
                        (error.status == Status.REMOTE and "cancelled" in error.message),
                        f"{error.status!r}: {error.message}")
        self.assertTrue(self.saw_cancel.wait(3))
        self.assertLess(time.monotonic() - start, 2)

    def test_closed_connection_cancels_its_requests(self):
        client = Client(self.peer)
        client.call_async("Poll")
        self.assertTrue(self.started.wait(5))
        client.close()
        self.assertTrue(self.saw_cancel.wait(2))

    def test_finished_call_cannot_be_cancelled(self):
        future = icp.call_async(self.peer, "Count")
        self.assertEqual(future.result(5), 0)
        self.assertFalse(future.cancel())

    def test_outside_a_handler_there_is_no_chain(self):
        self.assertIsNone(icp.current_chain())


if __name__ == "__main__":
    unittest.main()
