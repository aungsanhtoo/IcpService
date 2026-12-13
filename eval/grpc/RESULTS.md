# M0 evaluation: gRPC 1.86

Date: 13 December 2026. Machine: Windows 11 Home, Visual Studio 2026 (MSVC 14.52),
.NET SDK 10.0.402, Python 3.13.16 (64-bit). Packages: vcpkg port `grpc` 1.86.0 with
`protobuf` 7.37.0 (C++), `grpcio` and `grpcio-tools` 1.86.0 (pip), `Grpc.AspNetCore` and
`Grpc.Net.Client` 2.85.0 with `Grpc.Tools` (NuGet).

## What was built

- `device.proto`: the test case in Protocol Buffers. Protobuf has no ref/out parameters, so
  `gain` goes in the request and the updated value comes back in the reply with `unit`.
- `cpp/`, `cs/`, `py/`: one program per language. Each runs as a server or a client.
  Each client has a small wrapper that gives the generated stub the test case's shape:
  C++ `int Measure(int, double&, std::string&)`, C# `int Measure(int, ref double, out string)`,
  Python `measure(stub, channel, gain) -> (code, gain, unit)`.
- The C# server is ASP.NET Core (Kestrel) on HTTP/2 without TLS; the C# client is `Grpc.Net.Client`.
- `run_matrix.ps1`: generates the Python code, builds C++ and C#, and runs every server × client pair.

Reproduce: `./run_matrix.ps1 -Iterations 5000` (builds into `_deps/`; the first run compiles
gRPC and its dependencies through vcpkg, see finding 5).

## Results: 3 × 3 matrix, 5000 calls per pair, loopback TCP

All 9 pairs return the correct values (`0`, `gain = 2.2`, `unit = "mV"`).

| Server | Client | Result | p50 (µs) | p99 (µs) |
|---|---|---|---|---|
| C++ | C++ | pass | 277 | 436 |
| C++ | C# | pass | 428 | 709 |
| C++ | Python | pass | 386 | 558 |
| C# | C++ | pass | 370 | 544 |
| C# | C# | pass | 487 | 849 |
| C# | Python | pass | 460 | 648 |
| Python | C++ | pass | 504 | 726 |
| Python | C# | pass | 611 | 967 |
| Python | Python | pass | 572 | 822 |

Measured on an idle machine, like Ice and eCAL. A first trial during the vcpkg compile gave
2–3 ms p50, so background load matters a lot for these numbers. gRPC is the slowest of the
three candidates on every pair: C++↔C++ is 3.4× Ice (81 µs) and 1.7× eCAL (163 µs). The cost
is HTTP/2 framing per call; it stays well under a millisecond, which is fine for device control
but not for tight loops.

## Findings

1. **License: Apache-2.0** (gRPC, grpc-dotnet, protobuf is BSD-3-Clause). Fits the planned
   Apache-2.0 public release. The C++ build also pulls in OpenSSL (Apache-2.0), re2, c-ares,
   abseil and zlib, all permissive.
2. **No in/out parameters.** Like Ice, proto3 has only request and reply messages. The ref/out
   shape takes a hand-written wrapper per method and per language (about 10 lines each here).
   For many methods this wrapper would have to be generated, which is a code generator of our own.
3. **C# is first-class.** `grpc-dotnet` is maintained by Microsoft and the gRPC project,
   ships on NuGet, and generates code from the `.csproj` (`<Protobuf Include=... />`). The server
   side needs ASP.NET Core, a large dependency for a device library.
4. **Three separate runtimes, not one shared library.** C++ links gRPC statically
   (`grpc_eval_cpp.exe` 7.4 MB) and needs `libprotobuf.dll` (11.6 MB), `libcrypto-3-x64.dll`
   (5.0 MB), `abseil_dll.dll`, `re2.dll`, `libssl`, `cares`, `libz`. C# is fully managed
   (about 1.3 MB of gRPC and protobuf assemblies plus ASP.NET Core). Python uses `cygrpc` (11.3 MB).
   They interoperate without problems.
5. **Setup effort on Windows: very high for C++.** The vcpkg build took 2.6 hours here: protobuf
   with its compiler library 48 minutes, OpenSSL 35 minutes, gRPC itself 1.9 hours (1,891 source
   files, built twice for debug and release). The first attempt was stopped when the machine ran
   low on memory; the rerun was limited to 4 parallel jobs. Later builds use the vcpkg binary
   cache. Python (`pip`) and C# (NuGet) worked immediately. The CMake side was simple:
   `protobuf_generate` with the gRPC plugin, no fixes needed.
6. **Definition file is required**, as with Ice: every call needs the `.proto` and generated code.
   A one-line call by name, as in the plan's Section 21, would be a generic method carrying
   msgpack bytes on top.
7. **Covered by gRPC that IcpService would otherwise build:** transport, TLS and authentication,
   deadlines, cancellation, async and streaming calls, health checks, wide tool support.
   **Not covered:** in/out parameters, remote object references (services are stateless
   endpoints), discovery, shared memory, one shared native library.

## Verdict for gRPC

The license fits, all 9 language pairs work, and C# support is first-class: on paper the best
fit of the three. Against it: the slowest calls (277–611 µs p50), the heaviest C++ build by far
(2.6 hours, eight DLLs, about 25 MB), ASP.NET Core for a C# server, and no in/out parameters or
object references, so a wrapper generator would still be ours. It is a realistic base for the
network release (v1.1) but does not remove most of the planned work.
