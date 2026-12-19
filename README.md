# IcpService

Call C++, C# and Python functions across processes, on one PC or a local network.

One native library (`icpservice.dll` on Windows, `libicpservice.so` on Linux) does the work.
Thin bindings for C++, C# and Python sit on it and speak one protocol, so any client works with
any server, in any language:

```python
# server.py
import icpservice as icp

@icp.serve
def Add(a, b):
    return a + b

icp.listen("tcp://127.0.0.1:5555")
input("serving; Enter stops\n")
```

```csharp
// a C# client
int sum = Icp.Call<int>("tcp://127.0.0.1:5555", "Add", 2, 3);   // 5
```

```cpp
// a C++ client
int sum = icp::call<int>("tcp://127.0.0.1:5555", "Add", 2, 3);   // 5
```

## Features

- **Calls** in three styles: plain functions; typed methods with out and in/out parameters, with
  a signature check; and interfaces with proxies. Code can be generated for all three languages
  from one definition file.
- **Calls run blocking or asynchronously**, including `async` handlers in C# and Python.
- **Call chains** across processes carry one trace ID and one deadline. Cancelling a call
  reaches every service in its chain, loops are stopped, and errors show where they came from.
- **Remote objects** stay in the server and are leased to their caller, so a crashed client
  never leaks them.
- **Events** go from a server to its subscribers (publish and subscribe). A slow subscriber
  never blocks the publisher.
- **Connections** run over TCP and Windows named pipes, with tokens, heartbeats and reconnects.
  Pipes are limited to chosen Windows accounts.

## Get it

| Language | Package |
|---|---|
| C# (.NET 10) | NuGet `IcpService.Net` |
| Python 3.11+ | wheel `icpservice` |
| C++ 20 | `IcpService-<version>-<platform>.zip` / `.tar.gz` with a CMake package config |

These are for Windows x64 and Linux x64. Until the packages are published, take them from the
`packages` artifact of a CI run, or [build them](docs/guide/deployment.md#packages).

## Documentation

- [User guide](docs/guide/README.md): getting started in each language, concepts, errors,
  threading, call chains, remote objects, events, security, deployment. Its examples run as
  tests.
- [C API reference](docs/reference/c-api.md)
- [Samples](samples/README.md): one service in three languages, every server with every client,
  and the [Inspect demo](samples/inspect.md), one call chain through four processes.

## Status

Version 1.0 (local use: one PC and a trusted local network) is in its last phase. The C API is
frozen: from 1.0 on, functions are only appended. The network release (TLS, peer configuration)
follows. Design, plan and decisions are in [`Doc/`](Doc/), most recently
[`Doc/Phase4_Production.md`](Doc/Phase4_Production.md).

## Building from source

### Windows x64

You need:

- Visual Studio 2026 with "Desktop development with C++" (MSVC, CMake and vcpkg)
- The .NET 10 SDK
- Python 3.11 or newer, 64-bit, with `msgpack` (`python -m pip install msgpack`)

Run from the **Developer PowerShell for VS 2026**, which puts `cmake` on the PATH and sets
`VCPKG_ROOT`:

```powershell
cmake --preset windows-x64          # first run downloads asio, msgpack and gtest through vcpkg
cmake --build --preset release
ctest --preset release              # C++, Python and C# tests, the language matrix, the guide's examples
```

The library is written to `build/bin/Release/icpservice.dll`. The Python and C# tests load it
through the `ICPSERVICE_DLL` environment variable, which `ctest` sets.

### Linux x64

You need:

- GCC 13 or Clang 17 or newer
- CMake 3.25 or newer, and Ninja
- A vcpkg clone in `VCPKG_ROOT`
- For the binding tests, Python 3.11+ and the .NET 10 SDK

Named pipes (`pipe://`) are Windows only.

```bash
cmake --preset linux-x64
cmake --build --preset linux-release      # build-linux/bin/Release/libicpservice.so
ctest --preset linux-release

# Native tests under AddressSanitizer and UndefinedBehaviorSanitizer (as in CI)
cmake --preset linux-asan && cmake --build --preset linux-asan && ctest --preset linux-asan
```

### Repository layout

| Folder | Contents |
|---|---|
| `native/include/` | The C interface `icpservice.h` and the header-only C++ wrapper `icp.hpp` |
| `native/src/` | The library |
| `python/`, `dotnet/` | The Python binding (`ctypes`) and the C# binding (P/Invoke), with their tests |
| `docs/` | User guide, C API reference, and the guide's examples (`docs/examples`) |
| `idl/`, `tools/icpgen.py` | Service definition files and the code generator |
| `samples/` | The device service in three languages, and the Inspect demo |
| `tests/native/` | GoogleTest tests of the library and the C++ wrapper |
| `tests/packages/` | Checks that use each package in a clean folder (CI) |
| `bench/`, `eval/` | Benchmark and the Phase 0 evaluation |
| `Doc/` | Analysis report, development plan, and the decisions and reports of each phase |

`main` is the stable branch. Work happens on phase branches that merge into `main` once CI
passes.

## License

Not chosen yet: Apache-2.0 is proposed, pending the owner's approval.
