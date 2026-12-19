# Phase 1 benchmark: IcpService with the M0 harness

Later measurements: the binding overhead in `Doc/Phase2_M2_Report.md`, and the p99 latency of
a call chain through four processes (Phase 3, M3) in `samples/inspect.md`.

Date: 13 December 2026. Same machine as the M0 evaluation (Windows 11 Home, Visual Studio 2026,
MSVC 14.52, .NET SDK 10.0.402, Python 3.13.16). IcpService Release build of this repository.
Packages: `msgpack` 1.2.4 (pip), `MessagePack` 3.1.12 (NuGet).

## What was built

- `cpp/icp_bench.cpp`: C++ server and client of the typed method
  `int Measure(int channel, ref double gain, out string unit)` through `icp.hpp`, plus a
  `throughput` mode (several threads sharing one connection). Built with the main project
  (CMake option `ICP_BUILD_BENCH`, on by default).
- `cs/`, `py/`: the same method over the C interface through P/Invoke and ctypes. They build
  the typed request `{sig, a}` themselves and take the signature hash from
  `icp_method_signature`. They stand in for the C# and Python bindings of Phase 2, so their
  numbers are an upper bound for those bindings.
- `run_bench.ps1`: builds everything, runs the 3 × 3 server × client matrix over TCP loopback
  and named pipes, then the throughput runs. Output in `_deps/` (ignored by git).

Every program checks `Measure(1, 2.0) == (0, 2.2, "mV")` before timing, as in M0.

Reproduce: `./run_bench.ps1 -Iterations 5000`.

## Results: 3 × 3 matrix, 5000 calls per pair, same PC

All 18 pairs return the correct values.

| Transport | Server | Client | Result | p50 (µs) | p99 (µs) |
|---|---|---|---|---|---|
| TCP | C++ | C++ | pass | 120 | 254 |
| TCP | C++ | C# | pass | 124 | 260 |
| TCP | C++ | Python | pass | 173 | 341 |
| TCP | C# | C++ | pass | 120 | 253 |
| TCP | C# | C# | pass | 130 | 280 |
| TCP | C# | Python | pass | 159 | 408 |
| TCP | Python | C++ | pass | 167 | 347 |
| TCP | Python | C# | pass | 173 | 338 |
| TCP | Python | Python | pass | 197 | 405 |
| pipe | C++ | C++ | pass | 86 | 203 |
| pipe | C++ | C# | pass | 106 | 342 |
| pipe | C++ | Python | pass | 122 | 240 |
| pipe | C# | C++ | pass | 91 | 300 |
| pipe | C# | C# | pass | 108 | 362 |
| pipe | C# | Python | pass | 121 | 258 |
| pipe | Python | C++ | pass | 135 | 266 |
| pipe | Python | C# | pass | 143 | 280 |
| pipe | Python | Python | pass | 163 | 351 |

## Same-load comparison, C++ ↔ C++

The M0 numbers were measured on different days, and this machine's load changes results by
tens of microseconds. So the four C++ programs were also run in alternating rounds
(3 rounds × 5000 calls each, median of the rounds), twice:

| Framework | p50 run 1 (µs) | p50 run 2 (µs) | p99 run 2 (µs) | M0 p50 (µs) |
|---|---|---|---|---|
| Ice 3.7 | 76 | 68 | 136 | 81 |
| **IcpService, pipe** | **91** | **88** | **204** | – |
| **IcpService, TCP** | **117** | **115** | **214** | – |
| eCAL 6.1 | 164 | 162 | 305 | 163 |
| gRPC 1.86 | 307 | 301 | 575 | 277 |

## Throughput: C++ server with 4 workers, C++ client threads on one connection, 3 s

| Transport | Threads | Calls/s | p50 (µs) | p99 (µs) | Failures |
|---|---|---|---|---|---|
| TCP | 1 | 7,546 | 122 | 261 | 0 |
| TCP | 2 | 10,918 | 172 | 340 | 0 |
| TCP | 4 | 13,143 | 288 | 581 | 0 |
| TCP | 8 | 13,834 | 553 | 1,022 | 0 |
| pipe | 1 | 10,368 | 86 | 251 | 0 |
| pipe | 2 | 15,704 | 112 | 316 | 0 |
| pipe | 4 | 19,658 | 194 | 353 | 0 |
| pipe | 8 | 19,390 | 388 | 788 | 0 |

## Findings

1. **Target met.** C++ ↔ C++ p50 is 115–120 µs over TCP and 86–91 µs over a pipe, against the
   Phase 1 target of 150 µs. That is about 30 % faster than eCAL and 2.6 times faster than gRPC
   over TCP, measured under the same load.
2. **Ice is still faster over TCP** (about 70–80 µs). Our own transport tests put the bare
   TCP round trip at 86–90 µs in the same session, so most of the gap is in the transport (two
   I/O threads and a strand hop per message) rather than in dispatch or msgpack (about 10 µs
   together). This is the place to look if the TCP number has to go down.
3. **Named pipes** beat TCP by about 30 µs and reach Ice's level. For callers on the same PC
   they are the faster choice.
4. **Language spread is small** because every language uses the same native core: C# adds
   about 5–20 µs, Python 30–80 µs (msgpack and ctypes per call). The Phase 2 bindings should
   come in at or below these numbers.
5. **Throughput** levels off at about 14,000 calls/s over TCP and 20,000 over a pipe on one
   connection. Calls on one connection are serialized through one session strand; spreading
   callers over several connections is the way to scale beyond that.
6. **Overload:** requests waiting for a worker are now limited (10,000 requests or 256 MB by
   default). Beyond that a call fails at once with `ICP_ERR_BUSY` and a one-way call is
   dropped; see `Doc/Phase1_C_API.md`, task 8. The added check (two atomic counters) did not
   change the numbers above.

## Verdict

IcpService meets the Phase 1 latency target on Windows: C++ p50 about 115 µs over TCP and 90 µs
over named pipes, ahead of eCAL and gRPC and close to Ice, with all 18 language and transport
pairs passing.
