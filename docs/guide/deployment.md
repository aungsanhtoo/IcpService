# Deployment

## Packages

| Package | Contents | Platforms |
|---|---|---|
| NuGet `IcpService.Net` | The C# binding, with the native library in `runtimes/<rid>/native` | win-x64, linux-x64 |
| Python wheel `icpservice` | The Python binding with the native library | `win_amd64`, `linux_x86_64` |
| `IcpService-<version>-win-x64.zip`, `...-linux-x64.tar.gz` | `include/` (`icpservice.h`, `icp.hpp`, msgpack-cxx), the library, `lib/cmake/IcpService` | Windows x64, Linux x64 |

CI builds all of them on every push (artifact `packages`) and checks each in a clean folder.
To build them yourself:

```powershell
cmake --preset windows-x64 && cmake --build --preset release
cmake --install build --config Release --prefix build/stage
cd build; cpack -C Release; cd ..                     # build/packages/IcpService-<version>-win-x64.zip
python tools/package_wheel.py --library build/stage/bin/icpservice.dll --out build/packages
dotnet pack dotnet/IcpService.Net -c Release -o build/packages -p:IcpNativeWinX64=build/stage/bin/icpservice.dll
```

## Runtime needs

- **Windows**: x64, Windows 10 or later, and the Visual C++ Redistributable (x64), which most PCs
  have; Python brings its own copy.
- **Linux**: x64 with glibc and libstdc++ of Ubuntu 24.04 or newer (the CI build).
- **C#**: .NET 10. **Python**: 3.11 or newer, 64-bit, with `msgpack`.
- In development, `ICPSERVICE_DLL` points C# and Python at a library of your choice.

## Versions and compatibility

- The library reports its version (`icp.version()`, `icp::version()`, `Icp.Version`).
- Within 1.x, the C API only grows: no function, struct layout, status code or documented
  behaviour changes, so a program built against 1.0 runs with any later 1.x library.
- The protocol is versioned; all 1.x peers work together. A newer feature needs both sides to
  have it (for example events need a 1.0 client and server; older clients get `STATE` when they
  subscribe).
- Typed methods carry a signature hash: change a method's parameters by giving it a new version,
  and serve both versions while callers move over.

## Logging

Since 1.1 the library logs:
- an audit line for every refused client (a wrong token, a TLS handshake that failed, a
  certificate not on the server's allowlist, no handshake in time) and every call a permission
  rule denied, as warnings; and for every connect and disconnect, at the info level. Each line
  names the peer's address and its verified name:
  `audit: denied peer=tls://10.0.0.5:51234 caller=pc-b method=Move reason="..."` (the format
  is in the [C API reference](../reference/c-api.md#callers-and-permissions));
- a warning for a `tcp://` server that accepts connections from the network without
  encryption (`icp_set_require_tls` makes that an error instead).

Payloads are never logged. (In 1.0, setting a logger was accepted, but nothing was logged.)
Route the messages into your own log:

| Python | C++ | C# |
|---|---|---|
| `icp.set_logger(fn, icp.LogLevel.INFO)` | `icp::set_logger(fn, ICP_LOG_INFO)` | `Icp.SetLogger((level, text) => ..., IcpLogLevel.Info)` |

## Heartbeats

Every connection checks that its peer is alive: after 1 s without traffic it sends a heartbeat,
and after 3 s without hearing anything it closes, so waiting calls fail with `DISCONNECTED` at
once instead of waiting for their timeout, and the server frees what that client held. Change it
with `set_heartbeat(interval, timeout)` before connecting (`0, 0` turns it off).

## Stopping

Servers stop when stopped or destroyed (`with`, `Dispose`, destructor): they stop accepting,
close connections and wait for running handlers. `shutdown()` stops the default server and the
connection pool; call it before unloading the library, not needed at process exit.
