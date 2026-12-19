# IcpService user guide

IcpService lets C++, C# and Python programs call each other's functions across processes, on one
PC or a local network. One native library (`icpservice.dll`, `libicpservice.so`) does the work;
each language has a thin binding around it, and all of them speak the same protocol, so any
client works with any server.

| Page | What it covers |
|---|---|
| [Getting started](getting-started.md) | Install a package, serve a function, call it, in each language |
| [Concepts](concepts.md) | Servers, clients, endpoints, values, typed methods and interfaces, generated code |
| [Errors](errors.md) | Status codes, remote errors, timeouts, what is retried and what is not |
| [Threading](threading.md) | Which thread runs what; asynchronous calls and handlers |
| [Call chains](call-chains.md) | Trace IDs, deadlines, cancellation, loop protection, where an error came from |
| [Remote objects](remote-objects.md) | Objects that stay in the server, leases, release and revoke |
| [Events](events.md) | Publish and subscribe; slow subscribers |
| [Security](security.md) | Tokens, named pipes and who may use them, other PCs |
| [Certificates](certificates.md) | A CA and a certificate per PC for `tls://`; renewing, revoking |
| [Deployment](deployment.md) | Packages, runtime needs, versions and compatibility, logging, heartbeats |

The C functions underneath are in the [C API reference](../reference/c-api.md).
