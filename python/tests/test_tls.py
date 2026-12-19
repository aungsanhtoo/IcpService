"""TLS (Phase 5, task 1): tls:// with Tls, Server.set_tls, Client(tls=...), set_tls for the
one-line calls. Certificates: ICP_TEST_PKI (tools/icpcert.py test-pki, the ctest fixture)."""

from __future__ import annotations

import os
import unittest
from pathlib import Path

import icpservice as icp
from icpservice import Client, IcpError, Server, Status, Tls

PKI = Path(os.environ.get("ICP_TEST_PKI", ""))


def tls(name: str, ca: str = "ca.pem", **kw) -> Tls:
    return Tls(PKI / ca, PKI / f"{name}.pem", PKI / f"{name}.key", **kw)


@unittest.skipUnless((PKI / "ca.pem").is_file(), "no test certificates (ICP_TEST_PKI)")
class TlsTest(unittest.TestCase):
    def start(self, server_tls: Tls, token: str | None = None) -> Server:
        server = Server("tls://127.0.0.1:0", token)
        server.register_raw("Echo", lambda req: req)
        server.set_tls(server_tls)
        server.start()
        self.addCleanup(server.close)
        return server

    def test_round_trip(self):
        server = self.start(tls("server"))
        self.assertTrue(server.endpoint.startswith("tls://127.0.0.1:"))
        with Client(server.endpoint, tls=tls("pc-a")) as client:
            self.assertEqual(client.call_raw("Echo", b"hello over TLS"), b"hello over TLS")

    def test_allowlist_and_other_ca(self):
        server = self.start(tls("server", peers=["pc-a"]))
        with Client(server.endpoint, tls=tls("pc-a")) as client:
            self.assertEqual(client.call_raw("Echo", b"ok"), b"ok")
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("pc-b"))
        self.assertEqual(e.exception.status, Status.AUTH)
        self.assertIn("'pc-b' is not allowed", str(e.exception))
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("rogue/pc-x", "rogue/ca.pem"))
        self.assertEqual(e.exception.status, Status.AUTH)

    def test_revoked_and_server_name(self):
        server = self.start(tls("server", crl=PKI / "crl.pem"))
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("pc-lost"))
        self.assertEqual(e.exception.status, Status.AUTH)
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("pc-a", peers="motion-pc"))
        self.assertEqual(e.exception.status, Status.AUTH)

    def test_configuration_errors(self):
        plain = Server("tcp://127.0.0.1:0")
        self.addCleanup(plain.close)
        with self.assertRaises(IcpError) as e:
            plain.set_tls(tls("server"))
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        server = self.start(tls("server"))
        with self.assertRaises(IcpError) as e:
            server.set_tls(tls("server"))
        self.assertEqual(e.exception.status, Status.STATE)
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint)   # tls:// without a certificate
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("nobody"))
        self.assertEqual(e.exception.status, Status.INVALID_ARG)
        self.assertIn("nobody.pem", str(e.exception))

    def test_token_still_required(self):
        server = self.start(tls("server"), token="s3cret")
        with self.assertRaises(IcpError) as e:
            Client(server.endpoint, tls=tls("pc-a"))
        self.assertEqual(e.exception.status, Status.AUTH)
        with Client(server.endpoint, "s3cret", tls=tls("pc-a")) as client:
            self.assertEqual(client.call_raw("Echo", b"both"), b"both")

    def test_one_line_calls(self):
        server = self.start(tls("server"))
        icp.set_tls(tls("pc-a"))
        try:
            self.assertEqual(icp.call_raw(server.endpoint, "Echo", b"pooled"), b"pooled")
        finally:
            icp.set_tls(None)


if __name__ == "__main__":
    unittest.main()
