# M0 evaluation: Eclipse eCAL 6.1.1

Date: 13 December 2026. Machine: Windows 11 Home, Visual Studio 2026 (MSVC 14.52),
.NET SDK 10.0.402, Python 3.13.16 (64-bit). Packages: vcpkg port `ecal` 6.1.1 and `msgpack`
(C++), `eclipse-ecal` 6.1.1 and `msgpack` 1.2.4 (pip), `MessagePack` 3.1.12 (NuGet).

## What was built

- `cpp/`, `cs/`, `py/`: one program per language. Each runs as a server or a client of an
  eCAL service with one method, `measure`.
- eCAL services carry raw bytes, so there is no interface definition. The arguments are packed
  with msgpack: request `[channel, gain]`, response `[code, newGain, unit]`.
- `cs/EcalNative.cs`: hand-written P/Invoke over the eCAL C API (about 100 lines), because
  eCAL has no packaged C# binding.
- `cpp/ecal_core_c.def`: builds `ecal_core_c.dll` for the C# program. The vcpkg port is
  static-only, so this DLL links eCAL statically and re-exports the C functions C# needs.
- `run_matrix.ps1`: builds everything, checks that the C# struct layouts match the C headers,
  and runs every server × client pair.

Reproduce: `./run_matrix.ps1 -Iterations 5000` (builds into `_deps/`; the first run compiles
eCAL and its dependencies through vcpkg, about 75 minutes).

## Results: 3 × 3 matrix, 5000 calls per pair, same PC

All 9 pairs return the correct values (`0`, `newGain = 2.2`, `unit = "mV"`).

| Server | Client | Result | p50 (µs) | p99 (µs) |
|---|---|---|---|---|
| C++ | C++ | pass | 163 | 366 |
| C++ | C# | pass | 176 | 316 |
| C++ | Python | pass | 184 | 287 |
| C# | C++ | pass | 167 | 274 |
| C# | C# | pass | 177 | 316 |
| C# | Python | pass | 190 | 323 |
| Python | C++ | pass | 202 | 325 |
| Python | C# | pass | 219 | 367 |
| Python | Python | pass | 226 | 410 |

Every language uses the same native eCAL core, so the spread between pairs is small
(163–226 µs p50). C++↔C++ is about twice Ice's 81 µs; the slower Ice pairs (C# and Python
runtimes, up to 431 / 1534 µs) are slower than any eCAL pair. eCAL services use TCP even on
the same PC; eCAL's shared memory transport is only for publish/subscribe.

## Findings

1. **License: Apache-2.0.** Fits the planned Apache-2.0 public release. Dependencies built here
   (protobuf, abseil, HDF5, yaml-cpp, asio, tcp-pubsub, ecaludp) are permissive too.
2. **No typed RPC.** A service method takes bytes and returns bytes. Argument packing,
   type checking, out and in-out parameters are all ours to write, for example with msgpack as
   done here. That is the same work IcpService plans for its own call layer.
3. **Calls go to every server with the same name.** `CallWithResponse` returns one response per
   connected server. Addressing one specific device needs unique service names or filtering
   the responses. The matrix uses a unique service name per pair for this reason.
4. **One native core for C++ and Python.** The Python wheel bundles `ecal_core.dll` (1.4 MB) and
   `hdf5.dll` (3.4 MB). C++ links eCAL statically from vcpkg; the runtime also needs
   `tcp_pubsub.dll`, `ecaludp.dll` and `yaml-cpp.dll`.
5. **C# is the weak point.** eCAL's own C# binding is C++/CLI, Windows-only, off by default and
   only built from source; there is no NuGet package. Using the C API from C# means hand-written
   structs and pointers, and eCAL's memory rules: a server response must be allocated with
   `eCAL_Malloc`, a client response block freed with `eCAL_Free`. A layout mistake corrupts
   memory without an error, so the matrix script checks struct sizes first.
6. **Setup effort on Windows: high for C++.** Python: one `pip install`. C++: the vcpkg port builds
   17 packages from source, about 75 minutes on first use (protobuf alone 39 minutes); later
   builds use the vcpkg binary cache. The port is static-only, which forced the extra DLL for C#.
   About a day in total, including writing the three programs and the P/Invoke layer.
7. **Harmless startup noise.** Each process logs "Could not load eCAL time sync module
   ecaltime-localtime.dll" and a note that no `ecal.yaml` was found. Calls work regardless.
8. **Covered by eCAL that IcpService would otherwise build:** discovery by service name with no
   ports to configure, TCP transport, timeouts, monitoring tools, and shared memory for
   publish/subscribe. **Not covered:** typed calls, in/out parameters, remote object references,
   a supported C# binding, TLS or authentication for services.

## Verdict for eCAL

The license fits and all 9 language pairs work with consistent latency. But eCAL is a transport,
not an RPC framework: the call layer (argument packing, in/out parameters, typed API, object
references) would still be ours, the C# side needs our own binding over the C API, and C++ brings
a heavy dependency tree (protobuf, HDF5). Adopting it would save mainly discovery and transport,
which the plan already covers with Asio. Final decision after gRPC.
