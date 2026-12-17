# Phase 2: bindings (decisions per task)

Goal (development plan, weeks 5–8): C# and Python wrappers, one-line calls and typed proxies in
all three languages, and a code generator from a definition file. Exit criterion M2: all 9
server × client language pairs pass in CI.

Planned tasks: 1 C# core · 2 C# typed API · 3 Python core · 4 Python typed API · 5 typed
proxies · 6 code generator · 7 9-pair CI matrix · 8 samples and M2 demo.

## C# core binding: decisions from task 1

`dotnet/IcpService.Net/`, tested in `dotnet/IcpService.Net.Tests/` (ctest `dotnet.binding`).
It covers all 25 functions of `icpservice.h` and works at byte level: requests and replies are
MessagePack payloads. The typed API (task 2) builds on it.

| C# | C interface |
|---|---|
| `IcpServer` (`Register`, `Start`, `Endpoint`, `Stop`, `Dispose`) | `icp_server_*`, `icp_reply_*` |
| `IcpClient` (`Connect`, `Call`, `Notify`, `Dispose`) | `icp_client_*`, `icp_buffer_free` |
| `Icp.CallRaw`, `Icp.ServeRaw`, `Icp.Listen`, `Icp.ListenEndpoint`, `Icp.Configure`, `Icp.Shutdown` | one-line functions |
| `IcpMethod`, `IcpParam`, `IcpMethod.Signature`, `Register(IcpMethod, …)` | typed descriptions |
| `Icp.Version`, `Icp.LastError`, `Icp.SetLogger` | basics |

1. **Errors are exceptions.** Every non-OK status throws `IcpException` with `Status`
   (`IcpStatus`, the same numbers as `icp_status`) and the DLL's error text, read on the same
   thread straight after the call. `ICP_ERR_REMOTE` throws the subclass `IcpRemoteException`,
   matching `icp::error` and `icp::remote_error` in C++.
2. **Safe handles.** Servers and clients are `SafeHandle`s: no handle is used after it is
   freed, a call running on another thread keeps the handle alive until it returns, and a
   forgotten object is released by the garbage collector. A server that is only referenced by
   its running handlers can therefore be collected: keep a reference, or `using`.
3. **Handlers** are `IcpHandler`: `byte[]? Handler(ReadOnlySpan<byte> request)`. Null means an
   empty reply (void method). An exception is sent as the error text; no exception ever crosses
   into native code. A reply the DLL refuses (too large) is turned into an error reply.
4. **One native entry point.** All handlers go through one `[UnmanagedCallersOnly]` function;
   `user_data` is a `GCHandle` to the managed handler, so no delegate can be collected while
   native code holds it (report risk "callbacks garbage-collected"). A server frees its handles
   after `icp_server_destroy`, which waits for running handlers. If the server is disposed
   inside one of its own handlers, the DLL completes the destroy later, so the handles are then
   kept (a few bytes, once). Handlers of the default server live as long as the process, as in
   C++.
5. **`Icp.CallRaw` needs no pinning.** `icp_call` delivers the result on the calling thread
   before it returns, so a `[ThreadStatic]` slot carries the copied result (and the error text,
   read inside the callback) out of the callback.
6. **Raw names.** The byte-level one-line functions are `CallRaw` and `ServeRaw`, so that
   `Icp.Call<T>` and `Icp.Serve` stay free for the typed API of task 2.
7. **Method descriptions** are copied into native memory only for the duration of one call;
   the DLL copies what it keeps. `IcpMethod.Signature` caches the hash.
8. **Logging.** `Icp.SetLogger` is bound, but the DLL does not log anything yet.
9. **Not tested in-process:** `Icp.Shutdown`, which is once per process.

38 tests (Windows, Release and Debug): echo over TCP and a named pipe, every error status that
the C layer reports (invalid argument, not found, remote, auth, timeout, disconnected, state,
protocol), notify, stop and dispose inside a handler, use after dispose, 8 threads on one
client and on the pool, handlers surviving forced garbage collections, a 4 MB payload, the
golden signature hash and the DLL's typed-request checks.
