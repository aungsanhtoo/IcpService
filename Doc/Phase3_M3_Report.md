# Phase 3 (robustness): M3 report

19 December 2026. Branch `phase3/robustness` (tasks 1–8), based on `main` at
66677a3. Decisions per task: [`Phase3_Robustness.md`](Phase3_Robustness.md).

**The API is frozen as 1.0.0-rc.1.** The project owner decided the deadline errors and
approved the C header ([The freeze](#the-freeze)). The merge into `main` and the tag
`v1.0-rc.1` follow once CI passes on the branch.

## M3 acceptance criteria

From the development plan (slide 18): *Remote references, call chaining, reconnect; p99
latency measured* (M3, week 13), and from slide 15: *Stable API frozen as v1.0-rc*.

| Criterion | Status | Evidence |
|---|---|---|
| Remote references | **Met** | Task 6 (`c7417f7`): `icp_object_export`, leases per client with a grace period, revoke, release by the caller; `icp::Object` / `icp::Ref`, `IcpObject` / `IcpRef`, `icp.Object` / `icp.Ref`; leak tests in every layer; a C++ object called from C# in the Inspect demo |
| Call chaining | **Met** | Tasks 4 and 5 (`0ce75db`, `5889e49`): trace ID, deadline, hop limit, error origin, cancellation, in the C API and all three bindings. Task 7: the Inspect demo checks each across four processes and three languages |
| Reconnect | **Met** | Task 3 (`f6a837f`): heartbeats; client handles reconnect on the next call; leases survive a reconnect within the grace period (task 6) |
| p99 latency measured | **Met** (to be measured again on a quiet PC) | Task 7: `samples/inspect.md`. Full chain A → B → C → D (4 processes, 3 hops): p50 about 2.0 ms, p99 about 4.9 ms; one hop to C++: p99 0.7–0.9 ms |
| Stable API frozen as v1.0-rc | **Met** | C header approved by the project owner (19 December 2026, [`Phase1_C_API.md`](Phase1_C_API.md#sign-off)); version 1.0.0-rc.1 |

## Scope delivered

| Task | Commit | Delivered |
|---|---|---|
| 1 Asynchronous calls | `5f20d02` | `icp_client_call_async`, `icp_call_async`. C++ `std::future`, C# `Task`, Python `Future` and `acall`, async proxy methods |
| 2 Asynchronous handlers | `e2f03ad` | `icp_reply_defer`. C++ `on_async` with `icp::Respond<T>`, C# handlers returning `Task`, Python `async def` handlers |
| 3 Heartbeat and reconnect | `f6a837f`, `e815697` | `icp_set_heartbeat` (1 s / 3 s); a silent peer fails waiting calls at once; client handles reconnect on the next call, calls are never sent again |
| 4 Call chaining | `0ce75db` | Trace ID, deadline and hop on every call; hop limit 8; error origin ("Inspect ← Detect: …"); `icp_context_get` / `_set` / `_free` / `_info` |
| 5 Cancellation | `5889e49` | `icp_context_create` / `_cancel` / `_cancelled` / `_on_cancel`, `ICP_ERR_CANCELLED`, the Cancel frame; deadlines, closed connections and server stops cancel handlers |
| 6 Remote objects with leases | `c7417f7`, `9210051`, `6d781e9` | `icp_object_export`, `icp_server_revoke`, `icp_server_set_object_grace`, `icp_server_object_count`; the follow-up commits fix race-prone tests found by CI |
| 7 Tests and demo | `6893f1f`, `5e90b32`, `f603c35`, `507f0d9`, `7750630` | The Inspect demo, `demo.inspect` in ctest, p99 latency; failed tests reported as CI annotations; two more race-prone tests fixed |
| 8 M3 | `3159f26`, `eb2573a`, this commit | This report; deadline errors always `ICP_ERR_TIMEOUT`; header sign-off; version 1.0.0-rc.1 |

The C interface grew from 25 to **41 functions**, all appended; no function of Phases 1–2
changed. The wire protocol stays at version 1: new frames (Cancel, type 7) and handshake keys
(`"hb"`, `"cancel"`, `"cid"`) are sent only to peers that announce them, and older peers
ignore the new optional keys.

## Tests

| Suite | Count | Runs as |
|---|---|---|
| Native (GoogleTest: C API, protocol, transport, RPC, async, heartbeat, chain, cancel, objects, wrapper) | 239 | one ctest entry each |
| C# binding (xUnit) | 112 | `dotnet.binding` |
| Python binding (unittest) | 138 | `python.binding` |
| Code generator | 13 + up-to-date check | `tools.icpgen`, `tools.icpgen.samples` |
| Language matrix | 18 pairs (9 on Linux) | `interop.*` |
| Inspect demo | 8 scenarios | `demo.inspect` (+ `dotnet.inspect.build`) |

ctest: **266 entries on Windows**, all passing in Release and in Debug; **245 on
Linux** (WSL, Ubuntu 24.04, Release). The sanitizer preset runs the native tests and the C++
samples. CI: windows-x64, linux-release and linux-asan.

### What CI taught

- Task 3: the heartbeat tests needed wider timings on the CI machines (`e815697`).
- Task 6: the windows-x64 test step failed twice while every test passed locally. A stress
  run (the Release tests repeated with 10 of 12 CPU cores kept busy) found five tests that
  assumed something happens within a fixed time (`9210051`). The CI log then named the
  actual failure, a C# test that measured overlapping calls with a stopwatch (`6d781e9`).
  Both kinds now wait for events, or check on the server.
- Task 7: the demo passed 20 times in a row under the same CPU load before it was committed,
  but the windows-x64 test step failed again, in the Python suite. To read such failures
  without signing in to GitHub, CI now prints the output of each failed test as an annotation
  (`tools/ci_failures.py`, readable through the REST API; `5e90b32`, `f603c35`). The
  annotations named `python.binding`; a stress run of that suite reproduced it in
  `test_deadline_cancels_the_handler_task`: the deadline race of decision 2 below, which the
  native test already allowed. The Python test and its C# twin now accept both outcomes, as
  the native test does (`507f0d9`). The next run failed in linux-asan, and the annotation named
  the test and the line at once: `Wrapper.RemoteObjects` expected the object of a destroyed
  client to stay for the grace period, but the test's last reference sent its release just
  before the client closed, and under the sanitizers it got out. The test now holds a lease
  that no reference releases (a raw reply), so the check is deterministic (`7750630`).
- Linux for these two test fixes was checked by CI only: the local WSL run was stopped when
  the development PC ran low on memory.

## Latency

`samples/inspect.md`, `--bench 5000`, TCP loopback, development PC (Windows 11 Home), two runs:

| Step | p50 (µs) | p99 (µs) |
|---|---|---|
| A → D, C++ handler | 265–347 | 684–933 |
| A → B, C# handler | 256–288 | 664–680 |
| A → C, Python handler | 426–440 | 985–1077 |
| A → C, Python `async def` handler | 783–973 | 1623–1900 |
| A → B → C, Inspect of a clean board | 1074–1318 | 2299–3021 |
| **A → B → C → D, Inspect with 2 defects** | **1936–2084** | **4837–4925** |

The PC was not quiet (the same step varies by up to 40 % between runs), as in Phase 2. The
numbers should be measured again on a quiet machine before the release. A Python `async def`
handler costs about 0.4–0.5 ms more than a plain one.

## The freeze

Decisions by the project owner:

1. **C header: approved** (19 December 2026): `native/include/icpservice.h`, 41 functions;
   the sign-off table in [`Phase1_C_API.md`](Phase1_C_API.md#sign-off). Open since M1.
2. **Deadline errors: decided, always `ICP_ERR_TIMEOUT`** (19 December 2026;
   [task 7, item 4](Phase3_Robustness.md#tests-and-demo-decisions-from-task-7)). A passed
   deadline used to reach the caller as `ICP_ERR_TIMEOUT`, or as `ICP_ERR_REMOTE` with "… no
   reply … within N ms" or "… the handler was cancelled", depending on which process noticed
   first. Now the server sends such errors with the code `ICP_ERR_TIMEOUT`, keeping text and
   chain. Implemented in `eb2573a`.

The steps of the freeze (task 8):

| Step | What |
|---|---|
| 1 | Done: decision 2 implemented (`eb2573a`) |
| 2 | Done: version 1.0.0-rc.1. `CMakeLists.txt` keeps `VERSION 1.0.0` and adds `ICP_VERSION_SUFFIX` (`-rc.1`); `icp_version()` reports `1.0.0-rc.1`, which the tests in every language check. NuGet package `1.0.0-rc.1`, Python package `1.0.0rc1` (PEP 440), `vcpkg.json` `1.0.0-rc.1` |
| 3 | Full verification (Windows Release and Debug, Linux), push, CI green |
| 4 | Merge `phase3/robustness` into `main` with `git merge --no-ff`; CI green on `main`; tag `v1.0-rc.1` |
| 5 | Update the analysis report and the development plan to v2.4 (`Doc/*.docx`, `Doc/*.pptx`) |

After the freeze, functions are only appended to `icpservice.h`, existing signatures and
behaviour do not change, and the protocol stays compatible with version 1 peers.

## Open points

| Open point | Planned for |
|---|---|
| Measure latency again on a quiet machine (Phase 2 binding overhead and the chain) | Before the release |
| Reduce the overhead of Python `async def` handlers (about 0.4–0.5 ms per hand-off) | Phase 4 |
| Asynchronous methods in the code generator (`idl/`), so typed services can be asynchronous | Phase 4 |
| Reference types in typed methods (remote objects work with plain functions and object methods) | Phase 4 |
| Caller identity (`origin`) and permissions | Phase 5 |
| Hop limit configurable (`icp_configure`) | Phase 5 |
