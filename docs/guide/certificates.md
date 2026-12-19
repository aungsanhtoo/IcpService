# Certificates

`tls://` connections (version 1.1) need a certificate on every PC: both sides prove who they are,
and each checks that the other's certificate comes from your own certificate authority (CA). This
page sets that up with `tools/icpcert.py`, step by step, and keeps it running: renewing before
anything expires, and revoking a PC that is lost.

The tool needs Python 3.10 or later and the package `cryptography`:

```text
python -m pip install cryptography
python tools/icpcert.py --help
```

Passwords for keys are asked for when a command runs in a terminal, or taken from the environment
variables `ICPCERT_CA_PASSWORD` and `ICPCERT_KEY_PASSWORD` in scripts. Avoid the `--ca-password`
and `--key-password` options outside tests: other users of a PC can see a command line.

## 1. Create the CA

Once, on a PC that is not on the plant network (or a USB drive kept locked away):

```text
python tools/icpcert.py ca --dir pki --name "Plant 3 CA"
```

It asks for a password for the CA key; use one. The folder `pki` then holds:

| File | What it is | Where it goes |
|---|---|---|
| `ca.pem` | the CA certificate | every PC |
| `ca.key` | the CA key: whoever has it can add PCs | stays here, offline, with a backup |
| `crl.pem` | the revocation list | every server |
| `index.json`, `issued/` | what was issued and revoked | stays here |

The CA is valid for 10 years.

## 2. Issue a certificate per PC

A certificate carries the PC's names: its device name, plus the DNS names and IP addresses other
PCs use to reach it. A client checks that the server's certificate carries the host it connected
to, so list every name and address that appears in an endpoint.

**On the PC** (its key never leaves it):

```text
python tools/icpcert.py request vision-pc --out C:\ProgramData\Plant\tls --ip 10.0.0.21 --dns vision-pc.plant.local
```

Copy the request `vision-pc.csr` to the CA PC, and sign it there:

```text
python tools/icpcert.py sign --dir pki vision-pc.csr
```

Copy the certificate `vision-pc.pem` back next to the key, with `ca.pem` and `crl.pem`.

**A device that cannot run the tool** gets its key and certificate made on the CA PC instead;
move them to the device over a trusted path and delete them from the CA PC:

```text
python tools/icpcert.py issue --dir pki camera-7 --ip 10.0.0.57 --out out\camera-7
```

Certificates are valid for 13 months, so a yearly renewal has a month to spare.

## 3. Install

Each PC needs four files: `ca.pem`, its own certificate and key, and (on servers) `crl.pem`.
Keep the key readable only by the account the program runs as.

Windows (for a service running as `NT SERVICE\VisionService`):

```text
icacls C:\ProgramData\Plant\tls\vision-pc.key /inheritance:r /grant:r "NT SERVICE\VisionService:R" "BUILTIN\Administrators:F"
```

Linux:

```text
chown vision:vision /etc/plant/tls/vision-pc.key
chmod 600 /etc/plant/tls/vision-pc.key
```

A key can also be encrypted (`--key-password`); the program then passes the password in its TLS
configuration, so it has to keep the password somewhere too. Version 1.1 reads keys from PEM files
only; the Windows certificate store (keys that cannot be copied off the PC) is planned for a later
version.

## 4. Configure

Give each program its files in the TLS configuration (`icp_tls_config`, `icp::Tls`, `IcpTls`,
`icp.Tls`), and list on each server which PCs may connect (`peers`) and which may call what
(permissions: [C API reference](../reference/c-api.md#callers-and-permissions)). Keep these
lists with the program's other configuration, under version control.

## 5. Renew

Expired certificates are the most common way such a system stops working, so check monthly, for
example as a scheduled task on the CA PC:

```text
python tools/icpcert.py list --dir pki --expiring 30
```

It lists the certificates that expire within 30 days (leaving out those already renewed) and
`crl.pem` when its next update is within 7 days, and exits with status 1 if anything is due. To
renew a PC's certificate:

```text
python tools/icpcert.py renew --dir pki vision-pc --out out
```

The new certificate has the same key and names, so nothing changes on the PC except the file:
copy `vision-pc.pem` over the old one and restart the program there. The old certificate stays
valid until it expires; other PCs need no change.

The library warns too, in its log: a program whose own certificate expires within 30 days logs it
when it sets the configuration, and each side logs `audit: expiring` for a peer whose certificate
does.

## 6. Revoke a lost or replaced PC

```text
python tools/icpcert.py revoke --dir pki vision-pc
```

This writes a new `crl.pem`. Copy it to every server and remove the PC from the `peers` lists and
permissions. Servers and connection pools pick up a replaced `crl.pem` by themselves, for the
connections that follow; connections already open stay open until they close.

**The revocation list expires after 30 days**, and a server whose list has expired refuses every
peer. Write a new one at least every few weeks and copy it to the servers, also when nothing was
revoked:

```text
python tools/icpcert.py crl --dir pki
```

A server logs a warning when its list is within 7 days of expiring.

## When a connection is refused

The client gets `ICP_ERR_AUTH` with a reason, and the server logs `audit: refused` with its own.

| Message | Cause | Fix |
|---|---|---|
| `certificate has expired` | that side's certificate ran out | renew it (step 5) |
| `certificate revoked` | the certificate is on the revocation list | issue a new one (step 2) if the PC is trusted again |
| `CRL has expired` | the server's `crl.pem` is older than 30 days | write and copy a new list (step 6) |
| `unable to get local issuer certificate` | the certificate comes from another CA, or `ca.pem` is wrong | check both sides use the same `ca.pem` |
| `the certificate of tls://... ('x') is not issued to 'y'` | the client connected by a name or address the server's certificate does not carry | add it with `--dns`/`--ip` and sign again, or connect by a listed name |
| `certificate 'x' is not allowed by this server` | the client is not in the server's `peers` | add it, or connect from another PC |
| `caller 'x' may not call 'M'` | a permission rule | change the rule (step 4) |
