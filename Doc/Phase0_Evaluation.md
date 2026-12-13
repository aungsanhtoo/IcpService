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
| License fits (permissive needed for v2.0 Public) | Must | ✗ GPLv2 or commercial | | | |
| Out / in-out parameters | High | Out ✓; in-out ✗ (in + out) | | | |
| One-line call API achievable | High | Partly: typed proxies; call by name needs a layer | | | |
| C# binding quality and maintenance | High | ✓ First-class, released with C++ | | | |
| One shared native library | Medium | ✗ Three runtimes | | | |
| Remote object references | Medium | ✓ Proxies, object adapters | | | |
| Shared memory on the same PC | Low | ✗ | | | |
| Round-trip latency, 64 B (p50 / p99) | Medium | C++↔C++ 81 / 194 µs; cross-language 136–431 / 419–1534 µs | | | |
| Setup and build effort on Windows | Medium | Low: pip and NuGet; two CMake fixes for C++ | | | |
| Remaining effort to the v1.0 scope | High | Lower: transport, TLS, async, proxies exist; simple-call layer still needed | | | |

## Detailed results

- ZeroC Ice 3.8.3: [`eval/ice/RESULTS.md`](../eval/ice/RESULTS.md), all 9 language pairs pass.

## Result

- Decision:
- Reason:
- Date and participants:
