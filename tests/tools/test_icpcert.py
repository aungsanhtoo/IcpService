"""tools/icpcert.py (Phase 5, task 3): CA, requests made on the PC, signing, issuing,
revocation lists, listing, and the test PKI. Needs the package 'cryptography'."""

from __future__ import annotations

import io
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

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

    def tearDown(self):
        self.tmp.cleanup()

    def run_cli(self, *args: str) -> str:
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(icpcert.main(list(args)), 0)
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
        listing = self.run_cli("list", "--dir", str(self.ca), "--expiring", "30")
        self.assertIn("soon", listing)
        self.assertNotIn("later", listing)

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
                     "protected.key", "rogue/ca.pem", "rogue/pc-x.pem"):
            self.assertTrue((self.ca / name).is_file(), name)
        self.run_cli("test-pki", str(self.ca))   # made fresh again


if __name__ == "__main__":
    unittest.main()
