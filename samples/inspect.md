# The Inspect demo: one call chain through four processes and three languages

Phase 3 (task 7) demo of call chaining, from the development plan: a C# UI asks a C#
service to inspect a board image; the service asks a Python AI to find the defects; the AI
asks a C++ motion service to mark them.

```
A  C# UI          InspectSample ui        Inspect(image)            hop 0 in B
B  C# service     InspectSample service     └─ Detect(image)        hop 1 in C
C  Python AI      ai.py                          └─ MarkDefects(defects)   hop 2 in D
D  C++ motion     inspect_motion
```

| Process | Source | Serves |
|---|---|---|
| A, B | [`dotnet/inspect/Program.cs`](dotnet/inspect/Program.cs) | B: `Inspect(image)` (async, **one worker**), `Threshold()`, `Configure`, `LastChain()` |
| C | [`python/inspect/ai.py`](python/inspect/ai.py) | `Detect(image)` (`async def`), `Configure`, `LastChain()` |
| D | [`cpp/inspect/motion.cpp`](cpp/inspect/motion.cpp) | `MarkDefects(defects)`, `OpenAxis()` (a remote object), `Ping()`, `LastChain()`, `Objects()` |

All methods are plain functions (no definition file): the generator has no asynchronous
methods, and B's `Inspect` must be asynchronous so that C can call back into B while it
waits. A defect is a map `{"x", "y", "kind", "score"}` in every language. `LastChain()`
returns what a service saw of its last call chain (trace, hop, cancelled), so A can check it.

## What A checks

The image name picks the scenario (see `ai.py`).

| Scenario | Image | What it shows |
|---|---|---|
| chain A → B → C → D | `board-scratch` | Two defects found and marked; B, C and D report the same trace ID at hops 0, 1, 2 |
| clean board | `board-ok` | C finds nothing and does not call D |
| error origin | `no-model` | C raises "model not loaded"; A gets `IcpRemoteException` "Inspect ← Detect: model not loaded" |
| call back into the caller | `callback` | C calls B's `Threshold()` while B's `Inspect` waits for C, with B's single worker |
| deadline | `slow-motion` | A calls with 500 ms; D's 5 s move sees its chain cancelled by the deadline and stops; A gets an error after about 0.5 s |
| cancel | `slow-ai` | A cancels its `CancellationToken`; C's asyncio task, two hops down, is cancelled |
| loop | `loop` | C asks B to inspect again: B → C → B → … until the hop limit; A gets the error with the whole chain |
| remote object | – | A (C#) opens D's axis (C++): `MoveTo`, `Position`, an error, release; D holds no object afterwards |

A prints a table and exits 0 when all pass. With `--bench N` it then times N calls of each
step of the chain (below).

A deadline error has one of three forms, depending on which process notices first: A's own
timer (`IcpException`, `Timeout`), a deeper call timing out (`IcpRemoteException`, "… no reply
… within N ms") or a deeper handler cancelled by the deadline (`IcpRemoteException`, "… the
handler was cancelled"). Every hop has the same deadline, so under load any of them can win.

## Running it

Build first (see the main README). ctest runs it as `demo.inspect` (Windows and Linux, not
under the sanitizers):

```
ctest --preset release -R inspect
```

By hand, with latency:

```powershell
$env:ICPSERVICE_DLL = "$PWD\build\bin\Release\icpservice.dll"
$env:PYTHONPATH = "$PWD\python"
$env:PYTHONIOENCODING = "utf-8"
dotnet build samples/dotnet/inspect -c Release
$cs = "samples\dotnet\inspect\bin\Release\net10.0\InspectSample.dll"
python samples/run_inspect.py --motion build/bin/Release/inspect_motion.exe `
       --ai python samples/python/inspect/ai.py --service dotnet $cs service `
       --ui dotnet $cs ui --bench 5000
```

`run_inspect.py` starts D, C and B on free ports, runs A with their endpoints and stops them.

## Latency

`--bench 5000`, 5000 calls after 50 warm-up calls, TCP loopback, one PC (Windows 11 Home,
Release build, 19 December 2026), two runs:

| Step | p50 (µs) | p99 (µs) |
|---|---|---|
| A → D, C++ handler | 265 / 347 | 684 / 933 |
| A → B, C# handler | 288 / 256 | 664 / 680 |
| A → C, Python handler | 440 / 426 | 1077 / 985 |
| A → C, Python `async def` handler | 973 / 783 | 1900 / 1623 |
| A → B → C, Inspect of a clean board | 1074 / 1318 | 2299 / 3021 |
| **A → B → C → D, Inspect with 2 defects** | **1936 / 2084** | **4837 / 4925** |

The PC was not quiet: the same step varies by up to 40 % between runs. A Python `async def`
handler costs about 0.4–0.5 ms more than a plain one (the hand-off to the asyncio loop and
back), and a Python handler that awaits a call pays it again.
