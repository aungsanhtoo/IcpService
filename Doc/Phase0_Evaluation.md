# Phase 0: build-or-adopt evaluation (milestone M0)

Time box: 2–3 days. Decide whether to build IcpService as planned or adopt an existing
solution (Analysis Report, Section 23.4). Record the result in this file.

## Test case (same for every candidate)

Implement one function and call it across processes:

`int Measure(int channel, ref double gain, out string unit)`

1. C++ server, C# client.
2. C# server, Python client.
3. Python server, C++ client.

The call must return the result, the updated `gain` and the `unit`.

## Candidates

| # | Candidate | What to build |
|---|---|---|
| 1 | ZeroC Ice | Slice definition, generated code in C++, C# and Python |
| 2 | Eclipse eCAL (or Zenoh) as transport | eCAL services carrying msgpack payloads; our own ref/out handling |
| 3 | gRPC with a thin wrapper | .proto, generated stubs, small wrapper for ref/out |
| 4 | IcpService (this repository) | Reference: effort estimate from the plan (Section 15) |

## Criteria

| Criterion | Weight | Ice | eCAL / Zenoh | gRPC + wrapper | IcpService |
|---|---|---|---|---|---|
| License fits (permissive needed for v2.0 Public) | Must | ✗ GPLv2 or commercial | ✓ Apache-2.0 | ✓ Apache-2.0 | |
| Out / in-out parameters | High | Out ✓; in-out ✗ (in + out) | ✗ Bytes only; packing is ours (msgpack) | ✗ Messages only; wrapper per method | |
| One-line call API achievable | High | Partly: typed proxies; call by name needs a layer | Only with our own layer; calls reach every server with the name | Partly: typed stubs; call by name needs a layer | |
| C# binding quality and maintenance | High | ✓ First-class, released with C++ | ✗ C++/CLI, source only; P/Invoke over C API written by hand | ✓ First-class (grpc-dotnet); server needs ASP.NET Core | |
| One shared native library | Medium | ✗ Three runtimes | Partly: one native core; C++ build static-only | ✗ Three runtimes; C++ needs 8 DLLs | |
| Remote object references | Medium | ✓ Proxies, object adapters | ✗ Services by name only | ✗ Stateless services | |
| Shared memory on the same PC | Low | ✗ | Pub/sub only; services use TCP | ✗ | |
| Round-trip latency, 64 B (p50 / p99) | Medium | C++↔C++ 81 / 194 µs; cross-language 136–431 / 419–1534 µs | C++↔C++ 163 / 366 µs; all pairs 163–226 / 274–410 µs | C++↔C++ 277 / 436 µs; cross-language 370–611 / 544–967 µs | |
| Setup and build effort on Windows | Medium | Low: pip and NuGet; two CMake fixes for C++ | High for C++: vcpkg builds 17 packages, ~75 min first time | Very high for C++: vcpkg build 2.6 h; pip and NuGet easy | |
| Remaining effort to the v1.0 scope | High | Lower: transport, TLS, async, proxies exist; simple-call layer still needed | About the same: saves discovery and transport; call layer, C# binding, TLS still ours | Lower for network (TLS, deadlines, async); wrapper generator and local IPC still ours | |

## Detailed results

- ZeroC Ice 3.8.3: [`eval/ice/RESULTS.md`](../eval/ice/RESULTS.md), all 9 language pairs pass.
- Eclipse eCAL 6.1.1: [`eval/ecal/RESULTS.md`](../eval/ecal/RESULTS.md), all 9 language pairs pass.
- gRPC 1.86: [`eval/grpc/RESULTS.md`](../eval/grpc/RESULTS.md), all 9 language pairs pass.

## Result

- Decision:
- Reason:
- Date and participants:
