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
| License fits (permissive needed for v2.0 Public) | Must | | | | |
| Out / in-out parameters | High | | | | |
| One-line call API achievable | High | | | | |
| C# binding quality and maintenance | High | | | | |
| One shared native library | Medium | | | | |
| Remote object references | Medium | | | | |
| Shared memory on the same PC | Low | | | | |
| Round-trip latency, 64 B (p50 / p99) | Medium | | | | |
| Setup and build effort on Windows | Medium | | | | |
| Remaining effort to the v1.0 scope | High | | | | |

## Result

- Decision:
- Reason:
- Date and participants:
