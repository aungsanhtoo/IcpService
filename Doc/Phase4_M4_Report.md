# Phase 4 (production, v1.0 Local): M4 report

19 December 2026. Branch `phase4/production` (tasks 1–5), based on `main` at a9e11c4
(`v1.0-rc.1` plus the v2.4 documents). Decisions per task:
[`Phase4_Production.md`](Phase4_Production.md).

**Version 1.0.0.** The project owner started task 5 on 19 December 2026. The merge into `main`
and the tag `v1.0.0` follow once CI passes on the branch.

## M4 acceptance criteria

| Criterion | Status | Evidence |
|---|---|---|
| Named-pipe ACL | **Met** (manual check with a second account open) | Task 2 (`d5cdf29`): `icp_server_set_pipe_access`. Listed accounts get client rights only (no `FILE_CREATE_PIPE_INSTANCE`), or a complete SDDL DACL. Tests read the DACL back in every layer. A connection from a real second Windows account is on the release checklist below |
| Packages built | **Met** | Task 3 (`d5583cf`, `1dfa669`): NuGet `IcpService.Net`, the wheel `icpservice` and the C++ ZIP/TGZ, for Windows x64 and Linux x64, built by CI (`packages`). `package-check` uses each one in a clean folder on both systems |
| Documentation complete | **Met** | Task 4 (`5d9826f`): user guide in nine pages, C API reference for all 45 functions, README for users. The guide's examples run as tests, and `docs.check` fails when the guide or the reference drifts from the code |
| Events (task 1 of the plan) | **Met** | Task 1 (`1bc8f7e`, `418ca1e`): publish and subscribe in the C API and all three bindings. Re-subscribe after reconnect; bounded queues with drop counts, so a slow subscriber never blocks the publisher |

## Scope delivered

| Task | Commit | Delivered |
|---|---|---|
| 1 Events | `1bc8f7e`, `418ca1e`, `889eda1` | `icp_server_publish`, `icp_client_subscribe`, `icp_client_unsubscribe`. C++ `publish` / `subscribe` / `icp::Subscription`, C# `Publish` / `Subscribe` / `Events<T>`, Python `publish` / `subscribe` / `events`. The follow-ups fix the GCC build of the wrapper and a race-prone object test found by CI |
| 2 Pipe access | `d5cdf29` | `icp_server_set_pipe_access` (names, SIDs or an SDDL DACL); clients open pipes with exactly the client rights |
| 3 Packages | `d5583cf`, `1dfa669` | CMake install and `IcpServiceConfig`, CPack, `tools/package_wheel.py`, NuGet with both native libraries; CI jobs `packages` and `package-check` |
| 4 Documentation | `5d9826f` | `docs/guide`, `docs/reference/c-api.md`, `docs/examples` (run as tests), `tools/doc_examples.py`, README |
| 5 M4 | this commit | This report; version 1.0.0 |

The C interface grew from 41 to **45 functions**, all appended; nothing of 1.0.0-rc.1 changed.
The wire protocol stays at version 1. Events are announced in the handshake (`"ev"`), and a
server sends Event frames only to clients that announce them.

## Tests

| Suite | Count | Runs as |
|---|---|---|
| Native (GoogleTest: C API, protocol, transport, RPC, async, heartbeat, chain, cancel, objects, events, pipe access, wrapper) | 256 | one ctest entry each |
| C# binding (xUnit) | 120 | `dotnet.binding` |
| Python binding (unittest) | 147 | `python.binding` |
| Tools (code generator, wheel builder) | 16 + up-to-date check | `tools.icpgen`, `tools.icpgen.samples` |
| Language matrix | 18 pairs (9 on Linux) | `interop.*` |
| Inspect demo | 8 scenarios | `demo.inspect` (+ `dotnet.inspect.build`) |
| Guide examples and docs check | 3 programs + check | `docs.examples.cpp`, `.python`, `.dotnet`, `docs.check` |
| Packages | wheel, NuGet, C++ on Windows and Linux | CI `package-check` |

ctest: **285 entries on Windows**, all passing in Release and in Debug. Linux is covered by CI
(linux-release, linux-asan) and a local GCC syntax check. A full Linux build in WSL no longer
fits in the development PC's memory.

### What CI taught

- Task 1: MSVC accepted a function returning `icp::Subscription` before that class was
  complete, and GCC did not (`418ca1e`). Since then, a GCC syntax check of the changed headers
  in WSL runs before each commit.
- Task 1: under the sanitizers, `Objects.GracePeriodKeepsObjectsUntilItEnds` checked `on_free`
  right after the grace period. It now waits for it (`889eda1`).
- Task 3: the new `package-check` job failed on Windows only because Git Bash there has no
  `unzip`. The ZIP is now extracted with Python (`1dfa669`). Every other package check passed
  on its first run.

## Release checklist (v1.0.0)

| Step | What |
|---|---|
| 1 | Done: version 1.0.0. `ICP_VERSION_SUFFIX` is empty; NuGet `1.0.0`, Python `1.0.0`, `vcpkg.json` `1.0.0` |
| 2 | Full verification (Windows Release and Debug, GCC check), push, CI green on the branch |
| 3 | Merge `phase4/production` into `main` with `git merge --no-ff`; CI green on `main`; tag `v1.0.0` |
| 4 | Update the analysis report and the development plan to v2.5 (`Doc/*.docx`, `Doc/*.pptx`) |
| 5 | Project owner: connect to a `pipe://` server from a second Windows account, without and then with `set_pipe_access` (refused, then admitted) |
| 6 | Project owner: choose the license (Apache-2.0 proposed). The packages carry no license field until then, and nothing is published |

## Open points

| Open point | Planned for |
|---|---|
| Measure latency again on a quiet machine (Phase 2 binding overhead and the chain) | Before publishing the packages |
| Publish the packages (NuGet.org, PyPI), after the license | With the license decision |
| C++ wrapper methods for the object grace period, revoke and the object count (the C functions work through `server.handle()`) | Phase 5 |
| Reduce the overhead of Python `async def` handlers (about 0.4–0.5 ms per hand-off) | Phase 5 |
| Asynchronous methods in the code generator (`idl/`) | Phase 5 |
| Reference types in typed methods | Phase 5 |
| Encryption (TLS), peer configuration (`icp_configure`), tokens for the default server | Phase 5 (network release) |
| Caller identity (`origin`) and permissions; configurable hop limit | Phase 5 |
