"""Level 2: Server and Client over the C interface."""

import gc
import os
import sys
import threading
import time
import unittest
import uuid
from concurrent.futures import ThreadPoolExecutor

import icpservice as icp
from icpservice import Client, IcpError, RemoteError, Server, Status


def start_echo(endpoint="tcp://127.0.0.1:0", token=None, workers=0):
    server = Server(endpoint, token)
    server.register_raw("Echo", lambda req: req)
    server.start(workers)
    return server


class ServerClientTest(unittest.TestCase):
    def test_echo_over_tcp(self):
        with start_echo() as server:
            self.assertTrue(server.endpoint.startswith("tcp://127.0.0.1:"))
            self.assertFalse(server.endpoint.endswith(":0"))
            with Client(server.endpoint) as client:
                self.assertEqual(client.call_raw("Echo", b"hello"), b"hello")
                self.assertEqual(client.call_raw("Echo", b""), b"")
                self.assertEqual(client.call_raw("Echo", bytearray(b"ba")), b"ba")
                self.assertEqual(client.call_raw("Echo", memoryview(b"mv")), b"mv")

    def test_echo_over_named_pipe(self):
        endpoint = f"pipe://IcpService.PyTests.{os.getpid()}.{uuid.uuid4().hex}"
        if sys.platform != "win32":
            # Named pipes are Windows only (until Phase 6): the server refuses them when created.
            with self.assertRaises(IcpError) as ctx:
                Server(endpoint)
            self.assertEqual(ctx.exception.status, Status.INVALID_ARG)
            return
        with start_echo(endpoint), Client(endpoint) as client:
            self.assertEqual(client.call_raw("Echo", b"pipe"), b"pipe")

    def test_pipe_access(self):
        with Server("tcp://127.0.0.1:0") as tcp:
            with self.assertRaises(IcpError) as ctx:
                tcp.set_pipe_access("Users")
            self.assertEqual(ctx.exception.status, Status.INVALID_ARG)
        if sys.platform != "win32":
            return
        endpoint = f"pipe://IcpService.PyTests.{os.getpid()}.{uuid.uuid4().hex}"
        with Server(endpoint) as server:
            with self.assertRaises(IcpError) as ctx:
                server.set_pipe_access("NoSuchAccount.IcpService.Test")
            self.assertEqual(ctx.exception.status, Status.INVALID_ARG)
            server.set_pipe_access(r"BUILTIN\Users")
            server.register_raw("Echo", lambda req: req)
            server.start()
            with self.assertRaises(IcpError) as ctx:
                server.set_pipe_access(None)
            self.assertEqual(ctx.exception.status, Status.STATE)
            with Client(endpoint) as client:
                self.assertEqual(client.call_raw("Echo", b"pipe"), b"pipe")

    def test_endpoint_is_none_before_start(self):
        with Server("tcp://127.0.0.1:0") as server:
            self.assertIsNone(server.endpoint)

    def test_bad_endpoint(self):
        with self.assertRaises(IcpError) as ctx:
            Server("udp://nowhere")
        self.assertEqual(ctx.exception.status, Status.INVALID_ARG)
        self.assertTrue(str(ctx.exception))

    def test_unknown_method(self):
        with start_echo() as server, Client(server.endpoint) as client:
            with self.assertRaises(IcpError) as ctx:
                client.call_raw("Missing", b"x")
            self.assertEqual(ctx.exception.status, Status.NOT_FOUND)
            self.assertIn("Missing", str(ctx.exception))

    def test_handler_exception_becomes_remote_error(self):
        def fail(_req):
            raise ValueError("sensor not ready")

        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Fail", fail)
            server.start()
            with Client(server.endpoint) as client:
                with self.assertRaises(RemoteError) as ctx:
                    client.call_raw("Fail", b"x")
                self.assertEqual(ctx.exception.status, Status.REMOTE)
                self.assertIn("sensor not ready", str(ctx.exception))
                with self.assertRaises(RemoteError):   # the connection stays usable
                    client.call_raw("Fail", b"y")

    def test_exception_without_text_sends_its_type(self):
        def fail(_req):
            raise KeyError()

        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Fail", fail)
            server.start()
            with Client(server.endpoint) as client, self.assertRaises(RemoteError) as ctx:
                client.call_raw("Fail")
            self.assertIn("KeyError", str(ctx.exception))

    def test_none_reply_is_empty(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Void", lambda _req: None)
            server.start()
            with Client(server.endpoint) as client:
                self.assertEqual(client.call_raw("Void", b"x"), b"")

    def test_wrong_reply_type_becomes_remote_error(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Bad", lambda _req: "not bytes")
            server.start()
            with Client(server.endpoint) as client, self.assertRaises(RemoteError):
                client.call_raw("Bad", b"x")

    def test_register_twice(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Echo", lambda req: req)
            with self.assertRaises(IcpError):
                server.register_raw("Echo", lambda req: req)

    def test_wrong_token(self):
        with start_echo(token="secret") as server:
            with self.assertRaises(IcpError) as ctx:
                Client(server.endpoint, token="wrong")
            self.assertEqual(ctx.exception.status, Status.AUTH)
            with Client(server.endpoint, token="secret") as client:
                self.assertEqual(client.call_raw("Echo", b"ok"), b"ok")

    def test_timeout(self):
        release = threading.Event()

        def slow(_req):
            release.wait(5)
            return None

        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Slow", slow)
            server.start()
            with Client(server.endpoint) as client:
                with self.assertRaises(IcpError) as ctx:
                    client.call_raw("Slow", b"x", timeout=0.1)
                self.assertEqual(ctx.exception.status, Status.TIMEOUT)
                client.timeout = 0.1
                with self.assertRaises(IcpError):
                    client.call_raw("Slow", b"x")
            release.set()

    def test_negative_timeout_is_rejected(self):
        with start_echo() as server, Client(server.endpoint) as client, self.assertRaises(ValueError):
            client.call_raw("Echo", b"x", timeout=-1)

    def test_notify(self):
        received = threading.Event()
        seen = []

        def event(req):
            seen.append(req)
            received.set()

        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Event", event)
            server.start()
            with Client(server.endpoint) as client:
                client.notify_raw("Event", b"fired")
                self.assertTrue(received.wait(5))
        self.assertEqual(seen, [b"fired"])

    def test_stopped_server_disconnects_client(self):
        with start_echo() as server, Client(server.endpoint) as client:
            server.stop()
            server.stop()   # idempotent
            # The call connects again and nothing listens: refused at once on Linux; on
            # Windows a refused connect is retried for about 2 s, so it may time out first.
            with self.assertRaises(IcpError) as ctx:
                client.call_raw("Echo", b"x", timeout=2)
            self.assertIn(ctx.exception.status, (Status.DISCONNECTED, Status.TIMEOUT))

    def test_set_heartbeat_checks_its_arguments(self):
        with self.assertRaises(IcpError) as ctx:
            icp.set_heartbeat(3, 1)
        self.assertEqual(ctx.exception.status, Status.INVALID_ARG)
        with self.assertRaises(IcpError):
            icp.set_heartbeat(0, 3)
        icp.set_heartbeat(1, 3)   # the default

    def test_client_connects_again_after_the_server_restarted(self):
        server = start_echo()
        endpoint = server.endpoint
        with Client(endpoint) as client:
            self.assertEqual(client.call_raw("Echo", b"a"), b"a")
            server.close()   # the connection closes
            with self.assertRaises(IcpError) as ctx:
                client.call_raw("Echo", b"b", timeout=0.5)
            self.assertIn(ctx.exception.status, (Status.DISCONNECTED, Status.TIMEOUT))

            # A new server on the same endpoint: the same client connects again.
            again = None
            for _ in range(50):
                try:
                    again = start_echo(endpoint)
                    break
                except IcpError:
                    time.sleep(0.05)   # port not free yet
            self.assertIsNotNone(again)
            with again:
                self.assertEqual(client.call_raw("Echo", b"c"), b"c")

    def test_stop_inside_own_handler(self):
        seen = []
        server = Server("tcp://127.0.0.1:0")

        def stop_me(_req):
            try:
                server.stop()
            except IcpError as ex:
                seen.append(ex.status)

        with server:
            server.register_raw("StopMe", stop_me)
            server.start()
            with Client(server.endpoint) as client:
                client.call_raw("StopMe", b"x")
        self.assertEqual(seen, [Status.STATE])

    def test_close_inside_own_handler(self):
        server = Server("tcp://127.0.0.1:0")

        def quit_(_req):
            server.close()
            return b"bye"

        server.register_raw("Quit", quit_)
        server.start()
        with Client(server.endpoint) as client:
            # Connections close as the server goes: the reply may or may not arrive
            # (as in the native test Rpc.StopFromHandlerIsRefusedDestroyIsDeferred).
            try:
                self.assertEqual(client.call_raw("Quit", b"x"), b"bye")
            except IcpError as ex:
                self.assertEqual(ex.status, Status.DISCONNECTED)
        self.assertTrue(server.closed)
        with self.assertRaises(ValueError):
            server.start()

    def test_use_after_close(self):
        server = start_echo()
        client = Client(server.endpoint)
        client.close()
        server.close()
        server.close()   # idempotent
        with self.assertRaises(ValueError):
            client.call_raw("Echo", b"x")
        with self.assertRaises(ValueError):
            server.register_raw("Other", lambda req: req)

    def test_concurrent_calls_on_one_client(self):
        with start_echo(workers=4) as server, Client(server.endpoint) as client:
            def work(t):
                for i in range(100):
                    message = f"{t}:{i}".encode()
                    self.assertEqual(client.call_raw("Echo", message), message)

            with ThreadPoolExecutor(8) as pool:
                list(pool.map(work, range(8)))

    def test_handlers_survive_garbage_collection(self):
        calls = []
        with Server("tcp://127.0.0.1:0") as server:
            # The lambda is referenced only by the binding's handler table.
            server.register_raw("Count", lambda _req: (calls.append(1), str(len(calls)).encode())[1])
            server.start()
            with Client(server.endpoint) as client:
                for i in range(1, 30):
                    gc.collect()
                    self.assertEqual(client.call_raw("Count", b"x"), str(i).encode())

    def test_closed_server_releases_its_handlers(self):
        from icpservice import _core

        before = len(_core._handlers)
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("A", lambda req: req)
            server.register_raw("B", lambda req: req)
            self.assertEqual(len(_core._handlers), before + 2)
        self.assertEqual(len(_core._handlers), before)

    def test_large_payload(self):
        big = os.urandom(4 * 1024 * 1024)
        with start_echo() as server, Client(server.endpoint) as client:
            self.assertEqual(client.call_raw("Echo", big, timeout=20), big)


if __name__ == "__main__":
    unittest.main()
