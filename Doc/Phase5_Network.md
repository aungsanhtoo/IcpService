# Phase 5 (network, v1.1 Network): plan and decisions

Branch `phase5/network`, based on `main` after `v1.0.0`. Weeks 16–19 of the development plan.
Exit criterion (M5): *mutual TLS, permissions and discovery tested on real PCs and devices*,
and the release **v1.1 Network** (version 1.1.0).

The sources are Sections 18 (equipment on a local network) and 19 (security for PC-to-PC
communication) of the analysis report, and the open points of the M4 report.

**Compatibility.** Within 1.x, the C API only grows: Phase 5 appends functions to
`icpservice.h`, and no existing function changes what it does. In particular, `tcp://` keeps
working exactly as in 1.0, without encryption, so network security is a new endpoint kind
(`tls://`) instead of a change to `tcp://`. Version 1.0 peers keep working with 1.1 peers over
`tcp://` and `pipe://`.

## Tasks

| Task | What | Exit |
|---|---|---|
| 1 TLS | `tls://host:port` endpoints: TLS 1.3 only, mutual authentication with certificates from a private CA, revocation list, peer allowlist. OpenSSL through `asio::ssl` (vcpkg). C API, C++ wrapper, C# and Python. vcpkg binary cache in CI, since OpenSSL is slow to build | Every language pair over `tls://`; a peer without a valid certificate, with a revoked one, or not on the allowlist is refused; no plaintext fallback |
| 2 Caller identity and permissions | The caller's name in a handler (certificate name over TLS, Windows account over pipes); per-method permissions (which peers may call a method, `"*"` for any authenticated peer); the audit log (connects, refusals, denied calls, without payloads) | A denied call fails with `ICP_ERR_AUTH` in every language; the handler sees the caller's name |
| 3 Certificate tooling | `tools/icpcert.py`: create a CA, issue a certificate for a PC (key made on that PC, or a key and certificate pair for tests), revoke and write the CRL, list what expires soon | The tests of task 1 use certificates it made; documented setup steps (report 19.6) |
| 4 Configuration | `icp_configure(path)`, reserved since 1.0: peer names (`icp_call("motion", ...)`), their endpoints, TLS files and tokens, the hop limit, heartbeat settings. Format: TOML, like the definition files | One-line calls by peer name over `tls://` in every language; errors name the file and line |
| 5 Discovery | A server announces itself on the local network (name, type, endpoint, version), and a client lists the servers that answer: UDP broadcast on one port, reply by unicast. No mDNS in 1.1 | Discovery finds the servers of other processes on the PC and of other PCs on the subnet; it never connects by itself |
| 6 Network robustness | TCP keepalive on network connections; connect retry with exponential backoff for clients and the pool; behaviour when a device reboots in the middle of a call (`ICP_ERR_DISCONNECTED`, never a hang), tested with a peer that disappears | Tests with a dropped peer and a refused port; keepalive settings documented |
| 7 Protocol specification and fuzzing | `docs/reference/protocol.md`: frames, handshake, every frame type and key, so firmware can speak the protocol without the library. A fuzz test of the frame and handshake parsers (libFuzzer, Clang on Linux in CI) | The spec is complete for every frame type; the fuzzer runs in CI for a fixed time without findings |
| 8 M5 | Guide pages for the network (TLS, permissions, configuration, discovery, firewall), M5 report, version 1.1.0, merge, tag `v1.1.0`, report and plan v2.6. **The project owner** runs the network test on real PCs (and an embedded Linux device if one is available) | CI green on `main`; the owner's network test passes |

Optional, if time is left (otherwise Phase 6): Windows certificate store keys (non-exportable,
report 19.3), Kerberos/SSPI for domain PCs, chunked transfer of large messages, the open points of
the M4 report (asynchronous methods in the code generator, Python `async def` overhead, C++
wrapper methods for object grace, revoke and count).

## Decisions before task 1 (approved by the project owner, 19 December 2026)

1. **`tls://` instead of a TLS option on `tcp://`.** `tcp://` cannot change meaning within 1.x,
   and a separate scheme makes it visible in every configuration whether a link is encrypted.
2. **TLS 1.3 only, mutual, private CA.** The server always asks for a client certificate on
   `tls://`; both sides check that the peer's certificate is signed by the configured CA, not
   expired and not revoked. The server name check uses the certificate's DNS names (or CN).
   No self-signed peer certificates, no plaintext fallback (report 19.2).
3. **OpenSSL 3 through vcpkg**, linked into the library (Apache-2.0 license, compatible). The
   library's size grows by a few MB; the packages carry it. Schannel on Windows would avoid the
   dependency but would need a second implementation; not in 1.1.
4. **Configuration by setter functions**, like `icp_server_set_pipe_access`: the server gets
   `icp_server_set_tls(server, &config)` before start; clients get a new connect function that
   takes the TLS configuration, because `icp_client_connect` connects at once. The configuration
   is a struct with `struct_size`, so later versions can add fields (report 19.5).
5. **`tcp://` on a network address** keeps working (1.x compatibility) but logs a warning at
   start that the traffic is not encrypted. A process can make it an error with a new setting.
   (The owner chose the warning over refusing by default.)
6. **Keys in PEM files in 1.1.** The Windows certificate store (non-exportable keys) is
   optional: OpenSSL cannot use those keys directly, so it needs its own work.

## Decisions

(recorded per task as the tasks are done)
