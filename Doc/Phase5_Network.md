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

### Task 1: TLS

1. **API**: `icp_tls_config` (struct with `struct_size`; CA, certificate, key, key password,
   revocation list, peer names) and three functions: `icp_server_set_tls` (before start, like
   `icp_server_set_pipe_access`), `icp_client_connect_tls` (the client connects at once, so it
   takes the configuration), and `icp_set_tls`, the process's certificate for the one-line calls
   and a later `icp_listen` on `tls://`. 48 functions in all.
2. **One field `peers` for both roles**: on a server it is the allowlist of client names, on a
   client the names the server must carry (default: the host of the endpoint, as browsers do).
   `icp_set_tls` uses it as the default server's allowlist only; the pool checks each server
   against its endpoint's host.
3. **Names**: a certificate's DNS and IP subject alternative names, or its common name when it
   has no DNS names (`X509_check_host` / `X509_check_ip_asc`); its identity, kept on the session
   for task 2, is the first of them.
4. **Refusals reach the caller as `ICP_ERR_AUTH`** with a reason: a server certificate that does
   not verify or does not carry the expected name fails the TLS connect; a client certificate the
   server rejects ends the connection with a TLS alert, which the client turns into
   `ICP_ERR_AUTH` (TLS 1.3 servers check it after the client has finished its part of the
   handshake); a certificate not on the allowlist completes TLS, and the server answers the
   protocol handshake with `ICP_ERR_AUTH` and "certificate 'pc-b' is not allowed by this
   server", so the client learns why. A token, if set, is still checked on top.
5. **Files are read when the configuration is set** (as pipe access resolves names at once):
   errors name the file and the problem (missing, not PEM, wrong password, key not belonging to
   the certificate). A renewed certificate or a new revocation list takes effect for servers set
   up, and clients connected, afterwards; reloading a running server is not in 1.1.
6. **OpenSSL 3.5 from vcpkg, linked statically** (overlay triplet `cmake/triplets/x64-windows.cmake`;
   Linux is static by default), so no OpenSSL DLLs ship; on Linux its symbols are kept out of the
   library's exports (`--exclude-libs,ALL`, `-Bsymbolic`), so a process that also loads the
   system's libssl (Python's `ssl` module) never mixes the two. CI keeps built vcpkg packages
   in a cache (`VCPKG_BINARY_SOURCES` with `actions/cache`).
7. **Closing**: a session closes the TCP socket without a TLS close_notify; the peer's
   "stream truncated" counts as a normal end of the stream.
8. **The log works now.** `icp_set_logger` was accepted but did nothing in 1.0, although the
   guide said it logged; it now logs refused clients (token, TLS, allowlist), handshake
   timeouts, and the warning of decision 5 above for plain `tcp://` on a network address. The
   guide's deployment page is corrected. Task 2 adds the audit of denied calls.
9. **Test certificates** come from `tools/icpcert.py test-pki` (task 3's tool, written now
   because the tests need it), run once per test run by the ctest fixture `tls.pki` into
   `build/test-pki`; native, wrapper, Python and C# tests use them. Without the Python package
   `cryptography` the fixture is not registered and the TLS tests skip.
