# Getting started

## Install

| Language | Package | Notes |
|---|---|---|
| C# (.NET 10, x64) | NuGet `IcpService.Net` | The native library is inside, for Windows x64 and Linux x64 |
| Python 3.11+ (64-bit) | wheel `icpservice` | `pip install icpservice-<version>-py3-none-<platform>.whl`; needs `msgpack` (installed with it) |
| C++ 20 | `IcpService-<version>-<platform>.zip` / `.tar.gz` | Headers, library and a CMake package config |

Until the packages are published, take them from the `packages` artifact of a CI run, or build
them yourself (see [Deployment](deployment.md)). For C++ with CMake:

```cmake
find_package(IcpService 1.0 CONFIG REQUIRED)   # -DCMAKE_PREFIX_PATH=<unpacked package>
target_link_libraries(app PRIVATE IcpService::icpservice)
```

On Windows, copy `bin/icpservice.dll` next to your program.

## Serve a function and call it

The quickest way: register plain functions on the process-wide default server, start it with
`listen`, and call methods by endpoint. Arguments and results are MessagePack values, so they
cross languages as they are: numbers, strings, lists, maps, structs.

**Python**

<!-- example: docs/examples/python/guide.py#getting-started -->
```python
import icpservice as icp

@icp.serve                      # a plain function: arguments and result are MessagePack
def Add(a, b):
    return a + b

icp.listen("tcp://127.0.0.1:0")              # port 0: any free port
endpoint = icp.listen_endpoint()             # for example tcp://127.0.0.1:50123
print(icp.call(endpoint, "Add", 2, 3))       # 5
```

**C++**

<!-- example: docs/examples/cpp/guide.cpp#getting-started -->
```cpp
icp::serve("Add", [](int a, int b) { return a + b; });   // a plain function

icp::listen("tcp://127.0.0.1:0");                          // port 0: any free port
const std::string endpoint = icp::listen_endpoint();       // e.g. tcp://127.0.0.1:50123
std::cout << icp::call<int>(endpoint, "Add", 2, 3) << "\n";   // 5
```

**C#**

<!-- example: docs/examples/dotnet/Program.cs#getting-started -->
```csharp
Icp.Serve("Add", (int a, int b) => a + b);          // a plain function

Icp.Listen("tcp://127.0.0.1:0");                     // port 0: any free port
string endpoint = Icp.ListenEndpoint!;               // e.g. tcp://127.0.0.1:50123
Console.WriteLine(Icp.Call<int>(endpoint, "Add", 2, 3));   // 5
```

In real use the server and the caller are different programs, often in different languages: the
caller of a C# server's `Add` may be Python, and so on. `icp.call(peer, ...)`,
`icp::call<T>(peer, ...)` and `Icp.Call<T>(peer, ...)` open a connection to the peer on first use
and keep it for later calls.

## Next

- [Concepts](concepts.md): your own `Server` and `Client` objects, typed methods with out and
  in/out parameters, interfaces and proxies.
- [Errors](errors.md), [Threading](threading.md), then the feature pages.
