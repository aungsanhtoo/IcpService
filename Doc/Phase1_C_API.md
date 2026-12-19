# Phase 1: C interface design (task 1, for review)

The header is [`native/include/icpservice.h`](../native/include/icpservice.h). It follows the
Analysis Report: Section 7 (handle API), 21.5 (one-line calls), 22.3 (typed methods) and 5.1
(wire protocol). Reviewing the header is part of milestone M1.

## What is in the header

| Group | Functions | Level | Implemented in |
|---|---|---|---|
| Basics | `icp_version`, `icp_last_error`, `icp_set_logger`, `icp_buffer_free` | 1 | Phase 1 |
| Server | `icp_server_create`, `_register`, `_start`, `_endpoint`, `_stop`, `_destroy`, `icp_reply_set`, `icp_reply_error` | 2 | Phase 1 |
| Client | `icp_client_connect`, `_call`, `_notify`, `_destroy` | 2 | Phase 1 |
| One-line | `icp_call`, `icp_serve`, `icp_listen`, `icp_listen_endpoint`, `icp_shutdown` | 3 | Phase 1 |
| One-line | `icp_configure` (peer names from a file) | 3 | Phase 5 |
| Typed | `icp_method_signature`, `icp_server_register_typed`, `icp_serve_typed` | 2/3 | Phase 1 (end) to Phase 2 |
| Async | `icp_client_call_async`, `icp_call_async`, `icp_reply_defer` (appended, see Doc/Phase3_Robustness.md) | 2/3 | Phase 3 |
| Connections | `icp_set_heartbeat` (appended, see Doc/Phase3_Robustness.md) | 2/3 | Phase 3 |
| Call chaining | `icp_context_get`, `icp_context_set`, `icp_context_free`, `icp_context_info` (appended, see Doc/Phase3_Robustness.md) | 2/3 | Phase 3 |
| Cancellation | `icp_context_create`, `icp_context_cancel`, `icp_context_cancelled`, `icp_context_on_cancel`; status `ICP_ERR_CANCELLED` (appended, see Doc/Phase3_Robustness.md) | 2/3 | Phase 3 |

Not in the header yet, added later by appending: `icp_describe` (Phase 5, with discovery; see the Phase 2 input below), remote references and cancellation
(Phase 3), security options (Phase 5).

## Decisions that differ from or add to the report draft

1. **`icp_call` is blocking, with the result delivered by callback.** The report (21.5) says the
   result is valid only during the callback, but not on which thread it runs. Here it runs on the
   calling thread before `icp_call` returns. That keeps the bindings simple: no thread hop, no
   lifetime problem for `user_data`. An asynchronous variant follows in Phase 3.
2. **`peer` may be an endpoint.** `icp_call("tcp://127.0.0.1:5555", ...)` works without a
   configuration file, so Phase 1 to 4 need no `icp_configure`. Peer names come with Phase 5.
3. **New `icp_listen(endpoint, worker_threads)`.** The report has `icp_serve` for the default
   server but no way to say where it listens. `icp_listen` starts it; methods served later are
   added while it runs.
4. **New `icp_server_endpoint`.** Returns the actual endpoint, so tests and samples can bind to
   port 0 and let the system choose a free port. This avoids port clashes in CI.
5. **New status `ICP_ERR_STATE`** for calls in the wrong state (register on a stopped default
   server, call after `icp_shutdown`, `icp_configure` before Phase 5). The report's codes keep
   their numbers.
6. **`icp_set_logger` gets `min_level`**, so the DLL can skip formatting messages nobody reads.
7. **New `icp_method_signature`.** Every binding needs the same signature hash (Section 22.4);
   computing it in the DLL means one implementation instead of three.
8. **`icp_serve_typed`** is the typed form of `icp_serve`, for the default server.
9. **Handler return value.** `ICP_OK` after `icp_reply_set` or `icp_reply_error`; any other value
   without a reply sends a generic error. The report did not define this.
10. **Explicit enum values** for `icp_type`, `icp_param_dir`, `icp_pass_mode` and `icp_log_level`,
    because C# and Python copy them as numbers.

## Rules the bindings rely on

- Buffers passed in are copied before the function returns. Buffers from `icp_client_call` are
  freed with `icp_buffer_free`; `icp_call` needs no freeing at all.
- `req` in a handler and `data` in a result callback are valid only during the callback.
- Handlers run on DLL worker threads. A handler that makes a blocking call back into the same
  process with only one worker thread deadlocks; the default is 2 workers.
- `user_data` must stay valid until the server is destroyed (handlers) or the call returns
  (`icp_call`).
- No exception leaves a function: every export catches all exceptions and returns
  `ICP_ERR_INTERNAL` with the text in `icp_last_error`.

## Open points for the reviewer

1. Default worker threads: 2 (report Section 9.1 says 2–4).
2. Should `icp_client_call` keep its buffer-returning form, or should it also deliver by callback
   like `icp_call`? Keeping both costs little; removing one is easier before v1.0 than after.
3. Maximum frame size: fixed at 64 MB in Phase 1, configurable later.

### Input from Phase 2 for the review (17 December 2026)

The C# and Python bindings, the typed proxies and the code generator were built on the header
unchanged: all 25 functions are used as they are, and no function had to be added. What the
bindings showed about the open points and the header:

1. **Worker threads (point 1).** The default of 2 was enough for every test and sample in all
   three languages, including handlers that call back into the same process. No change
   proposed.
2. **Two call forms (point 2).** Both are used. The `Client` classes in C# and Python use the
   buffer-returning `icp_client_call` (one copy into a managed array, then `icp_buffer_free`), and the
   one-line calls use the callback form `icp_call`. Proposal: keep both.
3. **Frame size (point 3).** No binding needed more than 64 MB. No change proposed before
   Phase 3.
4. **New: where `pipe://` is refused off Windows.** `icp_server_create` accepts a `pipe://`
   endpoint on Linux, and `icp_server_start` then fails with `ICP_ERR_INVALID_ARG`. The C# and
   Python tests first expected the error from create (see Phase 2 M2 report). Refusing it in
   create would report the error earlier; it becomes moot in Phase 6 (Unix domain sockets).
   **Applied (fix/open-issues):** `icp_server_create` now refuses `pipe://` off Windows, as
   `icp_listen` and `icp_client_connect` already did; the header comment says so, and the
   native, C# and Python tests check it.
5. **New: `icp_describe` (planned for Phase 2) was not needed.** The bindings and the
   generator take method descriptions from code or from `idl/` files, so nothing asks a server
   for its methods. **Applied:** moved to Phase 5, where discovery can use it; dropped then if
   discovery does without it.
6. **New: destroying a server inside its own handler.** It works (destruction is deferred),
   but the reply of that call may be lost (`ICP_ERR_DISCONNECTED`). Both bindings document
   this. **Applied:** the comment on `icp_server_destroy` now says so.

Points 1 to 3 need no change. With points 4 to 6 applied, nothing in the header is waiting
for a decision; what remains is the review itself.

### Header review findings (17 December 2026)

A review of `icpservice.h` against the implementation and both bindings, looking for what
cannot change after v1.0 (from then on functions are only appended).

1. **The signature hash covered only the top level of a type.** `array<array<f64>>` hashed as
   "array<array>", an array of structs lost the struct name, and a map lost its key and value
   types. A caller and a server that disagreed on such a type were not rejected as a signature
   mismatch; the call failed later while decoding, or not at all when the values happened to
   decode (`i32` elements read as `i64`). Changing the hash after v1.0 would break every deployed
   caller. **Fixed:** the whole type is hashed, e.g. `map<string,array<i64>>` or
   `array<struct:MoveResult>`. Scalars, structs and arrays of scalars hash as before, so the
   `Measure` golden value is unchanged; a new golden value for nested types
   (`0xc001b71998440f86`) is checked in the native, C++ wrapper, C# and Python tests.
2. **`icp_param_desc` could not grow after v1.0,** and its single `elem_type` could not
   describe nested types. **Fixed:** `elem_type` is replaced by `type_text`, the full wire
   type, required for arrays and maps and checked against `type` and `type_name` when given.
   The DLL parses it, ignores spaces and hashes the canonical form; map keys must be `bool`,
   `i32`, `i64`, `u64` or `string`, and nesting is limited to 16 levels. `icp_method_desc.struct_size`
   now identifies the layout of both structs, so a later DLL can read older layouts.
   Typed methods in the bindings now need element types: a bare `list` or `dict` in Python is
   refused, as are map keys of other types in all three languages (plain calls are unchanged).
3. **Enum-typed struct fields** had a compiler-dependent size. **Fixed:** they are `int32_t`;
   the enums stay as named constants. The layout is the same on MSVC, GCC and Clang, but the
   structs grew by the new pointer: `icp_param_desc` is 48 bytes and `icp_method_desc` 88 on x64.
4. **`timeout_ms` of 0 was not documented.** **Fixed:** the header says that 0 does not wait,
   so a call fails with `ICP_ERR_TIMEOUT` unless it can complete at once.

Not changed: status codes, error text per thread, buffer ownership, threading rules, the
server, client and one-line functions, shutdown. A numeric version function can be appended
later. With these fixes nothing in the header is waiting for a decision.

### Sign-off

| Reviewer | Date | Result |
|---|---|---|
| aungsanhtoo (project owner) | 19 December 2026 | **Approved** for v1.0-rc: `icpservice.h` with 41 functions (25 from Phases 1–2, 16 appended in Phase 3) and the deadline rule (`ICP_ERR_TIMEOUT`, `eb2573a`). Frozen as 1.0.0-rc.1: from now on functions are only appended, and no signature or documented behaviour changes |

## Wire protocol version 1: decisions from task 2

Implemented in `native/src/protocol/frame.hpp` and `.cpp`, tested in `tests/native/test_frame.cpp`
(golden bytes, round trips, every rejection rule, random input).

1. **Magic is the byte sequence `I C P 1`.** The report writes it as the integer `0x49435031`
   and also says integers are little-endian, which would put `1 P C I` on the wire. The readable
   order is used, so the magic shows as `ICP1` in a hex dump.
2. **Handshake.** After connecting, the client sends a Handshake frame (type 6) with the
   MessagePack map `{ "v": 1, "token": "...", "name": "..." }`. The server answers with a Handshake
   frame `{ "v": 1 }`, or an Error frame and closes. Wrong token gives `ICP_ERR_AUTH`. The token
   travels in clear text until TLS arrives in Phase 5.
3. **Error frames** carry `{ "code": <icp_status>, "msg": "..." }`, so the caller gets both the
   status and the text. An Error frame with request id 0 is a connection-level error, for example
   a failed handshake.
4. **Request ids.** A request needs a non-zero id unless it has the no-reply flag; responses need
   the id of their request; events and heartbeats use 0.
5. **Flags.** Compression (bit 0) is reserved and rejected in version 1. No-reply (bit 1) and the
   context block (bit 2) are only valid on requests. Unknown bits are rejected, so a later
   feature needs a new protocol version or a handshake agreement.
6. **Method names** are required on requests and events, forbidden on other types, at most
   1024 bytes and free of NUL characters.
7. **Context block.** Only the fields that are set are sent; `hop` is always present. Unknown keys
   are ignored, so later versions can add fields.
8. **Hostile input.** The protocol's own MessagePack maps (context, handshake, error) are decoded
   with limits (64 entries, 64 KB strings, depth 4), so a peer cannot make the DLL allocate huge
   amounts of memory. The application payload is not decoded by the DLL at all.

## TCP transport: decisions from task 3

Implemented in `native/src/transport/` (endpoint, io_runtime, session, server, client), tested in
`tests/native/test_transport.cpp`.

1. **Threads.** One process-wide Asio runtime with 2 I/O threads, shared by every server and
   client and reference counted. It stops when the last user releases it, never while the DLL is
   unloading, because joining threads then deadlocks on Windows. If the last user is released on
   an I/O thread, a helper thread does the teardown.
2. **One strand per connection.** Reads, writes and close of a connection never run at the same
   time. `send` and `close` can be called from any thread.
3. **Handshake enforced.** A connection that sends anything other than a valid handshake first, or
   nothing within 5 seconds, gets an Error frame and is closed. The token comparison takes the same
   time wherever the tokens differ.
4. **Clean close.** Sockets are shut down before closing. On Windows, closing a socket with a read
   still pending sends a reset, which the peer would see as an error instead of a normal close.
5. **Port safety on Windows.** The listening socket uses `SO_EXCLUSIVEADDRUSE`, so another process
   cannot bind the same port and take over connections.
6. **No Nagle delay.** `TCP_NODELAY` on every connection; small requests are sent at once.
7. **Timeouts.** A call that times out is forgotten; a late reply is dropped. The connection stays
   usable. Connecting to a closed port on Windows takes about 2 seconds before it is reported as
   refused (Windows retries the connection).
8. **Measured:** 64-byte echo over loopback, Release, about 80 us p50 and 190 us p99 (target
   150 us p50). This is the transport alone; dispatch to handlers (task 4) adds to it.


## Dispatch and typed methods: decisions from task 4

Implemented in `native/src/rpc/` (signature, msgpack_scan, worker_pool, server) and in the
server, reply and client functions of `c_api.cpp`. Tested in `tests/native/test_signature.cpp`
and `tests/native/test_rpc.cpp`, through the DLL.

1. **Handlers run on a worker pool**, 2 threads by default (`worker_threads` 0), at most 256.
   The method is looked up on the I/O thread; an unknown method is answered at once with
   `ICP_ERR_NOT_FOUND`, even while every worker is busy.
2. **Handler results.** A reply set with `icp_reply_set` or `icp_reply_error` is sent whatever
   the handler returns. `ICP_OK` without a reply sends an empty result (a void method); any other
   status without a reply sends `ICP_ERR_REMOTE` with the status in the text. A reply can be set
   once; a second `icp_reply_set` or `icp_reply_error` returns `ICP_ERR_STATE`. A reply above the
   maximum payload is refused at `icp_reply_set`, inside the handler.
3. **Stop.** `icp_server_stop` stops accepting, closes connections, drops requests still waiting
   for a worker (their callers get `ICP_ERR_DISCONNECTED`) and waits for running handlers.
   A stopped server cannot be started again. Inside one of its own handlers, stop returns
   `ICP_ERR_STATE`, because it would wait for itself; `icp_server_destroy` there is allowed and
   completes on a helper thread after the handler returns.
4. **A failed start can be retried**, for example when the port was still in use.
5. **Signature hash: FNV-1a 64 over a canonical text**, for example
   `Measure@1(in i32,inout f64,out string)->i32` gives `0x32ca1932fce7092f`. The text format is
   described in `native/src/rpc/signature.hpp`, so another implementation can reproduce it; the
   bindings call `icp_method_signature` instead. Not part of the hash: parameter names (renaming
   is harmless) and optional parameters, so adding an optional parameter at the end keeps old
   callers working. Optional parameters must be `in` and come last.
6. **Typed request check.** Before the handler runs, the DLL checks that the request is the map
   `{ "sig", "a" }`, that the hash matches and that the argument count is between the required and
   the total number of `in` and `in/out` parameters. Failures return `ICP_ERR_PROTOCOL` with a
   clear text ("signature mismatch for 'Measure' version 1 ... caller 0x..., server 0x...").
   The check walks the MessagePack bytes without decoding them: no memory is allocated, whatever
   the payload claims. Unknown keys are skipped.
7. **Copy-in, copy-out on the wire.** The handler reads `a` and replies `{ "r": result, "o": [out
   and in/out values] }`. Writing the values back into the caller's variables is the job of the
   C++ wrapper (task 6) and the bindings.
8. **Only passing by value in Phase 1.** `icp_method_signature` accepts every passing mode, but
   `icp_server_register_typed` refuses the others until their phases.
9. **One name, one method.** Typed and untyped methods share the registry; two versions of one
   method under the same name are not possible yet.
10. **Measured:** 64-byte echo through the C API with dispatch to a worker, Release: about 91–94 us
    p50 and 210–320 us p99, against about 90–119 us p50 for the transport alone in the same runs.
    Handing off to a worker costs only a few microseconds.

Requests waiting for a worker are limited since task 8 (see below).

## One-line calls and connection pool: decisions from task 5

Implemented in `native/src/rpc/connection_pool.*` and the one-line functions of `c_api.cpp`.
Tested in `tests/native/test_pool.cpp`, `test_oneline.cpp` and, in a separate program because it
is once per process, `test_shutdown.cpp`.

1. **New `icp_listen_endpoint()`**, the default server's counterpart of `icp_server_endpoint`:
   it returns the actual endpoint after `icp_listen("tcp://127.0.0.1:0", ...)`. The interface now
   exports 25 functions.
2. **One connection per peer**, opened by the first `icp_call` and kept. Each peer has its own
   lock: a slow connect to one peer does not delay calls to others, and threads that call a new
   peer at the same moment open one connection between them, not one each.
3. **No automatic retry.** A call whose connection drops returns `ICP_ERR_DISCONNECTED`, because
   the request may already have run on the server; repeating it could, for example, start a
   measurement twice. A connection found closed *before* sending is replaced silently, so the next
   call works. Retrying a failed call is the application's decision.
4. **One timeout** covers connecting and the call together.
5. **Peer names** (`"pc-b"`) return `ICP_ERR_NOT_FOUND` with a hint until `icp_configure`
   arrives in Phase 5; endpoints (`"tcp://pc-b:5555"`) work now.
6. **No auth token for one-line calls before Phase 5.** `icp_listen` has no token parameter and
   pool connections send none; tokens per peer come from the configuration file. Until then the
   default server should listen on 127.0.0.1; servers for other PCs use `icp_server_create` with
   a token.
7. **Default server.** `icp_serve` before `icp_listen` keeps the methods until listen;
   `icp_serve` afterwards serves at once. `icp_listen` works once per process; a failed listen
   (port in use) may be retried.
8. **`icp_shutdown` does not run at process exit.** The report draft said it would, but the only
   way is a destructor or `atexit` handler, which on Windows runs while the DLL unloads, when
   stopping and joining threads deadlocks. At process exit the system ends the threads, which is
   safe. The process-wide state is deliberately never freed. Before unloading the DLL with
   `FreeLibrary`, call `icp_shutdown`. Called from a handler of the default server, the stop
   completes on a helper thread. Servers and clients created with the handle functions are not
   affected.
9. **Measured:** `icp_call` with a 64-byte echo, Release, about 125–160 us p50 in the same runs
   where the bare transport measured 107–171 us: the machine was busier than during task 3, and
   the pool adds no measurable cost. The proper measurement is task 8 with the M0 harness.

Open points: idle connections are never closed (fine for a few peers; an idle timeout can come
with Phase 5), and the pool has no limit on the number of peers.

## C++ wrapper: decisions from task 6

`native/include/icp.hpp`, header-only, over the C interface only: the application may use another
compiler than the DLL. Tested in `tests/native/test_wrapper.cpp`, a separate program that uses only
the public headers and the DLL. Sample: `samples/cpp/measure` (run by ctest as `sample.cpp.measure`).

1. **Two calling conventions.**
   - *Plain functions* (`icp::call<int>(peer, "Add", 2, 3)`, `icp::serve("Add", [](int a, int b) {...})`):
     the request is a MessagePack array of the arguments, the reply one value. No shared
     definition is needed; this matches the report's Python example `msgpack.packb([2, 3])`.
   - *Typed methods* (`icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)>`): the
     report 22.4 layout `{ sig, a }` / `{ r, o }`, with the signature checked by the DLL.
2. **Directions in the C++ type.** `icp::InOut<T>` and `icp::Out<T>` mark the parameters. The caller
   passes variables (`Measure.call(peer, 1, gain, unit)`), the handler receives `T&`; a handler with
   the wrong parameter types does not compile. The descriptor and the signature hash are built from
   the C++ types and give the same hash as a hand-written descriptor (checked against the golden
   value of task 4).
3. **Copy-out only on success.** The reply is decoded completely before any argument is written:
   a failed or malformed reply changes no caller variable.
4. **Type mapping.** `bool`; signed integers up to 32 bits and unsigned up to 16 → `i32`; `int64_t`
   and `uint32_t` → `i64`; `uint64_t` → `u64`; `float`, `double` → `f64`; `std::string`;
   `std::vector<uint8_t>` and `std::vector<char>` → `bytes`; other `std::vector` → `array`;
   `std::map`, `std::unordered_map` → `map`; anything else is a struct and needs
   `ICP_STRUCT_NAME(Type, "Name")`, because the name is part of the signature and must be the same
   in every language (compiler type names differ between compilers).
5. **Errors.** A handler that throws sends its `what()`; the caller gets `icp::remote_error`. Every
   other failure is `icp::error` with `status()` (timeout, not found, protocol, ...). Wrong argument
   count or types for a plain function are reported by the server as a remote error naming the
   argument.
6. **Lifetimes.** `icp::Server` and `icp::Client` are move-only and release their handles in the
   destructor; a server waits for running handlers before its handler objects are freed. Never
   destroy an `icp::Server` from one of its own handlers. Handlers given to `icp::serve` live as long
   as the process, like the default server.
7. **msgpack-cxx is a dependency of `icp.hpp`** (header-only; the `icpservice` CMake target brings
   it along).
8. **Measured:** typed `Measure` call through `icp.hpp`, Release, about 100 us p50 and 190 us p99,
   against 84–97 us p50 for a raw 64-byte `icp_call` in the same runs: packing and unpacking cost
   about 5–15 us.

Not yet in the wrapper: optional parameters (the C interface supports them), asynchronous calls
(Phase 3) and proxies generated from a definition file (Phase 2).

## Named pipes: decisions from task 7

`native/src/transport/pipe.*` (Windows only), used by the same server, client and session code as
TCP: handshake, token, framing and every function above work unchanged with `pipe://Name`
(`\.\pipe\Name`). Tested in `tests/native/test_pipe.cpp`, `Rpc.NamedPipeThroughTheCApi`, and the
sample run over a pipe (`sample.cpp.measure.pipe`).

1. **Only the same user.** The pipe's DACL grants access to the user running the server and to
   SYSTEM, nothing else (checked by a test that reads the DACL back). Other users get
   `ICP_ERR_AUTH` ("access denied") before any byte is exchanged. A service running as another
   account will need a configurable DACL (Phase 5, security).
2. **This PC only.** `PIPE_REJECT_REMOTE_CLIENTS`: pipe access over the network (SMB) is refused.
3. **No squatting.** The first instance is created with `FILE_FLAG_FIRST_PIPE_INSTANCE`: if another
   process already owns the name, `icp_server_start` fails with "the name is already in use"
   instead of sharing it. The server then always keeps one instance waiting, so the name never
   disappears while it runs.
4. **No impersonation.** Clients open the pipe with `SECURITY_IDENTIFICATION`: a server can
   identify a client but cannot act with its rights.
5. **Still a token.** The handshake with the auth token runs over pipes as over TCP. Open point
   for Phase 5: a client does not check who runs the server, so a process of the same user that
   creates the name before the real server could receive the client's token.
6. **Busy and missing pipes.** When every instance is in use, the client waits for one within its
   timeout. A missing pipe is reported at once (`ICP_ERR_DISCONNECTED`), unlike a refused TCP port
   on Windows (about 2 s).
7. **Peer names** of pipe sessions include the client's process id, for logs:
   `pipe://Name (pid 1234)`.
8. **Linux:** `pipe://` returns `ICP_ERR_INVALID_ARG` there, with "named pipes are only
   available on Windows". Unix domain sockets come with the public release (Phase 6, report
   Section 17.7); see task 9.
9. **Measured:** 64-byte echo, Release, about 73–76 us p50 over a pipe against 97–117 us over TCP
   loopback in the same runs (one outlier run of 176 us).

## Benchmark and overload: decisions from task 8

1. **Harness:** `bench/` runs the M0 test case (typed `Measure`) as a 3 × 3 C++/C#/Python
   matrix over TCP and named pipes, plus a throughput run. C# and Python use the C interface
   directly until their bindings exist (Phase 2). Results and findings: `bench/RESULTS.md`.
2. **Measured (Release, same load as Ice, eCAL and gRPC):** C++ ↔ C++ p50 about 115 µs over
   TCP and 90 µs over a pipe; Ice 70–80, eCAL 162, gRPC 301. The Phase 1 target (≤ 150 µs) is
   met. Most of the gap to Ice is in the TCP transport itself.
3. **Queue limit:** a server holds at most `max_queued` requests (10,000) and `max_queued_bytes`
   of payload (256 MB) waiting for a worker. A request that would exceed either limit gets the
   new status `ICP_ERR_BUSY` (9) at once; a one-way request is dropped and counted. Running
   requests do not count, only waiting ones.
4. **Why reject instead of slowing the reader:** pausing reads on a busy connection would also
   hold back replies the client is waiting for on other threads, and a slow handler would stall
   every caller on that connection. A fast, explicit "busy" lets the caller decide (retry,
   back off, give up). `icp_call` does not retry by itself, as for other errors.
5. **Limits are not configurable through the C interface yet.** The defaults are far above
   what the benchmark reaches (at most 8 waiting requests); an option comes when a user needs
   one.

## Linux build and CI: decisions from task 9

1. **CI:** besides `windows-x64`, a `linux-x64` job on Ubuntu 24.04 (GCC 13) runs two presets:
   `linux-release` (all tests: native, samples, Python and C#) and `linux-asan` (native tests
   and samples under AddressSanitizer and UndefinedBehaviorSanitizer, leak checks on). The
   binding tests are left out of the sanitizer run: the sanitizer runtime cannot be loaded
   into Python or .NET after they start.
2. **Presets:** `linux-x64` uses Ninja Multi-Config, so output lands in
   `build-linux/bin/<Config>` as on Windows; `linux-debug`, `linux-release`, `linux-asan` build
   and test. `ICP_SANITIZE` (for example `address,undefined` or `thread`) works with any
   GCC/Clang build.
3. **Exported symbols:** everything is compiled with hidden visibility, so `libicpservice.so`
   exports only the `ICP_API` functions, like the DLL. Without this, the core linked statically
   into the tests would also be exported from the library, and ELF symbol interposition would
   make the library use the test program's copies of its own globals. The library is linked
   with `--no-undefined`, so a missing symbol fails the build, not the first load.
4. **Warnings:** `icp_warnings()` sets `/W4` (MSVC) or `-Wall -Wextra -Wpedantic` (GCC/Clang)
   on our own targets. Both builds are free of warnings.
5. **Pipes:** stay Windows only in Phase 1 (decision above, task 7 item 8). A Linux test
   checks that `pipe://` is refused with a clear message on the server and client paths.
6. **Found by the sanitizers:** validation of method descriptions read the `icp_type`,
   `icp_param_dir` and `icp_pass_mode` fields as C++ enums before checking them; an
   out-of-range value from C, C# or Python is undefined behaviour there. They are now read as
   their stored `int`. A ThreadSanitizer run (`-DICP_SANITIZE=thread`) of all native tests
   reported no data races; it is not in CI, because GCC 13's TSan needs address-space
   randomization turned down on newer kernels.
7. **Measured on Linux:** the latency numbers above are from Windows. On Linux the tests pass,
   but WSL timings are not representative; Linux benchmarks come with the Phase 6 work.
