"""Level 3: call_raw, serve_raw, listen, and typed method descriptions.

The default server can listen once per process, so this module starts it once; shutdown
and interpreter exit run in child processes (test_process.py).
"""

import threading
import unittest
from concurrent.futures import ThreadPoolExecutor

import icpservice as icp
from icpservice import Direction, IcpError, MethodDescription, Param, PassMode, RemoteError, Server, Status, Type

from . import _default

ENDPOINT = None


def setUpModule():
    global ENDPOINT
    icp.serve_raw("Upper", lambda req: req.upper())   # before listen, unless another module listened first
    ENDPOINT = _default.endpoint()


class OneLineTest(unittest.TestCase):
    def test_listen_endpoint_has_a_port(self):
        self.assertTrue(ENDPOINT.startswith("tcp://127.0.0.1:"))
        self.assertFalse(ENDPOINT.endswith(":0"))

    def test_method_served_by_setup(self):
        self.assertEqual(icp.call_raw(ENDPOINT, "Upper", b"abc"), b"ABC")

    def test_method_served_after_listen(self):
        icp.serve_raw("Reverse", lambda req: req[::-1])
        self.assertEqual(icp.call_raw(ENDPOINT, "Reverse", b"abc"), b"cba")

    def test_serving_a_name_twice(self):
        icp.serve_raw("Once", lambda req: None)
        with self.assertRaises(IcpError):
            icp.serve_raw("Once", lambda req: None)

    def test_second_listen(self):
        with self.assertRaises(IcpError):
            icp.listen("tcp://127.0.0.1:0")

    def test_remote_error_keeps_its_text(self):
        def broken(_req):
            raise RuntimeError("bad channel 7")

        icp.serve_raw("Broken", broken)
        with self.assertRaises(RemoteError) as ctx:
            icp.call_raw(ENDPOINT, "Broken", b"x")
        self.assertIn("bad channel 7", str(ctx.exception))

    def test_unknown_method(self):
        with self.assertRaises(IcpError) as ctx:
            icp.call_raw(ENDPOINT, "Nope", b"x")
        self.assertEqual(ctx.exception.status, Status.NOT_FOUND)
        self.assertIn("Nope", str(ctx.exception))

    def test_peer_name_needs_configuration(self):
        with self.assertRaises(IcpError) as ctx:
            icp.call_raw("pc-b", "Upper", b"x")
        self.assertEqual(ctx.exception.status, Status.NOT_FOUND)

    def test_configure_is_not_available_yet(self):
        with self.assertRaises(IcpError) as ctx:
            icp.configure("peers.toml")
        self.assertEqual(ctx.exception.status, Status.STATE)

    def test_call_to_closed_port(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.start()
            endpoint = server.endpoint
        with self.assertRaises(IcpError) as ctx:
            icp.call_raw(endpoint, "Upper", b"x", timeout=5)
        self.assertIn(ctx.exception.status, (Status.DISCONNECTED, Status.TIMEOUT))

    def test_one_line_call_to_a_level2_server(self):
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw("Len", lambda req: str(len(req)).encode())
            server.start()
            self.assertEqual(icp.call_raw(server.endpoint, "Len", b"hello"), b"5")

    def test_python_calls_python_from_a_handler(self):
        # A handler that calls another method on the same default server (2 workers).
        icp.serve_raw("Outer", lambda req: b"<" + icp.call_raw(ENDPOINT, "Upper", req) + b">")
        self.assertEqual(icp.call_raw(ENDPOINT, "Outer", b"x"), b"<X>")

    def test_many_threads_share_the_pool(self):
        def work(t):
            for i in range(100):
                self.assertEqual(icp.call_raw(ENDPOINT, "Upper", f"t{t}-{i}".encode()), f"T{t}-{i}".encode())

        with ThreadPoolExecutor(8) as pool:
            list(pool.map(work, range(8)))

    def test_results_do_not_leak_between_threads(self):
        errors = []

        def work(t):
            try:
                for _ in range(50):
                    if t % 2:
                        assert icp.call_raw(ENDPOINT, "Upper", b"ok") == b"OK"
                    else:
                        try:
                            icp.call_raw(ENDPOINT, "Nope", b"x")
                        except IcpError as ex:
                            assert ex.status == Status.NOT_FOUND
            except AssertionError as ex:
                errors.append(ex)

        threads = [threading.Thread(target=work, args=(t,)) for t in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])

    def test_set_logger_accepts_and_clears(self):
        icp.set_logger(lambda level, text: None, icp.LogLevel.DEBUG)
        icp.set_logger(None)


MEASURE = MethodDescription("Measure", 1, Type.I32, [
    Param("channel", Type.I32),
    Param("gain", Type.F64, Direction.INOUT),
    Param("unit", Type.STRING, Direction.OUT),
])


class MethodDescriptionTest(unittest.TestCase):
    def test_signature_matches_golden_value(self):
        # Measure@1(in i32,inout f64,out string)->i32, the same value as in C++ and C#.
        self.assertEqual(MEASURE.signature, 0x32CA1932FCE7092F)

    def test_names_are_not_part_of_the_signature(self):
        renamed = MethodDescription("Measure", 1, Type.I32, [
            Param("ch", Type.I32), Param("g", Type.F64, Direction.INOUT), Param("u", Type.STRING, Direction.OUT)])
        self.assertEqual(renamed.signature, MEASURE.signature)
        self.assertNotEqual(MethodDescription("Measure", 2, Type.I32, MEASURE.params).signature, MEASURE.signature)

    def test_invalid_description(self):
        bad = MethodDescription("Bad", 1, Type.VOID, [Param("x", Type.I32, Direction.OUT, optional=True)])
        with self.assertRaises(IcpError) as ctx:
            bad.signature
        self.assertEqual(ctx.exception.status, Status.INVALID_ARG)

    def test_remote_reference_is_refused_until_its_phase(self):
        method = MethodDescription("Open", 1, Type.VOID, [
            Param("session", Type.OBJECT, type_name="Session", pass_mode=PassMode.REMOTE_REF)])
        with Server("tcp://127.0.0.1:0") as server:
            with self.assertRaises(IcpError):
                server.register_raw(method, lambda req: None)
            server.register_raw("Open", lambda req: None)   # the name stays free

    def test_typed_request_is_checked_by_the_library(self):
        # Hand-written MessagePack, so this module needs no msgpack package:
        #   {"sig": <u64>, "a": [1, 2.0]}  ->  map(2) "sig" u64 "a" array(2) 1 f64(2.0)
        import struct

        def request(sig, count):
            body = b"\x82\xa3sig\xcf" + struct.pack(">Q", sig) + b"\xa1a" + bytes([0x90 | count]) + b"\x01"
            return body + (b"\xcb" + struct.pack(">d", 2.0) if count == 2 else b"")

        reply = b"\x82\xa1r\x00\xa1o\x92\xcb" + struct.pack(">d", 2.2) + b"\xa2mV"
        with Server("tcp://127.0.0.1:0") as server:
            server.register_raw(MEASURE, lambda req: reply)
            server.start()
            with icp.Client(server.endpoint) as client:
                self.assertEqual(client.call_raw("Measure", request(MEASURE.signature, 2)), reply)
                with self.assertRaises(IcpError) as ctx:
                    client.call_raw("Measure", request(0x1234, 2))
                self.assertEqual(ctx.exception.status, Status.PROTOCOL)
                self.assertIn("signature mismatch", str(ctx.exception))
                with self.assertRaises(IcpError) as ctx:
                    client.call_raw("Measure", request(MEASURE.signature, 1))
                self.assertEqual(ctx.exception.status, Status.PROTOCOL)


if __name__ == "__main__":
    unittest.main()
