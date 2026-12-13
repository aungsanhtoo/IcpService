# IcpService

One native DLL (`icpservice.dll`) that lets C#, C++ and Python programs call each other's
functions across processes, on one PC or a local network, built on Asio.

Status: **Phase 0 (setup and evaluation)**. The DLL currently exposes only `icp_version` and
`icp_last_error`; the build, the three language bindings and the tests are in place so that
Phase 1 (native MVP) can start. Design and plan: [`Doc/`](Doc/).

## Repository layout

| Folder | Contents |
|---|---|
| `native/include/` | Public C interface `icpservice.h` and C++ wrapper `icp.hpp` |
| `native/src/` | DLL implementation |
| `tests/native/` | GoogleTest tests (C interface, Asio and msgpack toolchain check) |
| `python/` | Python binding (`ctypes`) and its tests |
| `dotnet/` | C# binding `IcpService.Net` (P/Invoke) and its xUnit tests |
| `Doc/` | Analysis report, development plan, Phase 0 evaluation plan |

Folders from the report's Section 13.1 that are not here yet (`idl/`, `tools/`, `samples/`,
`tests/integration/`, `tests/fuzz/`) are added in the phase that first needs them.

## Prerequisites (Windows x64)

- Visual Studio 2026 with "Desktop development with C++" (includes MSVC, CMake and vcpkg)
- .NET SDK 10
- Python 3.11 or newer, 64-bit

## Build and test

Run from the **Developer PowerShell for VS 2026** (it puts `cmake` on the PATH and sets `VCPKG_ROOT`):

```powershell
cmake --preset windows-x64          # first run downloads asio, msgpack and gtest through vcpkg
cmake --build --preset release
ctest --preset release              # C++, Python and C# tests
```

The DLL is written to `build/bin/Release/icpservice.dll`. The Python and C# tests load it through
the `ICPSERVICE_DLL` environment variable, which `ctest` sets.

## Branches

`main` is the stable branch. Work happens on short-lived branches (for example `phase0/setup`)
that merge into `main` through a pull request once CI passes.

## License

Not yet chosen: Apache-2.0 is proposed, after ownership approval (report Section 17).
