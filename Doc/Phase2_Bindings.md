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
| `IcpServer` (`RegisterRaw`, `Start`, `Endpoint`, `Stop`, `Dispose`) | `icp_server_*`, `icp_reply_*` |
| `IcpClient` (`Connect`, `CallRaw`, `NotifyRaw`, `Dispose`) | `icp_client_*`, `icp_buffer_free` |
| `Icp.CallRaw`, `Icp.ServeRaw`, `Icp.Listen`, `Icp.ListenEndpoint`, `Icp.Configure`, `Icp.Shutdown` | one-line functions |
| `IcpMethod`, `IcpParam`, `IcpMethod.Signature`, `RegisterRaw(IcpMethod, …)` | typed descriptions |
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
6. **Raw names.** Every byte-level function ends in `Raw` (`CallRaw`, `ServeRaw`,
   `RegisterRaw`, `NotifyRaw`; renamed in task 2), so the plain names belong to the typed API.
7. **Method descriptions** are copied into native memory only for the duration of one call;
   the DLL copies what it keeps. `IcpMethod.Signature` caches the hash.
8. **Logging.** `Icp.SetLogger` is bound, but the DLL does not log anything yet.
9. **Not tested in-process:** `Icp.Shutdown`, which is once per process.

38 tests (Windows, Release and Debug): echo over TCP and a named pipe, every error status that
the C layer reports (invalid argument, not found, remote, auth, timeout, disconnected, state,
protocol), notify, stop and dispose inside a handler, use after dispose, 8 threads on one
client and on the pool, handlers surviving forced garbage collections, a 4 MB payload, the
golden signature hash and the DLL's typed-request checks.

## C# typed API: decisions from task 2

`Codec.cs`, `Invoker.cs`, `IcpMethodT.cs`, `IcpPeer.cs`, and typed members of `Icp`,
`IcpServer` and `IcpClient`. Same wire conventions as `icp.hpp`, so C# and C++ interoperate
without a shared file other than the method definition.

```csharp
// Plain functions: request = MessagePack array of the arguments, reply = the result.
Icp.Serve("Add", (int a, int b) => a + b);
int sum = Icp.Call<int>("tcp://pc-b:5555", "Add", 2, 3);

// Typed method: the delegate type is the definition (names, directions, types).
public delegate int MeasureFn(int channel, ref double gain, out string unit);
static readonly IcpMethod<MeasureFn> Measure = new("Measure");          // version 1

Icp.Serve(Measure, (int channel, ref double gain, out string unit) => { ...; return 0; });
MeasureFn measure = Measure.Bind("tcp://pc-b:5555");
int value = measure(1, ref gain, out string unit);
```

1. **The delegate type is the method definition.** `ref` is in/out and `out` is out, as in
   the report's parameter table; parameter names come from the delegate. The C++ equivalent is
   `icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)>`, and both give the golden
   hash `0x32ca1932fce7092f`. Handlers have the delegate type, so a handler with the wrong
   parameters does not compile, as in C++. `Func<>` and `Action<>` work for methods without
   ref or out.
2. **The caller gets a delegate of the same type** (`Bind`). It is compiled once with
   expression trees: a call boxes the arguments but uses no reflection. Out and ref
   arguments are written only after the whole reply is decoded, so a failed call changes
   nothing (as in C++). `Bind(peer)` uses the connection pool, `Bind(client)` a level 2 client.
3. **Type mapping is the C++ one**, so signatures agree: signed integers up to 32 bits and
   unsigned up to 16 bits (and `char`) → `i32`; `long`, `uint` → `i64`; `ulong` → `u64`;
   `float`, `double` → `f64`; `string`; `byte[]` and `(ReadOnly)Memory<byte>` → `bytes`;
   arrays and `List`/`IList`/`IReadOnlyList`/`IEnumerable` → `array` with the element type;
   dictionaries → `map`; enums by their underlying type. Other types need
   `[IcpStruct("Name")]`, the counterpart of `ICP_STRUCT_NAME`; anything else (for example
   `DateTime`) is refused when the `IcpMethod` is created, not at the first call.
4. **Structs.** MessagePack-CSharp encodes them. `[Key(0)]`, `[Key(1)]` ... give an array in
   field order, which is what C++ `MSGPACK_DEFINE` produces (tested against the C++ sample's
   `MoveResult`); string keys give a map, like `MSGPACK_DEFINE_MAP`. Which of the two is the
   cross-language rule is decided with the Python binding (task 4).
5. **Serializer options.** The default is MessagePack-CSharp's contractless resolver (classes
   without attributes travel as maps of their public members) with its limits for untrusted
   data, because requests come from other processes. `Icp.SerializerOptions` replaces it.
6. **Errors as in C++.** On the server, a wrong argument count or type becomes an error reply
   (`'Add' expects 2 argument(s) in a MessagePack array`, `'Add' argument 1 has the wrong
   type`); the caller gets `IcpRemoteException` with that text. A reply the caller cannot
   read is `IcpException` with `Protocol`.
7. **Synchronous only.** Delegates returning `Task` or `ValueTask` are refused with a message
   pointing to Phase 3, where asynchronous calls and handlers are planned.
8. **Timeouts.** `Bind(..., timeoutMs)`, `IcpClient.TimeoutMs`, and `IcpPeer(peer, timeoutMs)`
   for plain calls (the counterpart of `icp::proxy`); the default is 5 s everywhere.
9. **Not in this task:** interface proxies (`Icp.Proxy<T>`, task 5), optional parameters
   (the C interface supports them; no C# syntax yet), and trimming or native AOT (the
   expression trees and the contractless resolver need dynamic code).

60 tests in total. The 22 new ones cover plain functions with common types, argument and
result errors, notify, typed calls with ref and out (also on failure), structs, version
mismatch, type mapping against C++, GC and 8 threads. They also start the C++ sample server
`measure_server` and call `Measure`, `MoveTo` (struct result) and `Add` from C#. A rough
in-process timing showed no measurable cost of the typed layer over a raw call; task 8
measures it properly.
