"""icpcert - certificates for IcpService tls:// endpoints (report Section 19.6).

A private certificate authority (CA) signs one certificate per PC or device. Every peer
trusts the CA, and servers list which names may connect. Needs the Python package
``cryptography`` (``pip install cryptography``).

    python tools/icpcert.py ca      --dir pki                    # once, on a protected machine
    python tools/icpcert.py request pc-a --out keys              # on pc-a: key + request
    python tools/icpcert.py sign    --dir pki keys/pc-a.csr      # on the CA machine
    python tools/icpcert.py issue   --dir pki pc-b --ip 10.0.0.7 # key and certificate in one go
    python tools/icpcert.py revoke  --dir pki pc-a               # then copy pki/crl.pem to servers
    python tools/icpcert.py list    --dir pki --expiring 30
    python tools/icpcert.py test-pki build/test-pki              # everything the tests need

The CA folder holds ``ca.pem`` (give it to every peer), ``ca.key`` (keep it offline),
``index.json`` (what was issued and revoked) and ``crl.pem`` (the revocation list). A
certificate's names are its subject alternative names: the device name as a DNS name, plus
any ``--dns`` and ``--ip`` given; peers check them (see icp_tls_config in icpservice.h).
"""

from __future__ import annotations

import argparse
import datetime as dt
import ipaddress
import json
import sys
from pathlib import Path

try:
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID
except ImportError:  # pragma: no cover - reported to the user
    sys.exit("icpcert needs the 'cryptography' package: python -m pip install cryptography")

CA_DAYS = 3650        # 10 years
CERT_DAYS = 397       # about 13 months: renew yearly
CRL_DAYS = 30         # servers need a new list within this time


def _now() -> dt.datetime:
    return dt.datetime.now(dt.timezone.utc)


def _new_key() -> ec.EllipticCurvePrivateKey:
    return ec.generate_private_key(ec.SECP256R1())


def _write_key(path: Path, key, password: str | None) -> None:
    encryption = (serialization.BestAvailableEncryption(password.encode()) if password
                  else serialization.NoEncryption())
    path.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, encryption))


def _write_pem(path: Path, obj) -> None:
    path.write_bytes(obj.public_bytes(serialization.Encoding.PEM))


def _san(name: str, dns: list[str], ips: list[str]) -> x509.SubjectAlternativeName:
    entries: list[x509.GeneralName] = []
    for value in [name, *dns, *ips]:
        try:
            entry: x509.GeneralName = x509.IPAddress(ipaddress.ip_address(value))
        except ValueError:
            entry = x509.DNSName(value)
        if entry not in entries:
            entries.append(entry)
    return x509.SubjectAlternativeName(entries)


class Authority:
    """A CA folder: ca.pem, ca.key, index.json, crl.pem."""

    def __init__(self, folder: Path, password: str | None = None) -> None:
        self.folder = folder
        self.password = password

    @property
    def cert_path(self) -> Path:
        return self.folder / "ca.pem"

    def create(self, name: str, days: int = CA_DAYS) -> None:
        if self.cert_path.exists():
            raise SystemExit(f"{self.cert_path} exists already: one CA per folder")
        self.folder.mkdir(parents=True, exist_ok=True)
        key = _new_key()
        subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)])
        cert = (x509.CertificateBuilder()
                .subject_name(subject).issuer_name(subject)
                .public_key(key.public_key())
                .serial_number(x509.random_serial_number())
                .not_valid_before(_now() - dt.timedelta(minutes=5))
                .not_valid_after(_now() + dt.timedelta(days=days))
                .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
                .add_extension(x509.KeyUsage(digital_signature=False, content_commitment=False,
                                             key_encipherment=False, data_encipherment=False,
                                             key_agreement=False, key_cert_sign=True, crl_sign=True,
                                             encipher_only=False, decipher_only=False), critical=True)
                .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), critical=False)
                .sign(key, hashes.SHA256()))
        _write_key(self.folder / "ca.key", key, self.password)
        _write_pem(self.cert_path, cert)
        self._save_index([])
        self.write_crl()

    def _load(self):
        if not self.cert_path.exists():
            raise SystemExit(f"no CA in {self.folder}: run 'icpcert.py ca --dir {self.folder}' first")
        cert = x509.load_pem_x509_certificate(self.cert_path.read_bytes())
        try:
            key = serialization.load_pem_private_key((self.folder / "ca.key").read_bytes(),
                                                     self.password.encode() if self.password else None)
        except (TypeError, ValueError):
            raise SystemExit(f"cannot open {self.folder / 'ca.key'}: wrong or missing --ca-password") from None
        return cert, key

    def _index(self) -> list[dict]:
        path = self.folder / "index.json"
        return json.loads(path.read_text(encoding="utf-8")) if path.exists() else []

    def _save_index(self, entries: list[dict]) -> None:
        (self.folder / "index.json").write_text(json.dumps(entries, indent=2) + "\n", encoding="utf-8")

    def sign(self, csr: x509.CertificateSigningRequest, name: str, dns: list[str], ips: list[str],
             days: int = CERT_DAYS) -> x509.Certificate:
        if not csr.is_signature_valid:
            raise SystemExit("the request's signature is invalid")
        ca_cert, ca_key = self._load()
        not_after = min(_now() + dt.timedelta(days=days), ca_cert.not_valid_after_utc)
        not_before = min(_now() - dt.timedelta(minutes=5), not_after - dt.timedelta(days=1))   # days < 0: expired
        cert = (x509.CertificateBuilder()
                .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)]))
                .issuer_name(ca_cert.subject)
                .public_key(csr.public_key())
                .serial_number(x509.random_serial_number())
                .not_valid_before(not_before)
                .not_valid_after(not_after)
                .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
                .add_extension(x509.KeyUsage(digital_signature=True, content_commitment=False,
                                             key_encipherment=False, data_encipherment=False,
                                             key_agreement=False, key_cert_sign=False, crl_sign=False,
                                             encipher_only=False, decipher_only=False), critical=True)
                # A PC is often server and client at once: the certificate serves both.
                .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH,
                                                      ExtendedKeyUsageOID.CLIENT_AUTH]), critical=False)
                .add_extension(_san(name, dns, ips), critical=False)
                .add_extension(x509.SubjectKeyIdentifier.from_public_key(csr.public_key()), critical=False)
                .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(ca_key.public_key()),
                               critical=False)
                .sign(ca_key, hashes.SHA256()))
        entries = self._index()
        entries.append({"name": name, "serial": format(cert.serial_number, "x"),
                        "not_after": cert.not_valid_after_utc.isoformat(), "revoked": None})
        self._save_index(entries)
        return cert

    def issue(self, name: str, out: Path, dns: list[str], ips: list[str], days: int = CERT_DAYS,
              key_password: str | None = None) -> tuple[Path, Path]:
        """Key and certificate in one go (for tests, or a device that cannot make its own key)."""
        key = _new_key()
        csr = (x509.CertificateSigningRequestBuilder()
               .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)]))
               .sign(key, hashes.SHA256()))
        cert = self.sign(csr, name, dns, ips, days)
        out.mkdir(parents=True, exist_ok=True)
        key_path, cert_path = out / f"{name}.key", out / f"{name}.pem"
        _write_key(key_path, key, key_password)
        _write_pem(cert_path, cert)
        return key_path, cert_path

    def revoke(self, name_or_serial: str) -> int:
        entries = self._index()
        hits = [e for e in entries if e["revoked"] is None and name_or_serial in (e["name"], e["serial"])]
        if not hits:
            raise SystemExit(f"no valid certificate named or numbered '{name_or_serial}'")
        for e in hits:
            e["revoked"] = _now().isoformat()
        self._save_index(entries)
        self.write_crl()
        return len(hits)

    def write_crl(self, days: int = CRL_DAYS) -> Path:
        ca_cert, ca_key = self._load()
        builder = (x509.CertificateRevocationListBuilder()
                   .issuer_name(ca_cert.subject)
                   .last_update(_now() - dt.timedelta(minutes=5))
                   .next_update(_now() + dt.timedelta(days=days)))
        for e in self._index():
            if e["revoked"]:
                builder = builder.add_revoked_certificate(
                    x509.RevokedCertificateBuilder().serial_number(int(e["serial"], 16))
                    .revocation_date(dt.datetime.fromisoformat(e["revoked"])).build())
        path = self.folder / "crl.pem"
        _write_pem(path, builder.sign(ca_key, hashes.SHA256()))
        return path

    def entries(self) -> list[dict]:
        return self._index()


def make_request(name: str, out: Path, dns: list[str], ips: list[str], key_password: str | None) -> Path:
    """A key and a certificate request, made on the PC that will use them."""
    key = _new_key()
    csr = (x509.CertificateSigningRequestBuilder()
           .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)]))
           .add_extension(_san(name, dns, ips), critical=False)
           .sign(key, hashes.SHA256()))
    out.mkdir(parents=True, exist_ok=True)
    _write_key(out / f"{name}.key", key, key_password)
    path = out / f"{name}.csr"
    path.write_bytes(csr.public_bytes(serialization.Encoding.PEM))
    return path


def test_pki(folder: Path) -> None:
    """Everything the tests need, in 'folder' (made fresh):
    ca.pem, crl.pem; server.pem/.key (localhost, 127.0.0.1, ::1); pc-a, pc-b (clients);
    pc-lost (revoked); expired; protected (key password 'secret'); rogue/ca.pem with
    rogue/pc-x.pem/.key (signed by another CA)."""
    for path in sorted(folder.rglob("*"), reverse=True) if folder.exists() else []:
        path.unlink() if path.is_file() else path.rmdir()
    ca = Authority(folder)
    ca.create("IcpService Test CA")
    ca.issue("server", folder, ["localhost"], ["127.0.0.1", "::1"])
    for name in ("pc-a", "pc-b", "pc-lost"):
        ca.issue(name, folder, [], [])
    ca.issue("expired", folder, [], [], days=-1)
    ca.issue("protected", folder, [], [], key_password="secret")
    ca.revoke("pc-lost")
    rogue = Authority(folder / "rogue")
    rogue.create("Rogue CA")
    rogue.issue("pc-x", folder / "rogue", ["localhost"], ["127.0.0.1"])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="icpcert", description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)

    def ca_dir(p):
        p.add_argument("--dir", type=Path, required=True, help="the CA folder")
        p.add_argument("--ca-password", help="password of ca.key (default: not encrypted)")

    def names(p):
        p.add_argument("--dns", action="append", default=[], help="another DNS name (repeatable)")
        p.add_argument("--ip", action="append", default=[], help="an IP address (repeatable)")

    p = sub.add_parser("ca", help="create a CA")
    ca_dir(p)
    p.add_argument("--name", default="IcpService CA")
    p.add_argument("--days", type=int, default=CA_DAYS)

    p = sub.add_parser("request", help="make a key and a certificate request (on the PC)")
    p.add_argument("name")
    p.add_argument("--out", type=Path, default=Path("."))
    p.add_argument("--key-password")
    names(p)

    p = sub.add_parser("sign", help="sign a request")
    ca_dir(p)
    p.add_argument("csr", type=Path)
    p.add_argument("--out", type=Path, help="folder for the certificate (default: next to the request)")
    p.add_argument("--days", type=int, default=CERT_DAYS)
    names(p)

    p = sub.add_parser("issue", help="make a key and a certificate in one go")
    ca_dir(p)
    p.add_argument("name")
    p.add_argument("--out", type=Path, default=Path("."))
    p.add_argument("--days", type=int, default=CERT_DAYS)
    p.add_argument("--key-password")
    names(p)

    p = sub.add_parser("revoke", help="revoke a certificate and write crl.pem")
    ca_dir(p)
    p.add_argument("name_or_serial")

    p = sub.add_parser("crl", help="write crl.pem again (it is valid for 30 days)")
    ca_dir(p)

    p = sub.add_parser("list", help="list issued certificates")
    ca_dir(p)
    p.add_argument("--expiring", type=int, metavar="DAYS", help="only those expiring within DAYS")

    p = sub.add_parser("test-pki", help="make the certificates the tests use")
    p.add_argument("folder", type=Path)

    a = parser.parse_args(argv)
    if a.command == "ca":
        Authority(a.dir, a.ca_password).create(a.name, a.days)
        print(f"CA created: {a.dir / 'ca.pem'} (give to every peer), {a.dir / 'ca.key'} (keep offline)")
    elif a.command == "request":
        path = make_request(a.name, a.out, a.dns, a.ip, a.key_password)
        print(f"request: {path}; key: {a.out / (a.name + '.key')} (stays on this PC)")
    elif a.command == "sign":
        csr = x509.load_pem_x509_csr(a.csr.read_bytes())
        cn = csr.subject.get_attributes_for_oid(NameOID.COMMON_NAME)
        if not cn:
            raise SystemExit("the request has no common name")
        name = str(cn[0].value)
        dns, ips = list(a.dns), list(a.ip)
        try:
            for entry in csr.extensions.get_extension_for_class(x509.SubjectAlternativeName).value:
                (ips if isinstance(entry, x509.IPAddress) else dns).append(str(entry.value))
        except x509.ExtensionNotFound:
            pass
        cert = Authority(a.dir, a.ca_password).sign(csr, name, dns, ips, a.days)
        out = a.out or a.csr.parent
        out.mkdir(parents=True, exist_ok=True)
        _write_pem(out / f"{name}.pem", cert)
        print(f"certificate: {out / (name + '.pem')}")
    elif a.command == "issue":
        key, cert = Authority(a.dir, a.ca_password).issue(a.name, a.out, a.dns, a.ip, a.days, a.key_password)
        print(f"certificate: {cert}; key: {key}")
    elif a.command == "revoke":
        n = Authority(a.dir, a.ca_password).revoke(a.name_or_serial)
        print(f"revoked {n}; copy {a.dir / 'crl.pem'} to every server")
    elif a.command == "crl":
        print(f"written: {Authority(a.dir, a.ca_password).write_crl()}")
    elif a.command == "list":
        limit = _now() + dt.timedelta(days=a.expiring) if a.expiring is not None else None
        for e in Authority(a.dir).entries():
            not_after = dt.datetime.fromisoformat(e["not_after"])
            if limit and (e["revoked"] or not_after > limit):
                continue
            state = "revoked" if e["revoked"] else ("expired" if not_after < _now() else "valid")
            print(f"{e['name']:<24} {e['serial']:<40} {not_after:%Y-%m-%d}  {state}")
    elif a.command == "test-pki":
        test_pki(a.folder)
        print(f"test certificates in {a.folder}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
