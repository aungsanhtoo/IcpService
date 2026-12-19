"""tools/icpcert.py (Phase 5, task 3): CA, requests made on the PC, signing, issuing,
renewing, revocation lists, listing what is due, passwords from the environment, and the
test PKI. Needs the package 'cryptography'."""

from __future__ import annotations

import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

try:
    from cryptography import x509
    from cryptography.x509.oid import ExtendedKeyUsageOID
    import icpcert  # noqa: E402
except ImportError:  # pragma: no cover
    icpcert = None


@unittest.skipIf(icpcert is None, "the package 'cryptography' is not installed")
class IcpCertTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.ca = self.dir / "pki"
        # Never ask in a terminal, and no passwords from the environment of whoever runs this.
        patcher = mock.patch.object(icpcert, "_ask", lambda *args, **kwargs: None)
        patcher.start()
        self.addCleanup(patcher.stop)
        env = mock.patch.dict(os.environ, {k: v for k, v in os.environ.items() if not k.startswith("ICPCERT_")},
                              clear=True)
        env.start()
        self.addCleanup(env.stop)

    def tearDown(self):
        self.tmp.cleanup()

    def run_cli(self, *args: str, status: int = 0) -> str:
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(icpcert.main(list(args)), status)
        return out.getvalue()

    def cert(self, path: Path) -> x509.Certificate:
        return x509.load_pem_x509_certificate(path.read_bytes())

    def test_issue_names_and_usage(self):
        self.run_cli("ca", "--dir", str(self.ca), "--name", "Plant CA")
        self.run_cli("issue", "--dir", str(self.ca), "pc-b", "--out", str(self.dir), "--ip", "10.0.0.7",
                     "--dns", "pc-b.plant.local")
        cert, ca = self.cert(self.dir / "pc-b.pem"), self.cert(self.ca / "ca.pem")
        self.assertEqual(cert.issuer, ca.subject)
        names = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
        self.assertEqual(names.get_values_for_type(x509.DNSName), ["pc-b", "pc-b.plant.local"])
        self.assertEqual([str(ip) for ip in names.get_values_for_type(x509.IPAddress)], ["10.0.0.7"])
        usage = cert.extensions.get_extension_for_class(x509.ExtendedKeyUsage).value
        self.assertIn(ExtendedKeyUsageOID.SERVER_AUTH, usage)
        self.assertIn(ExtendedKeyUsageOID.CLIENT_AUTH, usage)
        self.assertFalse(cert.extensions.get_extension_for_class(x509.BasicConstraints).value.ca)
        cert.verify_directly_issued_by(ca)

    def test_request_on_the_pc_then_sign(self):
        self.run_cli("ca", "--dir", str(self.ca))
        keys = self.dir / "pc-a"
        self.run_cli("request", "pc-a", "--out", str(keys), "--ip", "192.168.1.20")
        self.assertTrue((keys / "pc-a.key").is_file())
        self.run_cli("sign", "--dir", str(self.ca), str(keys / "pc-a.csr"))
        names = self.cert(keys / "pc-a.pem").extensions.get_extension_for_class(x509.SubjectAlternativeName).value
        self.assertIn("pc-a", names.get_values_for_type(x509.DNSName))
        self.assertEqual([str(ip) for ip in names.get_values_for_type(x509.IPAddress)], ["192.168.1.20"])

    def test_revoke_writes_the_list(self):
        self.run_cli("ca", "--dir", str(self.ca))
        self.run_cli("issue", "--dir", str(self.ca), "pc-lost", "--out", str(self.dir))
        serial = self.cert(self.dir / "pc-lost.pem").serial_number
        crl = x509.load_pem_x509_crl((self.ca / "crl.pem").read_bytes())
        self.assertIsNone(crl.get_revoked_certificate_by_serial_number(serial))
        self.run_cli("revoke", "--dir", str(self.ca), "pc-lost")
        crl = x509.load_pem_x509_crl((self.ca / "crl.pem").read_bytes())
        self.assertIsNotNone(crl.get_revoked_certificate_by_serial_number(serial))
        self.assertTrue(crl.is_signature_valid(self.cert(self.ca / "ca.pem").public_key()))
        listing = self.run_cli("list", "--dir", str(self.ca))
        self.assertIn("revoked", listing)
        with self.assertRaises(SystemExit):
            icpcert.main(["revoke", "--dir", str(self.ca), "pc-lost"])   # nothing valid left by that name

    def test_list_expiring(self):
        self.run_cli("ca", "--dir", str(self.ca))
        self.run_cli("issue", "--dir", str(self.ca), "soon", "--out", str(self.dir), "--days", "10")
        self.run_cli("issue", "--dir", str(self.ca), "later", "--out", str(self.dir))
        listing = self.run_cli("list", "--dir", str(self.ca), "--expiring", "30", status=1)
        self.assertIn("soon", listing)
        self.assertNotIn("later", listing)
        self.assertNotIn("crl.pem", listing)   # due only in its last 7 days
        icpcert.Authority(self.ca).write_crl(days=5)
        self.assertIn("crl.pem", self.run_cli("list", "--dir", str(self.ca), "--expiring", "30", status=1))
        icpcert.Authority(self.ca).write_crl()
        # Renewed: no longer due, and nothing else is either.
        self.run_cli("renew", "--dir", str(self.ca), "soon", "--out", str(self.dir))
        self.assertEqual(self.run_cli("list", "--dir", str(self.ca), "--expiring", "29"), "")

    def test_renew_keeps_key_and_names(self):
        self.run_cli("ca", "--dir", str(self.ca))
        keys = self.dir / "pc-a"
        self.run_cli("request", "pc-a", "--out", str(keys), "--ip", "192.168.1.20")
        self.run_cli("sign", "--dir", str(self.ca), str(keys / "pc-a.csr"), "--days", "20")
        old = self.cert(keys / "pc-a.pem")
        self.run_cli("renew", "--dir", str(self.ca), "pc-a", "--out", str(keys))
        new = self.cert(keys / "pc-a.pem")
        self.assertNotEqual(new.serial_number, old.serial_number)
        self.assertEqual(new.public_key(), old.public_key())   # the key on the PC still fits
        san = x509.SubjectAlternativeName
        self.assertEqual(new.extensions.get_extension_for_class(san).value,
                         old.extensions.get_extension_for_class(san).value)
        self.assertGreater(new.not_valid_after_utc, old.not_valid_after_utc)
        new.verify_directly_issued_by(self.cert(self.ca / "ca.pem"))
        with self.assertRaises(SystemExit):
            icpcert.main(["renew", "--dir", str(self.ca), "nobody", "--out", str(keys)])

    def test_passwords_from_the_environment(self):
        os.environ["ICPCERT_CA_PASSWORD"] = "pw"
        os.environ["ICPCERT_KEY_PASSWORD"] = "kpw"
        self.run_cli("ca", "--dir", str(self.ca))
        self.assertIn(b"ENCRYPTED", (self.ca / "ca.key").read_bytes())
        self.run_cli("issue", "--dir", str(self.ca), "x", "--out", str(self.dir))
        self.assertIn(b"ENCRYPTED", (self.dir / "x.key").read_bytes())
        del os.environ["ICPCERT_CA_PASSWORD"]
        with self.assertRaises(SystemExit):
            icpcert.main(["issue", "--dir", str(self.ca), "y", "--out", str(self.dir)])

    def test_one_ca_per_folder_and_password(self):
        self.run_cli("ca", "--dir", str(self.ca), "--ca-password", "pw")
        with self.assertRaises(SystemExit):
            icpcert.main(["ca", "--dir", str(self.ca)])
        with self.assertRaises(SystemExit):   # the encrypted CA key needs its password
            icpcert.main(["issue", "--dir", str(self.ca), "x", "--out", str(self.dir)])
        self.run_cli("issue", "--dir", str(self.ca), "--ca-password", "pw", "x", "--out", str(self.dir))

    def test_test_pki(self):
        self.run_cli("test-pki", str(self.ca))
        for name in ("ca.pem", "crl.pem", "server.pem", "server.key", "pc-a.pem", "pc-lost.pem", "expired.pem",
                     "soon.pem", "stale-crl.pem", "protected.key", "rogue/ca.pem", "rogue/pc-x.pem"):
            self.assertTrue((self.ca / name).is_file(), name)
        self.run_cli("test-pki", str(self.ca))   # made fresh again


if __name__ == "__main__":
    unittest.main()
