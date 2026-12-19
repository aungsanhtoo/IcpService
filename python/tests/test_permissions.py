"""Callers and permissions (Phase 5, task 2): Chain.caller and Chain.origin, Server.allow,
allow for the default server, set_require_tls, the audit log. Certificates: ICP_TEST_PKI
(tools/icpcert.py test-pki, the ctest fixture); the TLS tests skip without them."""

from __future__ import annotations

import getpass
import os
import sys
import threading
import time
import unittest
from pathlib import Path

import icpservice as icp
from icpservice import Client, IcpError, LogLevel, Server, Status, Tls

PKI = Path(os.environ.get("ICP_TEST_PKI", ""))
HAVE_PKI = (PKI / "ca.pem").is_file()


def tls(name: str) -> Tls:
    return Tls(PKI / "ca.pem", PKI / f"{name}.pem", PKI / f"{name}.key")


def whoami(_req: bytes) -> bytes:
    chain = icp.current_chain()
    return f"{chain.caller}|{chain.origin}".encode()


class PermissionsTest(unittest.TestCase):
    def make(self, endpoint: str, *methods: str) -> Server:
        server = Server(endpoint)
        for m in ("Whoami", *methods):
            server.register_raw(m, whoami)
        self.addCleanup(server.close)
        return server

    @unittest.skipUnless(HAVE_PKI, "no test certificates (ICP_TEST_PKI)")
    def test_caller_over_tls(self):
        server = self.make("tls://127.0.0.1:0")
        server.set_tls(tls("server"))
        server.start()
        with Client(server.endpoint, tls=tls("pc-a")) as a:
            self.assertEqual(a.call_raw("Whoami", b""), b"pc-a|pc-a")

    def test_no_caller_over_tcp(self):
        server = self.make("tcp://127.0.0.1:0")
        server.start()
        with Client(server.endpoint) as c:
            self.assertEqual(c.call_raw("Whoami", b""), b"|")

    @unittest.skipUnless(sys.platform == "win32", "pipes are Windows only")
    def test_caller_over_pipe_is_the_windows_account(self):
        server = self.make(f"pipe://icp-py-caller-{os.getpid()}")
        server.start()
        with Client(server.endpoint) as c:
            caller = c.call_raw("Whoami", b"").decode().split("|")[0]
        self.assertTrue(caller.lower().endswith("\\" + getpass.getuser().lower()), caller)

    @unittest.skipUnless(HAVE_PKI, "no test certificates (ICP_TEST_PKI)")
    def test_permissions(self):
        server = self.make("tls://127.0.0.1:0", "Move", "Motion.Home")
        server.set_tls(tls("server"))
        server.allow("Move", "pc-a")
        server.allow("Motion.*", "*")
        server.start()
        with Client(server.endpoint, tls=tls("pc-a")) as a, Client(server.endpoint, tls=tls("pc-b")) as b:
            self.assertEqual(a.call_raw("Move", b""), b"pc-a|pc-a")
            with self.assertRaises(IcpError) as e:
                b.call_raw("Move", b"")
            self.assertEqual(e.exception.status, Status.AUTH)
            self.assertIn("caller 'pc-b' may not call 'Move'", str(e.exception))
            self.assertEqual(b.call_raw("Motion.Home", b""), b"pc-b|pc-b")
            server.allow("Move", None)
            self.assertEqual(b.call_raw("Move", b""), b"pc-b|pc-b")
        with self.assertRaises(IcpError) as e:
            server.allow("Mo*ve", "pc-a")
        self.assertEqual(e.exception.status, Status.INVALID_ARG)

    @unittest.skipUnless(HAVE_PKI, "no test certificates (ICP_TEST_PKI)")
    def test_denied_calls_are_audited(self):
        lines: list[tuple[LogLevel, str]] = []
        lock = threading.Lock()

        def logger(level: LogLevel, message: str) -> None:
            with lock:
                lines.append((level, message))

        icp.set_logger(logger, LogLevel.INFO)
        self.addCleanup(icp.set_logger, None)
        server = self.make("tls://127.0.0.1:0", "Move")
        server.set_tls(tls("server"))
        server.allow("Move", "pc-a")
        server.start()
        with Client(server.endpoint, tls=tls("pc-b")) as b:
            with self.assertRaises(IcpError):
                b.call_raw("Move", b"")

        def found() -> bool:
            with lock:
                return any(level == LogLevel.WARN and "audit: denied" in m and "caller=pc-b method=Move" in m
                           for level, m in lines)

        deadline = time.monotonic() + 2
        while not found() and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertTrue(found(), lines)

    def test_require_tls(self):
        icp.set_require_tls(True)
        self.addCleanup(icp.set_require_tls, False)
        network = Server("tcp://0.0.0.0:0")
        self.addCleanup(network.close)
        with self.assertRaises(IcpError) as e:
            network.start()
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        with self.assertRaises(IcpError) as e:
            Client("tcp://192.0.2.1:9")
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        local = self.make("tcp://127.0.0.1:0")
        local.start()


if __name__ == "__main__":
    unittest.main()
