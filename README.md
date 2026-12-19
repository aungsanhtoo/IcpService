# IcpService

One native DLL (`icpservice.dll`) that lets C#, C++ and Python programs call each other's
functions across processes, on one PC or a local network, built on Asio.

Status: **Phase 3 (robustness) complete, M3 met; the C API is frozen as 1.0.0-rc.1**
([report](Doc/Phase3_M3_Report.md)); Phase 4 (v1.0 Local: named-pipe access, events, packages,
documentation) next. Phase 3 added asynchronous calls and handlers, heartbeats and reconnect,
call chaining (trace, deadline, hop limit, error origin), cancellation and remote objects with
leases, shown by the [Inspect demo](samples/inspect.md) through four processes and three
languages. The DLL serves and calls methods over TCP and
Windows named pipes, with a C interface (`icpservice.h`) and a header-only C++ wrapper
(`icp.hpp`). The C# binding is usable: plain calls (`Icp.Call<int>(peer, "Add", 2, 3)`) and
typed methods with `ref` and `out` parameters, tested against the C++ sample server. The
Python binding has the same two levels (`icp.call(peer, "Add", 2, 3)`, and typed methods
defined by an annotated stub, with out values returned as a tuple). It needs the `msgpack`
package (`python -m pip install msgpack`). Typed proxies call a whole service like a local
object: `Icp.Proxy<IDevice>(peer)` in C#, `icp.proxy(Device, peer)` in Python, structs of
`Method::bind(peer)` in C++. A service can be defined once in a TOML file (`idl/`) and
generated for all three languages with `tools/icpgen.py`. Sample servers and clients in
the three languages work in every combination: ctest runs all nine server/client pairs
(`interop.<server>.<client>`), over TCP and, on Windows, named pipes. It builds and is tested
on Windows x64 and Linux x64. Design and plan: [`Doc/`](Doc/); decisions and open points:
[`Doc/Phase1_C_API.md`](Doc/Phase1_C_API.md), [`Doc/Phase2_Bindings.md`](Doc/Phase2_Bindings.md),
[`Doc/Phase2_M2_Report.md`](Doc/Phase2_M2_Report.md), [`Doc/Phase3_Robustness.md`](Doc/Phase3_Robustness.md),
[`Doc/Phase3_M3_Report.md`](Doc/Phase3_M3_Report.md).

## Repository layout

| Folder | Contents |
|---|---|
| `native/include/` | Public C interface `icpservice.h` and C++ wrapper `icp.hpp` |
| `native/src/` | DLL implementation |
| `tests/native/` | GoogleTest tests (framing, transport, dispatch, C interface, C++ wrapper) |
| `python/` | Python binding `icpservice` (`ctypes`) and its tests |
| `dotnet/` | C# binding `IcpService.Net` (P/Invoke) and its xUnit tests |
| `idl/` | Service definition files (TOML) and their format |
| `tools/` | `icpgen.py`: C++, C# and Python code from a definition file |
| `cmake/` | `icp_generate_cpp()`: generate a C++ header at build time |
| `samples/cpp/measure/` | C++ server and client of the `idl/device.toml` service |
| `samples/dotnet/measure/` | The same in C#: `MeasureSample server` / `client` |
| `samples/python/measure/` | The same in Python: `measure.py server` / `client` |
| `samples/run_pair.py`, `samples/demo.py` | One server/client pair (used by ctest); all nine pairs with result and latency tables ([`samples/README.md`](samples/README.md)) |
| `bench/` | Benchmark against the M0 frameworks; results in `bench/RESULTS.md` |
| `eval/` | Phase 0 evaluation of Ice, eCAL and gRPC |
| `samples/cpp/inspect/`, `samples/python/inspect/`, `samples/dotnet/inspect/` | The Inspect demo: one call chain through four processes ([`samples/inspect.md`](samples/inspect.md)) |
| `Doc/` | Analysis report, development plan, Phase 0 evaluation, Phase 1–3 decisions and reports |

Folders from the report's Section 13.1 that are not here yet (`tests/integration/`,
`tests/fuzz/`) are added in the phase that first needs them.

## Prerequisites (Windows x64)

- Visual Studio 2026 with "Desktop development with C++" (includes MSVC, CMake and vcpkg)
- .NET SDK 10
- Python 3.11 or newer, 64-bit, with `msgpack` (`python -m pip install msgpack`)

## Build and test

Run from the **Developer PowerShell for VS 2026** (it puts `cmake` on the PATH and sets `VCPKG_ROOT`):

```powershell
cmake --preset windows-x64          # first run downloads asio, msgpack and gtest through vcpkg
cmake --build --preset release
ctest --preset release              # C++, Python and C# tests, and the language matrix
ctest --preset release -R interop   # only the server/client pairs
```

The DLL is written to `build/bin/Release/icpservice.dll`. The Python and C# tests load it through
the `ICPSERVICE_DLL` environment variable, which `ctest` sets.

## Linux x64

Needs GCC 13 or Clang 17 or newer, CMake 3.25 or newer, Ninja, a vcpkg clone in `VCPKG_ROOT`,
and for the binding tests Python 3.11+ and the .NET 10 SDK. Named pipes (`pipe://`) are Windows
only; on Linux they fail with `ICP_ERR_INVALID_ARG` until the Unix domain socket transport of
Phase 6.

```bash
cmake --preset linux-x64
cmake --build --preset linux-release      # build-linux/bin/Release/libicpservice.so
ctest --preset linux-release

# Native tests under AddressSanitizer and UndefinedBehaviorSanitizer (as in CI)
cmake --preset linux-asan && cmake --build --preset linux-asan && ctest --preset linux-asan
```

## Branches

`main` is the stable branch. Work happens on short-lived branches (for example `phase0/setup`)
that merge into `main` through a pull request once CI passes.

## License

Not yet chosen: Apache-2.0 is proposed, after ownership approval (report Section 17).
