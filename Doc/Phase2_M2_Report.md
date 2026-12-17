# Phase 2 (bindings): M2 report

Date: 17 December 2026. Branch `phase2/bindings` (8 tasks), based on `main` at 39afaf5.
Decisions per task: [`Phase2_Bindings.md`](Phase2_Bindings.md).

## M2 acceptance criteria

From the development plan (slide 18): *9 server × client combinations pass in CI; proxies work.*

| Criterion | Status | Evidence |
|---|---|---|
| 9 server × client combinations pass | **Met** (CI on `main` at 281b587: windows-x64, linux-release and linux-asan pass) | ctest `interop.<server>.<client>`: 9 pairs over TCP on Windows and Linux, plus 9 over named pipes on Windows. All pass in CI and locally in Release and Debug |
| Typed proxies work in C#, C++ and Python | **Met** | `Icp.Proxy<IDevice>(peer)`, `icp.proxy(Device, peer)` and the generated `device::DeviceProxy` are used by the sample clients in every pair, and covered by unit tests in each language |

The CI workflow runs the same ctest presets on `windows-latest` and `ubuntu-24.04`. The first
CI runs of the branch failed in `linux-release` only: two binding tests (since task 1) expected
`pipe://` to be refused when a server is created on Linux, but the library refuses it in
`start()`. Fixed on `main` in 281b587 and checked first on Linux (WSL, Ubuntu 24.04: 144 of 144
tests, including the .NET tests and all 9 pairs); CI is green since then. After the C header
review input, `icp_server_create` itself now refuses `pipe://` off Windows, and the tests
expect the error there again.

## Result matrix

Every client makes the same checks against every server: a plain call (`Add`); `Measure`
with in/out and out parameters (the gain is clamped and written back, and the unit is
returned); `MoveTo` with a struct result; an exception in the server arriving as a remote
error with its text; and a call through a peer with a timeout.

| Server ↓ · Client → | C++ | C# | Python |
|---|---|---|---|
| **C++** | pass | pass | pass |
| **C#** | pass | pass | pass |
| **Python** | pass | pass | pass |

Same result over named pipes. Reproduce with `python samples/demo.py --transport both`.

## Scope delivered

| Task | Delivered |
|---|---|
| 1 C# core | P/Invoke over all 25 C functions; errors as exceptions; safe handles; one trampoline for all handlers |
| 2 C# typed API | `Icp.Call<T>`, `Icp.Serve`, `IcpMethod<TDelegate>` with `ref`/`out` parameters; MessagePack-CSharp |
| 3 Python core | ctypes over all 25 C functions (no compiler needed); GIL released during calls; safe shutdown at exit |
| 4 Python typed API | `icp.call`, `icp.serve`, `@icp.method` stubs; out values as a tuple; `msgpack` dependency |
| 5 Typed proxies | `Icp.Proxy<T>` (C#), `icp.proxy` (Python), `Method::bind` and `icp::Bound` (C++) |
| 6 Code generator | `tools/icpgen.py`: one TOML file in `idl/` → C++ header, C# interface, Python module; CMake and MSBuild integration |
| 7 Language matrix | C# and Python samples; `samples/run_pair.py`; 18 `interop.*` ctest entries |
| 8 Samples and demo | `samples/README.md`, `samples/demo.py` (result and latency tables), `--bench` in all clients, this report |

The C interface did not change in Phase 2: the bindings use the 25 functions of Phase 1
as they are.

## Tests

| Suite | Count | Runs as |
|---|---|---|
| Native (GoogleTest: C API, transport, RPC, wrapper) | 141 | one ctest entry each |
| C# binding (xUnit) | 70 | `dotnet.binding` |
| Python binding (unittest) | 88 | `python.binding` |
| Code generator | 13 + up-to-date check | `tools.icpgen`, `tools.icpgen.samples` |
| Language matrix | 18 pairs | `interop.*` (+ `dotnet.sample.build` fixture) |

ctest: 165 entries on Windows and 144 on Linux, all passing in Release and Debug on Windows
and in Release on Linux. On Linux the named-pipe
pairs do not exist (pipes are Windows only until Phase 6). The sanitizer preset runs the native
tests and `interop.cpp.cpp`, because Python and .NET cannot load an ASan-instrumented library.

## Latency of a typed call

`python samples/demo.py --transport both --bench 5000`: p50 / p99 in µs of the generated typed
`Measure` call, 5000 calls after 200 warm-up calls, one PC (Windows 11 Home).

| TCP: Server ↓ · Client → | C++ | C# | Python |
|---|---|---|---|
| **C++** | 237 / 391 | 244 / 479 | 274 / 447 |
| **C#** | 237 / 464 | 275 / 562 | 306 / 570 |
| **Python** | 322 / 569 | 366 / 665 | 462 / 809 |

| Named pipe: Server ↓ · Client → | C++ | C# | Python |
|---|---|---|---|
| **C++** | 156 / 268 | 241 / 513 | 259 / 482 |
| **C#** | 180 / 366 | 228 / 427 | 278 / 505 |
| **Python** | 276 / 446 | 314 / 661 | 359 / 559 |

**These absolute numbers are not comparable with Phase 1.** On the same day, the Phase 1
benchmark (`bench/cpp`, C++ ↔ C++ over TCP) measured 184–330 µs p50, against 120 µs on 13
December, so the PC was about twice as slow and noisy. Successive runs differed by up to
100 µs per cell. Relative to the C++ client on the same server and transport, the tables
above give:

- C# client: +7 to +86 µs (budget from the status deck: about +20 µs);
- Python client: +37 to +140 µs (budget: about +80 µs);
- Python server: +85 µs (TCP) and +120 µs (pipe) over a C++ server, with a C++ client.

The budget is therefore **not confirmed yet**. It is not an M2 criterion, but it should be
measured again on a quiet machine. `samples/demo.py --bench` and `bench/run_bench.ps1` should
run back to back, and the numbers should go into `bench/RESULTS.md`. p99 latency is an M3
criterion. Throughput was not measured in Phase 2.

## Open points

| Open point | Planned for |
|---|---|
| Measure the binding overhead again on a quiet machine | Early Phase 3 |
| Formal review and sign-off of `icpservice.h` (M1 criterion): review input and proposals applied, sign-off by a reviewer still open | Before Phase 3 freezes the API (M3) |
| Async calls in C# (`Task`) and Python (`asyncio`); handlers returning `Task` are refused today | Phase 3 |
| NuGet and PyPI packages; a NuGet build task for the generator | Phase 4 |
| `pipe://` on Linux (Unix domain sockets) | Phase 6 |

## After the merge (17 December 2026)

- `main` at 281b587: CI green on Windows and Linux (see above).
- Merged branches `phase0/*`, `phase1/native-mvp` and `phase2/bindings` deleted.
- Analysis report and development plan updated to v2.3: build-or-adopt result, definition-file
  format as implemented, milestone status and next steps.
