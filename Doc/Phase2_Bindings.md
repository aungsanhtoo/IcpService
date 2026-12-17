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
   dictionaries → `map` with key and value types; enums by their underlying type. (Since the
   header review, the full nested type is part of the signature: see Doc/Phase1_C_API.md.) Other types need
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

## Python core binding: decisions from task 3

`python/icpservice/` (`_native.py`: ctypes declarations of all 25 functions; `_core.py`: the
API), tested in `python/tests/` (ctest `python.binding`). Byte level like the C# core; the
typed API (task 4) builds on it.

| Python | C interface |
|---|---|
| `Server(endpoint, token)`: `register_raw`, `start`, `endpoint`, `stop`, `close`, `with` | `icp_server_*`, `icp_reply_*` |
| `Client(endpoint, token, timeout)`: `call_raw`, `notify_raw`, `timeout`, `close`, `with` | `icp_client_*`, `icp_buffer_free` |
| `call_raw`, `serve_raw`, `listen`, `listen_endpoint`, `configure`, `shutdown` | one-line functions |
| `MethodDescription`, `Param`, `Type`, `Direction`, `PassMode`, `.signature` | typed descriptions |
| `version`, `last_error`, `set_logger`, `library_path` | basics |

1. **ctypes stays** (decision from the status deck): no compiler or build step for users, and
   the Phase 1 benchmark already put Python's cost within budget. `CDLL` releases the GIL
   during every call into the library, so a blocking call never stops other Python threads.
2. **Errors** raise `IcpError` with `status` (`Status`, an `IntEnum` with the C numbers) and the
   library's text; handler errors raise the subclass `RemoteError`. Misuse on the Python side
   (closed object, negative timeout) raises `ValueError`, as Python's own file objects do.
3. **Timeouts are in seconds** (`float`, `None` waits without limit), the Python convention,
   converted to milliseconds for the C interface. C# and C++ keep milliseconds.
4. **Handlers** are `handler(request: bytes) -> bytes | None`; `None` is an empty reply. Any
   exception, including a reply that is not bytes-like, is sent as the error text
   (`str(ex)`, or the exception's type name when the text is empty).
5. **One native entry point, a handler table.** All handlers go through one module-level
   ctypes callback, so no ctypes function object can be collected while the library holds
   it. `user_data` is a key into a table of handlers. A server drops its keys after
   `icp_server_destroy`, except when closed inside one of its own handlers (kept, as in C#).
6. **Safe handles.** A small reference count around each native pointer: `close()` while
   another thread is still in a call destroys the object when that call returns, so the
   library never receives a freed pointer. Objects are also closed when garbage collected.
7. **`call_raw` uses a thread-local slot**, like C#: `icp_call` delivers the result on the
   calling thread, so no per-call callback object or table entry is needed.
8. **Interpreter exit.** An `atexit` handler closes every live server (which waits for running
   handlers) and calls `icp_shutdown` if the default server was used, so no library thread
   calls into Python while the interpreter finalizes. Tested in child processes, including an
   exit while a handler is running.
9. **Linux:** the package loads `libicpservice.so` there (the wheel ships it next to the
   package, like `icpservice.dll` on Windows).
10. **Server closed inside its own handler:** the caller may get that handler's reply or
    `DISCONNECTED`, because the server closes its connections before the handler returns. This
    is the library's behaviour (native test `Rpc.StopFromHandlerIsRefusedDestroyIsDeferred`);
    the C# test now accepts both too, as it was passing only by timing.

47 tests (Windows, Release and Debug DLL), no third-party packages: echo over TCP and a named
pipe; every error status; notify; stop and close inside a handler; use after close; 8 threads
on one client and on the pool; a handler that calls the default server it runs on; handlers
surviving garbage collection and released after close; a 4 MB payload; the golden signature
hash; the library's typed-request checks with hand-written MessagePack; `shutdown` and
interpreter exit in child processes. A rough in-process timing gave about 220–290 µs per call
with client and server in one interpreter (they share the GIL); task 8 measures across
processes.

## Python typed API: decisions from task 4

`python/icpservice/_typed.py`, plus `Server.register`, `Client.call` and `Client.notify`.
Same wire conventions as `icp.hpp` and the C# binding.

```python
import icpservice as icp

# Plain functions: no definition needed
@icp.serve
def Add(a, b):
    return a + b

total = icp.call("tcp://pc-b:5555", "Add", 2, 3)

# Typed method: an annotated stub is the definition (its body never runs)
@icp.method(version=1)
def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

@icp.serve(Measure)
def measure(channel, gain):                 # receives in and in/out values
    return 100 * channel * gain, gain, "mV" # returns result, then in/out and out values

value, gain, unit = Measure.call("tcp://pc-b:5555", 1, 2.0)
```

1. **`msgpack` is a required dependency** (`msgpack>=1.0,<2` in `pyproject.toml`), installed in
   CI before the tests. The byte-level API still works without importing it.
2. **An annotated stub defines a typed method**, the Python counterpart of the C# delegate and
   `icp::Method<...>`: `icp.InOut[T]` and `icp.Out[T]` mark directions, and parameter names
   come from the stub. The golden `Measure` hash matches C++ and C#. `icp.Method(name,
   [(name, type), ...], result, version)` builds the same thing without a stub.
3. **Out values come back as a tuple**, as the development plan says: the result first (if
   not void), then in/out and out values in parameter order; a single value comes back
   plainly, no values as `None`. The handler returns values in the same order and the
   binding checks how many (`'Measure' handler must return 3 values (result, gain, unit)`).
4. **Type mapping as in C++ and C#.** Python's `int` is `i32`; `icp.i64` and `icp.u64` mark
   wider integers, and values are range-checked before sending. `float` is `f64`, `str`,
   `bytes`, `list[T]`, `dict[K, V]`. Dataclasses marked `@icp.struct("Name")` are structs.
   Other types are refused when the method is defined. Typed values are checked when they
   arrive: a wrong argument type becomes an error reply, a wrong reply type an `IcpError`
   with `PROTOCOL`, the same rules as C#. An `int` sent for a `float` is accepted.
5. **Structs travel as an array of their fields in declaration order.** This is the
   cross-language rule left open in task 2: it is what C++ `MSGPACK_DEFINE` and C#
   `[Key(0)]`, `[Key(1)]` produce. When reading, Python also accepts the map form (field
   names as keys), which C# produces for classes without `[Key]` attributes.
6. **Plain functions are not type-checked**; Python has no types to check them against. The
   argument count is checked against the function's signature (default values allowed), with
   the same error text as C++ and C#.
7. **Direct call or decorator.** `icp.serve(name, fn)`, `@icp.serve`, `@icp.serve("Name")` and
   `@icp.serve(Method)`, and the same forms for `Server.register`. The decorated function is
   returned unchanged and stays callable locally.
8. **Timeouts:** keyword `timeout=` in seconds on `icp.call` and `Method.call`,
   `Method.timeout` as the default for a method, `icp.Peer(peer, timeout)` for plain calls
   (the counterpart of `icp::proxy` and `IcpPeer`). `Method.bind(target)` returns a function.
9. **Annotations are evaluated in the stub's module globals** (they may be strings with
   `from __future__ import annotations`), so types used in a stub must be defined at module
   level.

76 Python tests, of which 29 are new: plain functions with common types, decorator forms,
argument and handler errors, notify, typed calls with outs as a tuple, structs, type
mapping, integer ranges, version and signature mismatches, GC with 8 threads. They also
start the C++ sample server and call `Measure`, `MoveTo` (struct result) and `Add` from
Python. With task 2 this covers the C++ server with C# and Python clients; the full
9-pair matrix is task 7 (done: see below).

## Typed proxies: decisions from task 5

A service is a set of typed methods; a proxy is an object whose methods call them. Each
language uses its own way to describe the set. All of them use the typed-method wire layout
and signature, so a C# proxy calls a C++ server, a Python proxy a C# service, and so on.

```csharp
// C#: an interface
public interface IDevice
{
    int Measure(int channel, ref double gain, out string unit);
    MoveResult MoveTo(double target, double speed);
    [IcpMethod("Sum", Version = 2)] int Add(int a, int b);
}
server.Register<IDevice>(new Device());          // or Icp.Serve<IDevice>(...)
IDevice device = Icp.Proxy<IDevice>("tcp://pc-b:5555");
int value = device.Measure(1, ref gain, out string unit);
```

```python
# Python: a class of annotated method stubs
@icp.interface
class Device:
    def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...
    def MoveTo(self, target: float, speed: float) -> MoveResult: ...

icp.serve(Device, MyDevice())                     # or server.register(Device, ...)
device = icp.proxy(Device, "tcp://pc-b:5555")
value, gain, unit = device.Measure(1, 2.0)
```

```cpp
// C++: a struct of bound methods (no runtime reflection)
struct DeviceProxy {
  explicit DeviceProxy(const std::string& peer)
      : Measure(device::Measure.bind(peer)), MoveTo(device::MoveTo.bind(peer)) {}
  icp::Bound<decltype(device::Measure)> Measure;
  icp::Bound<decltype(device::MoveTo)> MoveTo;
};
```

1. **One typed method per interface method.** The wire name is the method name and the
   version 1, unless `[IcpMethod("Name", Version = n)]` (C#) or `@icp.method("Name",
   version=n)` (Python) says otherwise. Two methods with the same wire name are refused
   (C# overloads need distinct names), as are properties and events in C#. Methods of base
   interfaces are included.
2. **Interfaces and single-method definitions are interchangeable.** A server registered from
   an interface answers callers that use `IcpMethod<TDelegate>` or `icp.method`, and the
   other way round: only name, version and signature matter (tested in both bindings).
3. **C#: `DispatchProxy`**, part of .NET, with no code generation at build time. `ref` and
   `out` arguments are written back only after a successful reply. The interface is checked
   once per type (and cached); invalid interfaces raise `ArgumentException` when the proxy or
   service is created. The shared request and reply code moved from `IcpMethod<TDelegate>`
   into an internal `TypedCodec`, used by both.
4. **Python: `icp.proxy` returns an instance of a subclass of the interface class**, so
   `isinstance(device, Device)` holds. As with `Method.call`, in/out and out values come back
   after the result. Implementations may subclass the interface or be any object with the
   methods; a method left unimplemented (still the stub) is refused at registration.
   `@icp.interface` is optional: `icp.proxy` and `icp.serve` describe an undecorated class
   on first use.
5. **C++: `Method::bind(peer)` and `Method::bind(client)`** return an `icp::BoundMethod`,
   callable like the method itself; `icp::Bound<decltype(method)>` names its type. A proxy
   for a service is a struct of these, written by hand for now and by the code generator
   (task 6) from a definition file. Serving a whole C++ service at once also comes with the
   generator; today each method is served with `icp::serve(Method, handler)`.
6. **Proxies are thread-safe** and hold no connection of their own: they use the connection
   pool or the given client.

New tests: C# 9 (69 in total), Python 12 (88), C++ 1 (146 in ctest). They cover calls with
ref, out and struct results, base interfaces, wire names and versions, invalid interfaces,
interface ↔ single-method interoperation, the default server, 8 threads, and C# and Python
proxies calling the C++ sample server.

## Code generator: decisions from task 6

`tools/icpgen.py` reads one TOML definition file per service (in `idl/`, format in
`idl/README.md`) and writes the C++, C# and Python code for it. The sample service is
`idl/device.toml`; the C++ sample, the C# tests and the Python tests now all use code
generated from it.

```
python tools/icpgen.py idl/device.toml --cpp device.icp.hpp --csharp Device.icp.cs --python device_icp.py
```

1. **TOML, read with Python's `tomllib`** (decision confirmed before the task): comments
   allowed, no package to install, and Python 3.11 is already the minimum. A custom syntax
   could later be translated into the same model.
2. **The file uses wire types** (`i32`, `f64`, `string`, `bytes`, `array<T>`, `map<K, V>`,
   struct names), with `in`, `inout` or `out` in front of a parameter type. Each language's
   type follows from the mapping rules of tasks 2 and 4, so the generated code in every
   language produces the same signature hash. The generator does not compute hashes itself:
   the libraries do, and the tests compare them across languages.
3. **Generated per language:**
   - C++ `<name>.icp.hpp`: structs (`MSGPACK_DEFINE`, `ICP_STRUCT_NAME`), one `icp::Method`
     per method, `DeviceProxy` (bound methods, from a peer or a client), and an abstract
     `DeviceService` with `serve(service)` and `register_service(server, service)`. This
     closes the gap left by task 5: a C++ service is now served in one call.
   - C#: records with `[IcpStruct]` and `[Key(n)]`, and the interface `IDevice` with
     `[IcpMethod(name, Version)]` on every method. Struct properties are PascalCase.
   - Python: `@icp.struct` dataclasses and the `@icp.interface` class with one
     `@icp.method(name, version)` stub per method.
4. **Strict names.** A name that is a keyword in C++, C# or Python is refused, so one name
   works everywhere. Names that differ only in case are refused (C# PascalCase would merge
   them), as are duplicate names, unknown keys (typos such as `retruns`), structs that
   contain themselves, and map keys other than strings, booleans and integers. Errors name
   the file, the method or struct and the parameter.
5. **Deterministic output**, written only when it changes, so builds do not redo work and
   generated files can be committed. `--check` exits 1 when a file is out of date (for CI of
   committed output).
6. **Build integration.** CMake: `icp_generate_cpp(<target> idl/device.toml)` (in
   `cmake/IcpGenerate.cmake`) generates the header at build time, once per definition file
   however many targets use it. Python 3.11 is now found at the top of the build, and the
   samples are skipped with a warning without it. .NET: the test project runs the generator
   in an MSBuild step before compiling (`IcpPython` selects the Python command), which is how
   an application can do it too; a NuGet build task can come with the packages (Phase 4).
7. **Sample moved to the definition file.** `samples/cpp/measure/device_api.hpp` is gone;
   `measure_server` implements `device::DeviceService` and serves it with
   `device::serve(dev)`, and `measure_client` also calls through `device::DeviceProxy`.

New tests: `tools.icpgen` in ctest (13: parsing, 23 error cases, C++/C#/Python output and
type mapping, determinism, the command line and `--check`, and the generated Python module
against the library); one C# test calls the C++ service through the generated C# interface,
where both sides come from `idl/device.toml`. ctest: 147 tests, all passing in Release and
Debug.

## Language matrix: decisions from task 7

Every sample server is called by every sample client, in separate processes: the Phase 2
exit criterion (M2). The three samples implement the same service, generated from
`idl/device.toml`, and make the same checks: a plain call (`Add`), `Measure` with in/out and
out parameters, `MoveTo` with a struct result, an exception in the server arriving as a
remote error with its text, and a call through a peer with a timeout.

| | C++ client | C# client | Python client |
|---|---|---|---|
| **C++ server** | `interop.cpp.cpp` | `interop.cpp.dotnet` | `interop.cpp.python` |
| **C# server** | `interop.dotnet.cpp` | `interop.dotnet.dotnet` | `interop.dotnet.python` |
| **Python server** | `interop.python.cpp` | `interop.python.dotnet` | `interop.python.python` |

1. **Samples are the test.** Instead of test-only programs, the matrix runs the samples
   users read: `samples/cpp/measure` (`measure_server`, `measure_client`),
   `samples/dotnet/measure` (one program, `MeasureSample server|client`) and
   `samples/python/measure/measure.py server|client`. All servers print
   `listening on <endpoint>` and stop when their input closes; all clients exit 0 only if
   every check passed.
2. **One runner for all pairs.** `samples/run_pair.py` (replaces
   `samples/cpp/measure/run_demo.py`) starts the server on a free port, passes the actual
   endpoint to the client and returns the client's exit code; a server that does not start
   or does not stop fails the test.
3. **Both transports.** On Windows each pair also runs over a named pipe
   (`interop.<server>.<client>.pipe`, 18 tests); on Linux TCP only, until the Unix domain
   socket transport of Phase 6. `sample.cpp.measure` and `sample.cpp.measure.pipe` became
   `interop.cpp.cpp` and `interop.cpp.cpp.pipe`.
4. **Generated code in the samples.** The C# sample generates its interface at build time
   through `tools/IcpGenerate.targets`, now shared with the test project (an `IcpDefinition`
   item per definition file). The Python sample's `device_icp.py` is committed, as a project
   without a build step would do; ctest `tools.icpgen.samples` fails when it no longer
   matches `idl/device.toml` (`icpgen --check`).
5. **Build of the C# sample.** A ctest fixture (`dotnet.sample.build`) builds it in the
   configuration under test, as `dotnet.binding` does; the pairs with a C# side require it.
6. **Sanitizer run.** The ASan/UBSan preset already left out the Python and .NET tests (their
   runtimes cannot load an instrumented library); it now also leaves out `tools.*` and every
   pair with a Python or C# side, so `interop.cpp.cpp` still runs there. This also fixes
   task 6, whose `tools.icpgen` loads the library from Python and was not excluded.

The in-process cross-language tests of tasks 2 to 6 (`CppInteropTests`, `test_cpp_interop`)
stay: they check details (every error status, argument checks) that the samples do not.
ctest: 165 tests, all passing in Release and Debug on Windows.

## Samples and M2 demo: decisions from task 8

1. **One guide for the three samples.** `samples/README.md` describes the service, the
   programs in each language and how to run any server with any client by hand. A single
   guide fits better than three, because the samples are interchangeable by design.
2. **`samples/demo.py`** builds the C# sample, runs all nine pairs (and the nine named-pipe
   pairs with `--transport both`) through `run_pair.run`, and prints a result table. With
   `--bench N` it also prints a p50/p99 table of the typed `Measure` call. Languages whose
   sample is missing are left out with a message. It is the M2 demo.
3. **`--bench N` in every sample client** times N generated typed calls after the checks.
   The ctest pairs pass `--bench 50`, so the timing code runs in every language on every
   build.
4. **M2 report** in [`Phase2_M2_Report.md`](Phase2_M2_Report.md): criteria, matrix, tests,
   latency and open points. The latency of the day is reported with a same-day Phase 1
   baseline, because the PC was about twice as slow as on 13 December; the speed budget
   stays to be confirmed on a quiet machine.
