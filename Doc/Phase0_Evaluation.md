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

Ice, eCAL and gRPC columns are measured (see Detailed results); the IcpService column is the
plan's design and estimates, not yet measured.

| Criterion | Weight | Ice | eCAL / Zenoh | gRPC + wrapper | IcpService |
|---|---|---|---|---|---|
| License fits (permissive needed for v2.0 Public) | Must | ✗ GPLv2 or commercial | ✓ Apache-2.0 | ✓ Apache-2.0 | ✓ Apache-2.0 (own choice) |
| Out / in-out parameters | High | Out ✓; in-out ✗ (in + out) | ✗ Bytes only; packing is ours (msgpack) | ✗ Messages only; wrapper per method | ✓ Copy-in, copy-out (Section 22) |
| One-line call API achievable | High | Partly: typed proxies; call by name needs a layer | Only with our own layer; calls reach every server with the name | Partly: typed stubs; call by name needs a layer | ✓ By design (Section 21), no schema needed |
| C# binding quality and maintenance | High | ✓ First-class, released with C++ | ✗ C++/CLI, source only; P/Invoke over C API written by hand | ✓ First-class (grpc-dotnet); server needs ASP.NET Core | Ours to build: P/Invoke over one C API, CI on all 9 pairs |
| One shared native library | Medium | ✗ Three runtimes | Partly: one native core; C++ build static-only | ✗ Three runtimes; C++ needs 8 DLLs | ✓ One DLL for all three languages |
| Remote object references | Medium | ✓ Proxies, object adapters | ✗ Services by name only | ✗ Stateless services | ✓ With leases (Phase 3) |
| Shared memory on the same PC | Low | ✗ | Pub/sub only; services use TCP | ✗ | Optional (Phase 7) |
| Round-trip latency, 64 B (p50 / p99) | Medium | C++↔C++ 81 / 194 µs; cross-language 136–431 / 419–1534 µs | C++↔C++ 163 / 366 µs; all pairs 163–226 / 274–410 µs | C++↔C++ 277 / 436 µs; cross-language 370–611 / 544–967 µs | Target: C++↔C++ ≤ 150 µs p50, measured with this harness at M1 |
| Setup and build effort on Windows | Medium | Low: pip and NuGet; two CMake fixes for C++ | High for C++: vcpkg builds 17 packages, ~75 min first time | Very high for C++: vcpkg build 2.6 h; pip and NuGet easy | Low: asio, msgpack, gtest from vcpkg in minutes (verified in Phase 0) |
| Remaining effort to the v1.0 scope | High | Lower: transport, TLS, async, proxies exist; simple-call layer still needed | About the same: saves discovery and transport; call layer, C# binding, TLS still ours | Lower for network (TLS, deadlines, async); wrapper generator and local IPC still ours | Highest: about 14 more weeks to v1.0 (Section 15) |

## Detailed results

- ZeroC Ice 3.8.3: [`eval/ice/RESULTS.md`](../eval/ice/RESULTS.md), all 9 language pairs pass.
- Eclipse eCAL 6.1.1: [`eval/ecal/RESULTS.md`](../eval/ecal/RESULTS.md), all 9 language pairs pass.
- gRPC 1.86: [`eval/grpc/RESULTS.md`](../eval/grpc/RESULTS.md), all 9 language pairs pass.

## Result

**Status: decided. Milestone M0 is complete.**

- **Decision: build IcpService as planned**, with the changes listed below.
  Keep gRPC as the fallback if the native MVP slips.
- **Date and participants:** proposed and confirmed on 13 December 2026 by the project owner.

### Reason

1. **No candidate covers the must-haves together.** All three pass the 3 × 3 call test, but none
   combines a permissive license, in/out parameters, a one-line call without a schema, and one
   shared native library. Those are what the plan exists for (report Section 23.5).
2. **Ice is ruled out** by its license (GPLv2 or commercial) for the Apache-2.0 public release,
   although it was technically the closest match and the fastest (C++↔C++ 81 µs p50).
3. **eCAL saves little.** It is a transport, not an RPC framework: argument packing, in/out
   parameters, typed calls and the C# binding would all still be ours, plus a 75-minute
   C++ dependency build (protobuf, HDF5). Discovery and transport, what it adds, are already
   planned on Asio.
4. **gRPC is the realistic alternative but gives up the design's core.** License and C# support
   are good, and it brings TLS, deadlines and tooling. It has no in/out parameters, no object
   references, no schema-free calls and no single DLL; it was the slowest here (C++↔C++ 277 µs
   p50); its C++ build took 2.6 hours; and a C# server needs ASP.NET Core. A wrapper generator
   for in/out and one-line calls would still be ours, so the saving is mainly Phase 5 (network).

### What the evaluation changes in the plan

1. **Latency target.** Use this evaluation's harness for IcpService from M1: C++↔C++ p50 at or
   below 150 µs on this machine (between Ice and eCAL), and every pair below gRPC's numbers.
2. **The 3 × 3 matrix harness becomes the M2 acceptance test** (same programs and output format,
   run in CI).
3. **One native core pays off.** eCAL, where all languages share one native core, had the
   smallest spread between language pairs (163–226 µs p50). This supports the one-DLL design.
4. **C# over a C API works, but memory rules must be explicit.** The eCAL P/Invoke layer needed
   allocator-matched buffers and struct-size checks. IcpService's C API should keep
   `icp_buffer_free` for every buffer it returns, and the C# binding should test struct layouts in CI.
5. **Keep dependencies light.** asio, msgpack and gtest install in minutes, against 75 minutes
   (eCAL) and 2.6 hours (gRPC). Avoid protobuf, OpenSSL builds and similar heavy packages in the
   core; plan TLS for Phase 5 with this in mind (for example Windows SChannel or a prebuilt OpenSSL).
6. **Exit criterion.** If M1 (native MVP, week 4) is more than two weeks late, re-evaluate
   gRPC with a wrapper before continuing.

### If the owner decides differently

- **Internal use only, no public release:** Ice becomes an option (commercial license or GPLv2
  internally); it would cut the most effort.
- **Network services matter more than in/out parameters and one DLL:** gRPC with a wrapper
  generator; the plan would shrink to the wrapper, local IPC and packaging.
