# M0 evaluation: ZeroC Ice 3.8.3

Date: 13 December 2026. Machine: Windows 11 Home, Visual Studio 2026 (MSVC 14.52),
.NET SDK 10.0.402, Python 3.13.16 (64-bit). Packages: `ZeroC.Ice.Cpp` 3.8.3 (NuGet),
`ZeroC.Ice` and `ZeroC.Ice.Slice.Tools` 3.8.3 (NuGet), `zeroc-ice` 3.8.3 (pip).

## What was built

- `Device.ice`: the test case in Slice, Ice's interface definition language.
- `cpp/`, `cs/`, `py/`: one program per language. Each runs as a server or a client.
- `run_matrix.ps1`: downloads Ice, builds everything and runs every server × client pair.

Reproduce: `./run_matrix.ps1 -Iterations 5000` (downloads and builds into `_deps/`).

## Results: 3 × 3 matrix, 5000 calls per pair, loopback TCP

All 9 pairs return the correct values (`0`, `newGain = 2.2`, `unit = "mV"`).

| Server | Client | Result | p50 (µs) | p99 (µs) |
|---|---|---|---|---|
| C++ | C++ | pass | 81 | 194 |
| C++ | C# | pass | 199 | 528 |
| C++ | Python | pass | 136 | 419 |
| C# | C++ | pass | 204 | 531 |
| C# | C# | pass | 310 | 833 |
| C# | Python | pass | 236 | 807 |
| Python | C++ | pass | 157 | 470 |
| Python | C# | pass | 431 | 1534 |
| Python | Python | pass | 311 | 933 |

Latency is measured the same way for every candidate on this machine, so compare the
numbers between candidates, not with published figures.

## Findings

1. **License: GPLv2 or a paid commercial license** (`ICE_LICENSE.txt` in every package).
   IcpService's v2.0 Public release is planned as Apache-2.0 (report Section 17). A library
   that depends on Ice and is distributed must follow GPLv2, unless a commercial license is bought.
2. **No in/out parameters.** Slice has `out` parameters but no `ref`/inout. `ref double gain`
   became `double gain` in plus `out double newGain`. Out parameters map well: C# `out`,
   C++ references, a returned tuple in Python.
3. **Three separate runtimes, not one shared library.** C++ loads `Ice38.dll` (3.0 MB) and
   `bzip2.dll`; C# uses `Ice.dll` (0.6 MB), a fully managed implementation; Python uses
   `IcePy.pyd` (7.4 MB). All three speak the same protocol and interoperate without problems.
4. **C# is first-class.** Maintained by ZeroC and released together with C++ and Python (3.8.3);
   code generation runs automatically from the `.csproj`. Generated method names stay camelCase
   (`measure`), not C#-style `Measure`.
5. **Setup effort on Windows.** Python (`pip`) and C# (NuGet) worked immediately. C++ needed two
   build fixes: `bzip2.dll` is not part of `TARGET_RUNTIME_DLLS` and is exposed instead through the
   `ICE_RUNTIME_DLLS` property, which also has to be wrapped in `$<GENEX_EVAL:...>`. About half a day
   in total, including writing the three programs.
6. **Definition file is required.** Every call needs the Slice file and generated code; there is
   no natural "call a function by name" without one. A one-line call API like the plan's Section 21
   would be a layer on top (for example a generic operation carrying msgpack bytes).
7. **Covered by Ice that IcpService would otherwise build:** typed proxies and remote object
   references (object adapters), async calls, timeouts and retries, TLS (built into the 3.8 core),
   discovery (IceDiscovery). **Not covered:** shared memory, in/out parameters, one shared library.

## Verdict for Ice

Technically the closest match: all 9 language pairs work, out parameters, typed proxies and
remote references come for free, and C# support is first-class. It fails the one **must**
criterion, the license, for the planned Apache-2.0 public release. Ice remains an option only
if IcpService stays internal or a commercial license is bought. Final decision after eCAL and gRPC.
