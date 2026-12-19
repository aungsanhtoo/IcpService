# Phase 3: robustness (decisions per task)

Goal (development plan, weeks 9–13): asynchronous calls and handlers, timeouts, heartbeat,
reconnect, remote object references with leases, and call chaining (deadline, cancellation,
trace). Exit criterion M3: the API is frozen as v1.0-rc, with p99 latency measured.

Planned tasks: 1 asynchronous calls · 2 asynchronous handlers · 3 heartbeat and reconnect ·
4 call chaining · 5 cancellation · 6 remote references with leases · 7 tests and demo ·
8 M3 (API freeze, report).

## Asynchronous calls: decisions from task 1

Two functions are appended to `icpservice.h` (27 in all); nothing else in the header changes.

```c
int icp_client_call_async(icp_client* client, const char* method,
                          const uint8_t* req, size_t req_len, int timeout_ms,
                          icp_result_cb on_result, void* user_data);
int icp_call_async(const char* peer, const char* method,
                   const uint8_t* req, size_t req_len, int timeout_ms,
                   icp_result_cb on_result, void* user_data);
```

1. **One callback, exactly once.** If the function returns `ICP_OK`, `on_result` runs exactly
   once: with the reply, with `ICP_ERR_TIMEOUT` after `timeout_ms`, or with
   `ICP_ERR_DISCONNECTED` when the connection drops or the client is destroyed (possibly after
   `icp_client_destroy` returned). If it returns an error, `on_result` never runs. This is the
   rule the bindings rely on to free what they pinned for the call. `on_result` is required:
   a call without a result is `icp_client_notify`.
2. **Results run on DLL callback threads.** A small pool of 4 threads, created on the first
   asynchronous call. Never the calling thread (so a binding never sees its callback before
   the start function returns), and never an I/O thread: a callback may call `icp_*`
   functions, blocking ones included, without stopping the reading of replies. A long
   callback delays the results of other asynchronous calls only. The error text is in
   `icp_last_error()` inside the callback, as for `icp_call`; the callback type is the
   existing `icp_result_cb`.
3. **Timeouts use a timer per call** on the I/O threads (an Asio timer on its own strand,
   started before the request is sent, so a reply can always cancel it). A reply after the
   timeout is dropped, as for blocking calls. A negative `timeout_ms` waits without limit.
4. **One-line calls never block the caller.** With an open pool connection, `icp_call_async`
   sends at once. Otherwise it connects on a callback thread and then calls with the time
   left; connect errors reach the callback. Peer-name and argument errors are returned at
   once.
5. **Shutdown.** `icp_shutdown` closes the pool (running pool calls complete with
   `ICP_ERR_DISCONNECTED`), then lets the callback threads deliver every result still queued
   before it returns. Asynchronous calls after it fail with `ICP_ERR_STATE`. It must not be
   called from a result callback (it cannot wait for itself; the threads then keep running).
6. **Cancellation is not part of task 1.** A started call cannot be cancelled yet; it ends
   with its result or its timeout. Task 5 adds cancellation, forwarded along call chains.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Result type | `std::future<T>` | `Task<T>` | `concurrent.futures.Future`; `await` with `acall` |
| One-line | `icp::call_async<R>(peer, m, args...)`, `call_raw_async` | `Icp.CallAsync<T>`, `Icp.CallRawAsync` | `icp.call_async`, `icp.acall`, `icp.call_raw_async` |
| Peer | `Proxy::call_async<R>` | `IcpPeer.CallAsync<T>` | `Peer.call_async`, `Peer.acall` |
| Level 2 client | `Client::call_async<R>`, `call_raw_async` | `IcpClient.CallAsync<T>`, `CallRawAsync` | `Client.call_async`, `call_raw_async` |
| Typed method | `Method::call_async(target, in and in/out values...)`, `BoundMethod::async` | interface methods returning `Task`/`Task<T>` | `Method.call_async`, `Method.acall`; `async def` interface stubs |

7. **Errors come from the future or task**, never from the start call, so error handling is
   in one place: also an argument error found by the DLL (unknown peer name) or a request that
   cannot be packed. Python raises argument-count errors of typed methods at once (`TypeError`),
   as for synchronous calls.
8. **Typed results without references.** A caller's variables cannot be written after an
   asynchronous call returns, so typed asynchronous calls take only the in and in/out values
   and return the result together with the in/out and out values:
   - C++: `Method<int(int, InOut<double>, Out<std::string>)>::call_async(peer, 1, 2.0)` gives
     `std::future<std::tuple<int, double, std::string>>`; a method without in/out and out
     parameters gives `std::future<R>` (`async_result`).
   - Python: the same tuple as the synchronous `Method.call`.
   - C#: an interface method returning `Task<T>` has the signature of the synchronous method
     returning `T`, so `Task<int> AddAsync(int a, int b)` with `[IcpMethod("Sum")]` calls a
     server that serves `int Add(int a, int b)`. `ref` and `out` parameters are refused for
     `Task` methods (C# cannot write them after an `await`); return a tuple or a struct.
     `IcpMethod<TDelegate>` stays synchronous.
9. **Continuations do not run on DLL threads.** C# completes the task with
   `RunContinuationsAsynchronously`, so awaiting code resumes on the thread pool. Python sets
   the future on the callback thread: `add_done_callback` functions run there and should be
   short; `asyncio.wrap_future` moves the result to the event loop.
10. **Serving asynchronous methods is task 2** (done, see below). In task 1 they could be
    used by proxies only.

### Tests

- Native (`tests/native/test_async.cpp`, 9 tests): 200 concurrent calls on one client, return
  before the reply, timeout with the late reply dropped, remote error text in the callback,
  destroy completes pending calls exactly once, argument errors without callback, one-line
  calls that connect on first use, connect failure in the callback, a blocking call made from
  a callback. `test_shutdown.cpp`: shutdown completes a running pool call, then refuses new
  ones.
- C++ wrapper (`test_wrapper.cpp`, 4 tests): dynamic, raw and proxy calls; errors from
  `get()`; typed results as tuples and `R`; two calls on one client run at the same time;
  timeout.
- C# (`AsyncTests.cs`, 6 tests) and Python (`test_async.py`, 10 tests): the same cases, plus
  proxies with `Task` and `async def` methods against a server that serves the synchronous
  interface, the asyncio event loop running while a call waits, and refusal to serve
  asynchronous interfaces.

## Asynchronous handlers: decisions from task 2

One function is appended to `icpservice.h` (28 in all):

```c
int icp_reply_defer(icp_reply* reply, icp_reply** deferred);
```

1. **Deferring, not a second handler type.** A handler stays an `icp_handler`. To answer
   later it calls `icp_reply_defer` and returns `ICP_OK` at once; the worker thread is free for
   other requests. The deferred handle is finished exactly once, from any thread, with the
   existing `icp_reply_set` or `icp_reply_error`, which send the reply and release the handle.
   No new callback type and no change for existing handlers; every binding builds on this.
2. **Errors keep the handle.** If `icp_reply_set` fails (reply above the payload limit), the
   handle stays valid so the reply can still be finished with `icp_reply_error`. Setting the
   original reply after deferring, or deferring twice, fails with `ICP_ERR_STATE`. The status a
   handler returns after deferring is ignored.
3. **A deferred reply may outlive its server.** It holds the connection and the I/O runtime,
   not the server. `icp_server_stop` and `icp_server_destroy` do not wait for deferred replies;
   the connections close, so their callers get `ICP_ERR_DISCONNECTED`, and finishing a reply
   afterwards sends nothing and frees it. One-way calls can be deferred too. A handle that is
   never finished leaks and its caller times out; the bindings prevent this (point 5).
4. **Calling back into the caller works.** A handler that waits for another service with a
   deferred reply and an asynchronous call holds no worker, so a call back into its own
   process is served even with one worker thread. Tested in all four layers with the chain
   A → B → A, A having one worker (`AsyncHandler.CallbackIntoTheCallerWithOneWorker` and the
   binding tests); with a blocking handler the same chain waits until it times out.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Plain function | `on_async` / `icp::serve_async`, first parameter `icp::Respond<R>` | `Register` / `Icp.Serve` with a delegate returning `Task` or `Task<T>` | `async def` function (or any function returning an awaitable) |
| Typed method | `on_async(Method, fn)`: `Respond<async_result>`, in and in/out values | interface methods returning `Task`/`Task<T>` (`Register<TService>`) | `async def` handlers of a `Method` or interface |
| Byte level | `on_raw_async` / `serve_raw_async` with `icp::Reply` | `RegisterRawAsync` / `Icp.ServeRawAsync` with `IcpAsyncHandler` | a raw handler returning an awaitable |
| Calling on | `icp::call_then`, `Method::call_then` (continuation) | `await Icp.CallAsync` | `await icp.acall`, `await Method.acall` |

5. **C++: `icp::Respond<T>` and `icp::Reply`.** The handler receives `Respond<R>` and calls
   `respond(value)` or `respond.fail(text)` later, from any thread. Copies share one reply; the
   first answer sends it, a second throws `icp::error(ICP_ERR_STATE)`. When the last copy is
   destroyed unanswered, the caller gets a remote error ("the handler did not finish its
   reply") instead of waiting for its timeout. An exception thrown before answering becomes the
   caller's remote error. Typed asynchronous handlers mirror `call_async`: they receive the in
   and in/out values and respond with `async_result` (the result and the in/out and out values,
   or just `R`).
6. **C++: `call_then`.** `std::future` has no continuation, and waiting on `get()` inside a
   handler would hold a thread again. `icp::call_then<R>(peer, method, then, args...)` and
   `Method::call_then(peer, then, sent...)` run `then(std::future<R>)` with the ready future on
   a DLL callback thread, so a handler can call on and respond from the continuation.
7. **C#: `Task` is the marker.** A plain function or an interface method returning `Task` or
   `Task<T>` is registered as an asynchronous handler; its signature is that of the synchronous
   method, so callers cannot tell the difference. The reply is finished when the task completes
   (a faulted task sends its exception's message, a cancelled one an error). `ValueTask` is
   refused, as are `ref`/`out` parameters on `Task` methods. Typed delegates
   (`IcpMethod<TDelegate>`) stay synchronous; services use interfaces.
8. **Python: an awaitable result is the marker.** A handler that returns an awaitable (every
   `async def`, also a lambda returning a coroutine) is asynchronous. It runs on an event loop:
   the library's own, on a daemon thread started on first use, or the application's after
   `icp.set_event_loop(loop)` (for example the running loop of an asyncio program, so handlers
   share its state without locks). `set_event_loop(None)` goes back to the library's loop.
9. **Server stop.** Asynchronous handlers are not waited for when a server stops; replies
   they finish later are dropped (point 3). Task 5 (cancellation) will let a stopping server
   cancel them.

### Tests

- Native (`test_async.cpp`, 4 tests): four deferred 200 ms calls on one worker overlap, a
  deferred error, misuse (set after defer, defer twice, NULL, oversized reply then error),
  finishing after the server is destroyed, and the A → B → A chain with one worker.
- C++ wrapper (`test_wrapper.cpp`, 4 tests): `on_async` with `Respond<int>` and
  `Respond<void>`, `on_raw_async`; typed handlers with tuples, `R` only and out values only;
  errors (exception, dropped reply, answering twice, argument errors); the chain with
  `call_then`, and `Method::call_then`.
- C# (`AsyncTests.cs`, 3 tests and an updated one) and Python (`test_async.py`, 4 tests): the
  worker is free while handlers wait, errors, asynchronous interfaces served and called by
  synchronous and asynchronous callers, the chain with one worker, and (Python) handlers on the
  application's event loop.

## Heartbeat and reconnect: decisions from task 3

One function is appended to `icpservice.h` (29 in all):

```c
int icp_set_heartbeat(int interval_ms, int timeout_ms);
```

1. **The client checks, the server answers.** Every client connection (level 2 handles and
   the pool of `icp_call`) runs a timer on its session's strand. When the connection has
   received nothing, or sent nothing, for `interval_ms`, it sends a Heartbeat frame; the
   server answers it on its I/O thread, so busy or slow handlers do not delay the answer.
   Any received frame counts as a sign of life, so a busy connection sends no heartbeats.
2. **A silent peer fails the waiting calls at once.** When a connection has received nothing
   for `timeout_ms`, the client closes it: every waiting call, blocking or asynchronous,
   returns `ICP_ERR_DISCONNECTED` with the text "no reply or heartbeat from `<peer>` within
   `<timeout>` ms", instead of each waiting for its own timeout. This finds a hung server
   process and a lost network (no FIN or RST ever arrives), which TCP alone notices only
   after minutes.
3. **The server closes silent clients, but only those that promised heartbeats.** The client
   puts its `timeout_ms` in the handshake as the optional key `"hb"`; the server then closes
   the connection after the same silence from the client, so the connections of dead clients
   do not stay open (task 6, leases, builds on this). A client that sends no `"hb"` (heartbeats
   off, or an older client) is never closed for silence. Peers that do not know the key
   ignore it: the wire protocol stays at version 1.
4. **Process-wide settings, defaults on.** Defaults are 1000 ms and 3000 ms. `icp_set_heartbeat`
   applies to connections opened after the call; open connections keep their settings.
   `(0, 0)` turns heartbeats off; otherwise `0 < interval_ms < timeout_ms`, or
   `ICP_ERR_INVALID_ARG`. A per-connection setting can come with the configuration file
   (`icp_configure`, Phase 5).
5. **Reconnect on the next call, never a repeated call.** A level 2 handle now keeps its
   connection like the pool of `icp_call` does: a closed connection (server restart, network,
   missing heartbeats) is opened again by the next call, within that call's `timeout_ms`
   (`icp_client_notify`: within the connect timeout of `icp_client_connect`). Calls that were
   waiting when it closed return `ICP_ERR_DISCONNECTED` and are not sent again, since the
   request may already have run. An asynchronous call that must connect first does so on a
   callback thread, as `icp_call_async` does; destroying the handle meanwhile completes it
   with `ICP_ERR_DISCONNECTED`.
6. **Changed behaviour: a call after the server stopped tries to connect.** Before, every call
   on a handle whose connection had closed returned `ICP_ERR_DISCONNECTED` at once. Now the
   call connects again: with nothing listening, Linux refuses at once (`ICP_ERR_DISCONNECTED`),
   but Windows retries a refused connect for about 2 s, so a shorter call ends with
   `ICP_ERR_TIMEOUT`. This is how `icp_call` already behaved.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Settings | `icp::set_heartbeat(interval_ms, timeout_ms)` | `Icp.SetHeartbeat(intervalMs, timeoutMs)` | `icp.set_heartbeat(interval, timeout)` in seconds |
| Reconnect | `icp::Client`, `icp::Proxy` | `IcpClient`, proxies | `Client`, `Peer`, proxies |

Reconnecting needs no binding code: the bindings call the handle functions of the C interface.

### Tests

- Native (`test_heartbeat.cpp`, 14 tests, with a 100 ms interval and a 600 ms
  timeout to leave room for busy CI machines), against a fake server that completes the handshake
  and then stays silent: the handshake carries `"hb"` only when set; a blocking and an
  asynchronous call on a silent server fail with `ICP_ERR_DISCONNECTED` within the heartbeat
  timeout, not their 10 s timeout; with heartbeats off they time out instead; an idle
  connection and a handler slower than three timeouts keep their connection; the server
  closes a raw client that announced `"hb"` and went quiet, and keeps one that announced none;
  argument checks; a handle, an asynchronous call and `icp_call` connect again after a
  connection died; destroying a handle during a reconnect completes the call once.
- C++ wrapper (`test_wrapper.cpp`, 2 tests): settings, and one `icp::Client` used across a
  server restart on the same endpoint.
- C# (`ServerClientTests.cs`, 2 tests) and Python (`test_core.py`, 2 tests): the same; the
  existing "stopped server" tests accept `Disconnected` or `Timeout` (point 6).

## Call chaining: decisions from task 4

Four functions are appended to `icpservice.h` (33 in all):

```c
typedef struct icp_context icp_context;
icp_context* icp_context_get(void);
void icp_context_set(const icp_context* context);
void icp_context_free(icp_context* context);
int icp_context_info(const icp_context* context, char* trace, size_t trace_size,
                     int* remaining_ms, int* hop);
```

The context block of the wire format (report Section 25.5: `trace`, `dl_ms`, `hop`, `origin`,
`cancel`) existed since Phase 1 but was never filled in. Now it is.

1. **A handler's calls continue its chain by themselves.** The server makes a scope for each
   request when it arrives: its trace ID, its deadline (`dl_ms` from the time of arrival),
   its hop and its origin. While the handler runs, the scope is the current scope of its
   worker thread, and every call made from that thread carries it on: same trace ID, same
   origin, hop + 1, and the deadline that is left. Synchronous handlers in all four
   languages need no code for this.
2. **Every call carries a context, not only calls in a chain.** The report sent the block
   "only when a call is part of a chain", but then the first call's deadline and trace ID
   could not reach the second hop. A call from outside any handler starts a chain: a new
   16-digit hex trace ID, hop 0 and its timeout as the deadline. That is about 30 bytes per
   call. A request without a context (an older caller) gets a new trace ID on the server.
3. **Deadline.** A nested call gets the shorter of its own timeout and the time left; with
   no time left it fails at once with `ICP_ERR_TIMEOUT` ("the deadline of the call chain
   has passed"), without being sent. A server does not start a request whose deadline
   passed while it waited for a worker; it answers `ICP_ERR_TIMEOUT`. The time a request
   waits in the server's queue counts, because the deadline starts when the request
   arrives. A handler that is already running is not stopped: that is cancellation (task 5).
4. **Loop protection.** A call that would be deeper than 8 hops fails at the caller with
   `ICP_ERR_STATE` ("the call chain would be deeper than 8 hops (a loop?)"), and a server
   refuses such a request too. So at most 9 handlers run in one chain (hops 0 to 8). The
   limit becomes configurable with `icp_configure` in Phase 5.
5. **Error origin.** When a call inside a handler fails, the DLL records the error in the
   handler's scope. When the handler then fails with exactly that error text, which is what
   the bindings do when an exception passes through, the server adds the optional key
   `"chain"` to the error reply: the methods the error came through, outermost first. The
   caller sees "Inspect ← Detect: model not loaded". A handler that writes its own text
   ("cannot inspect: ...") starts a new error with no chain. A single-hop error has no
   `"chain"` key and its text is unchanged, so existing callers and tests see no difference.
   Older peers ignore the key, so the protocol stays at version 1. Method names are used
   because processes have no names before Phase 5.
6. **Asynchronous calls and other threads.** The result callback of an asynchronous call
   runs in the scope of the code that started it, so C++ `call_then` continuations and
   deferred replies keep the chain. Code that continues on another thread takes the chain
   with `icp_context_get` and sets it there with `icp_context_set`. C# `await` and Python
   `asyncio` resume on other threads, so those two bindings keep the chain themselves
   (`AsyncLocal`, `ContextVar`) and set it on the native thread around each call.
7. **Caller identity.** `origin` is passed along unchanged; nothing sets it yet. Filling it
   in and checking permissions against it come with security in Phase 5.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Read the chain | `icp::CallChain::current()`: `trace()`, `hop()`, `remaining()` | `IcpChain.Current`: `TraceId`, `Hop`, `Remaining` | `icp.current_chain()`: `trace`, `hop`, `remaining` (seconds) |
| Other threads | `icp::ChainScope in(chain)` | flows with `await` and `Task.Run` (`AsyncLocal`) | flows into asyncio tasks (`ContextVar`) |

In C# and Python the chain also flows into background work that a handler starts and does
not wait for, so that work's calls count against the caller's deadline. Start such work
inside `ExecutionContext.SuppressFlow()` (C#) or in a new `contextvars.Context()` (Python).

### Tests

- Native (`test_chain.cpp`, 18 tests). Rules without a server: a first call starts a trace;
  a call in a scope continues it and is cut to the time left; the scope is restored after a
  handler; hop and deadline limits; error text and the `"chain"` key on the wire. Real
  calls, with the process calling itself over TCP: trace and hop over four hops with a
  shrinking deadline; no deadline without a timeout; a nested call is cut to the caller's
  500 ms instead of waiting for a 2 s handler; a call when no time is left fails at once; a
  request that waited past its deadline in the queue of a one-worker server never runs; a
  handler calling itself stops after 9 runs; error chains over two and three handlers, and
  none when the handler adds its own words; the callback of an asynchronous call is in the
  handler's chain; a chain handed to another thread; trace cut to a small buffer.
- C++ wrapper (`test_wrapper.cpp`, 1 test): `CallChain` outside a handler; trace and hop
  through a synchronous handler, a `call_then` continuation and a `ChainScope` thread; the
  error chain through `icp::remote_error`.
- C# (`ChainTests.cs`, 6 tests) and Python (`test_chain.py`, 7 tests): no chain outside a
  handler; a synchronous handler; an async handler after an `await` that resumed on another
  thread (Python: also in a task it created); the deadline; the loop limit; the error chain.
- Across languages: the A → B → C → D Inspect demo of task 7.

## Cancellation: decisions from task 5

Four functions are appended to `icpservice.h` (37 in all), with one new status,
`ICP_ERR_CANCELLED = 10`, and one callback type.

```c
icp_context* icp_context_create(int timeout_ms);
int icp_context_cancel(const icp_context* context);        /* NULL: this thread's chain */
int icp_context_cancelled(const icp_context* context);     /* 1 or 0 */
typedef void (*icp_cancel_cb)(int cancelled, void* user_data);
int icp_context_on_cancel(const icp_context* context, icp_cancel_cb on_cancel, void* user_data);
```

1. **A caller cancels a context, not a call.** `icp_context_create` makes a context; calls
   made while it is set (`icp_context_set`) belong to it, and `icp_context_cancel` ends them
   all. Waiting calls return `ICP_ERR_CANCELLED` at once (an asynchronous call: its callback
   gets it); later calls in the context fail with it before anything is sent. One context
   per call gives per-call cancelling, which is what the bindings do. Inside a handler the
   new context continues the handler's chain (same trace, same hop, the chain's deadline or
   a shorter one) and is cancelled with it; cancelling it alone leaves the chain running.
2. **On the wire: a Cancel frame (type 7) naming the request.** Sent only to servers that
   announced `"cancel": true` in their handshake reply. With an older server the cancel is
   local: the call ends here, the server finishes its handler and its reply is dropped. The
   protocol stays at version 1; the Context's `cancel` group field stays unused, since a
   request id already names what to cancel.
3. **Servers cancel; handlers stop themselves.** Nothing is stopped by force. A Cancel frame
   cancels the request's context on the server, and with it every call its handler made
   (forwarded along the chain hop by hop). The handler sees it through
   `icp_context_cancelled(NULL)` or a callback from `icp_context_on_cancel(NULL, ...)`. A
   reply sent after the cancel is dropped by the caller, which already has its result.
4. **Other causes, same signal.** A request's context is also cancelled when its deadline
   passes (a timer, armed only once a callback is registered: `icp_context_cancelled` just
   compares the clock), when its caller's connection closes, and when its server stops:
   `icp_server_stop` cancels every running request before it waits for the handlers, so a
   handler that watches for cancellation lets the server stop at once. A request cancelled
   while it waits for a worker never runs.
5. **`on_cancel` runs exactly once, on a DLL callback thread:** with 1 when the context is
   cancelled (at once if it already is), or with 0 when the context ends first (a handler's
   reply is sent; a created context's last reference is freed). So the callback can always
   free what it was given, like `icp_result_cb`. Cancelling can happen on an I/O thread;
   the callback never runs there.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Caller | `auto chain = icp::CallChain::start(); { icp::ChainScope in(chain); f = call_async(...); } chain.cancel();` | `CallAsync<T>(..., CancellationToken, args)` on `Icp`, `IcpPeer`, `IcpClient`; `CallRawAsync(..., cancellationToken)`. Throws `OperationCanceledException` | `future.cancel()` on any call future; cancelling an asyncio task awaiting `acall` |
| Handler | `CallChain::current().cancelled()`, `.on_cancel(fn)` | `IcpChain.Current.CancellationToken`, `.IsCancelled`; a plain function (`Register(name, fn)`) may take a `CancellationToken` parameter, which is not sent | `icp.current_chain().cancelled`; an `async def` handler's task is cancelled |

C# service interfaces (`Register<TService>`) share their method signatures with the calling
proxy, so a `CancellationToken` parameter there would have to mean the caller's token too;
they use `IcpChain.Current.CancellationToken` for now. A C# call cancelled by its token
ends with `OperationCanceledException`; a call cancelled with its chain (the handler's
caller went away) ends with `IcpException` (`Cancelled`).

### Tests

- Native (`test_cancel.cpp`, 18 tests). Without a server: the Cancel frame and the
  handshake key; callbacks and cancellers run exactly once, also when registered late;
  contexts made in a chain are cancelled with it and refuse calls; a context outside a
  chain starts one; the deadline timer. Real calls: an asynchronous call ends at once and
  the handler hears of it; a blocking call on a client handle; calls in a cancelled
  context fail before sending; a cancel travels down a three-hop chain; a deferred handler
  is told through its callback; the callback runs with 0 when the reply is sent; a deadline,
  a closed connection and a server stop each cancel a handler; a request cancelled while
  queued never runs; a handler's own context cancelled alone and with its chain; an old
  server that did not announce `"cancel"` gets no Cancel frame; argument checks.
- C++ wrapper (`test_wrapper.cpp`, 1 test): `CallChain::start`, `cancel`, `cancelled` and
  `on_cancel` with a polling handler and an asynchronous one.
- C# (`CancelTests.cs`, 8 tests) and Python (`test_cancel.py`, 9 tests): the binding's own
  way to cancel; a synchronous handler polling and an async handler's token or task; a
  cancel down a chain; the deadline; C#: an already cancelled token, a `CancellationToken`
  parameter; Python: asyncio task cancellation, a closed connection, a finished future.

## Remote objects with leases: decisions from task 6

Four functions are appended to `icpservice.h` (41 in all), with two callback types.

```c
typedef int (*icp_object_handler)(void* object, const char* method, const uint8_t* req, size_t req_len,
                                  icp_reply* reply);
typedef void (*icp_object_free)(void* object);
int icp_object_export(icp_reply* reply, void* object, icp_object_handler handler, icp_object_free on_free,
                      uint64_t* id_out);
int icp_server_revoke(icp_server* server, uint64_t id);
int icp_server_set_object_grace(icp_server* server, int grace_ms);   /* default 10000 */
int icp_server_object_count(const icp_server* server);               /* for leak checks */
```

1. **An object is exported through a reply.** A handler, or a deferred reply, exports an
   object with `icp_object_export` and puts the returned ID into its result. If that reply
   ends in an error, or the call wanted no reply, the objects exported through it are
   freed again, so a failed call never leaves an object behind.
2. **Calls on an object are ordinary calls with a reserved name:** `"#<id>.<method>"`, the
   ID as 16 lowercase hex digits. Every call function works for objects (blocking,
   asynchronous, one-way, chains, cancel), and the protocol stays at version 1. A one-way
   call of `"#<id>.~"` releases the object. A call on an object that no longer exists fails
   with `ICP_ERR_NOT_FOUND`.
3. **In MessagePack a reference is extension type 1** holding the ID (8 bytes, big-endian),
   the same in C++, C# and Python.
4. **Leases go to the calling client, not to one connection.** A client sends a random
   client ID (`"cid"`) in its handshake: an `icp_client` handle has one, and the process's
   one-line calls share one for the whole pool. The ID stays the same across reconnects.
   While the client has a connection open, its objects live. When its last connection
   closes (or the heartbeat timeout closes it), a grace period starts, and a reconnect
   within it keeps the objects; otherwise they are freed. A client that sends no `"cid"`
   holds its objects for that one connection.
5. **Only the lease holder can release; anyone who knows the ID can call.** Access control
   per object comes with security in Phase 5. `icp_server_revoke` frees an object whoever
   holds it (for example when its device is unplugged).
6. **`on_free` runs exactly once, after the last call on the object has finished:** when
   the object is released, revoked, its lease ends, or its server stops. It runs on a
   worker thread, or on the thread that stops the server. Calls on one object may run at
   the same time, so the object must be thread-safe, like a handler.

### Bindings

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Server | `icp::Class<T>().on("Grab", &T::grab)`; return `icp::Object(std::make_shared<T>(...), cls)` | Return `new IcpObject(target)`: its public methods are called by name; an `IDisposable` target is disposed when freed | Return `icp.Object(target, on_free=None)`: its public methods (names without a leading `_`) are called by name, `async def` included; when freed, `on_free()` runs, or else `target.close()` if there is one |
| Caller | `icp::Ref`: `call<R>`, `call_async<R>`, `release()`; the last copy releases | `IcpRef`: `Call<T>`, `CallAsync<T>`, `As<TService>()`, `Dispose()`; the finalizer releases | `icp.Ref`: `call`, `call_async`, `acall`, `call_raw`, `release()`, `with`; garbage collection releases |
| Server control | `icp_server_revoke` etc. through `server.handle()` | `IcpServer.Revoke(id)`, `ObjectGrace`, `ObjectCount` | `Server.revoke(id)`, `set_object_grace(seconds)`, `object_count` |

Shared rules in the three bindings:

- An object can only be exported while a handler's **result** is encoded. An object in
  the arguments of a call the handler makes is refused (`ICP_ERR_STATE`).
- A reference read from a reply calls the peer or client handle that the reply came
  through, and holds the lease. A reference received as an argument is not bound to a peer:
  `on(peer)` binds it, but it never releases the object, which belongs to another client.
- References that an object's method returns call the same peer or client.
- The method that frees an object cannot be called remotely: C# hides `Dispose` and
  `DisposeAsync`, and Python hides `close` when it is the free hook (no `on_free` given).
- References are released one-way and never wait. A pooled reference uses an asynchronous
  call whose result is ignored, since there is no one-line one-way call.

Python: garbage collection can run on any thread, even while a lock of the package is held,
so `Ref.__del__` only queues the release (`queue.SimpleQueue.put` is safe there). A
daemon thread `icp-release` then sends it. Remote objects work with plain functions and
object methods; typed methods (`icp.method`, interfaces) do not declare reference types yet.

### Tests

- Native (`test_objects.cpp`, 18 tests): call names and the `"cid"` handshake key; argument
  checks; export, call and release; unknown objects and bad names; an asynchronous call
  and a cancel on an object; a failed reply frees its objects; export through a deferred
  reply; a closed client, the grace period, a reconnect within it, the heartbeat timeout; a
  client without an ID; only the lease holder releases; revoke waits for the running call;
  server stop; a leak check with 1000 objects; pooled one-line calls share one lease.
- C++ wrapper (`test_wrapper.cpp`, 1 test): `icp::Class`, `icp::Object`, `icp::Ref` through
  the pool and a client handle, an object returning an object, a deferred reply, release,
  an unbound reference and `on(peer)`, server stop.
- Python (`test_objects.py`, 17 tests): the pool and a client handle; `async def` methods;
  `with` blocks and objects returned by objects; method errors, hidden `_` names and `close`;
  objects inside a larger result; a failed reply frees its exports; a reference passed as
  an argument; release by garbage collection; revoke; the lease ending with the client;
  the grace period; server stop; `on_free`; objects outside a result refused; 200 objects
  without a leak; the default server.
- C# (`ObjectTests.cs`, 16 tests): the same cases as Python where they apply, plus the
  typed view (`IcpRef.As<ICamera>()`, with `[IcpMethod]` names and `Dispose`), overloaded
  methods refused, a `CancellationToken` parameter on an object method, and `Dispose`
  hidden. An `IcpException` thrown while encoding (an `IcpObject` outside a result) now
  reaches the caller unwrapped instead of as `MessagePackSerializationException`.

## Tests and demo: decisions from task 7

1. **One demo covers the cross-language tests.** The Inspect demo
   ([`samples/inspect.md`](../samples/inspect.md)) runs the chain of the development plan
   through four processes: A (C# UI) → B (C# service) → C (Python AI) → D (C++ motion). A
   checks one scenario per feature: one trace at hops 0, 1, 2; the error origin ("Inspect ←
   Detect: model not loaded"); a call back into the caller while B, with a single worker,
   waits; a deadline that stops D's move two languages away; a cancel that ends C's asyncio
   task; a loop stopped by the hop limit; and a C++ remote object called from C#. ctest runs
   it as `demo.inspect` (Windows and Linux; not under the sanitizers, which cannot load the
   library into .NET and Python).
2. **Plain functions, no definition file.** The generator has no asynchronous methods, and
   B's handler must be asynchronous for the call back to work with one worker. Typed calls
   across languages are covered by the M2 matrix. Asynchronous methods in the generator are
   an open point.
3. **The chain is linear**, as drawn in the plan: C calls D after detecting, so the chain
   passes C# → Python → C++ and D runs at hop 2.
4. **A deadline reaches the caller in one of three forms.** Every hop has the same
   deadline, and whoever notices first ends the chain: the caller's own timer
   (`ICP_ERR_TIMEOUT`); a deeper call that times out, whose handler then fails
   (`ICP_ERR_REMOTE`, "… no reply to 'MarkDefects' … within 495 ms"); or a deeper handler that
   the deadline cancels (`ICP_ERR_REMOTE`, "… the handler was cancelled"). A caller that
   tested for `ICP_ERR_TIMEOUT` missed two of them, and the race made three tests flaky.
   **Decided (19 December 2026, project owner): always `ICP_ERR_TIMEOUT`.** A server sends a
   handler's error with the code `ICP_ERR_TIMEOUT` instead of `ICP_ERR_REMOTE` when the
   request's deadline has passed, or when the handler passes on the failure of a call whose
   timeout was the deadline left. The text and the chain stay ("Inspect ← MarkDefects: no
   reply … within 495 ms"). A nested call that times out on its own, shorter timeout while the
   chain has time left stays `ICP_ERR_REMOTE`: the caller's deadline did not pass. No
   protocol change: the error reply already carries a code, and older clients know
   `ICP_ERR_TIMEOUT`. Tests: `ChainRules.DeadlineFailuresBecomeTimeouts`,
   `Chain.OwnShortTimeoutStaysARemoteError`; the deadline tests in all languages and the
   demo now require `ICP_ERR_TIMEOUT`.
5. **p99 latency (M3).** Measured with `--bench 5000` on the development PC, TCP loopback:

   | Step | p50 (µs) | p99 (µs) |
   |---|---|---|
   | A → D, C++ handler | 265–347 | 684–933 |
   | A → B, C# handler | 256–288 | 664–680 |
   | A → C, Python handler | 426–440 | 985–1077 |
   | A → C, Python `async def` handler | 783–973 | 1623–1900 |
   | A → B → C, Inspect of a clean board | 1074–1318 | 2299–3021 |
   | **A → B → C → D, Inspect with 2 defects** | **1936–2084** | **4837–4925** |

   The ranges are two runs; the PC was not quiet. A Python `async def` handler costs about
   0.4–0.5 ms more than a plain one, the hand-off to the asyncio loop and back. A shorter GIL
   switch interval (0.5 ms instead of 5 ms) made no measurable difference. Reducing the
   Python async overhead is an open point; the numbers should be measured again on a quiet
   machine for the Phase 3 report.

### Tests

- `demo.inspect` (8 scenarios, plus 100 calls per latency row), built by the fixture
  `dotnet.inspect.build`. It passed 20 times in a row with 10 of 12 CPU cores kept busy;
  the first stress runs found the three forms of a deadline error (item 4).

## API freeze: decisions from task 8

1. **Deadline errors always `ICP_ERR_TIMEOUT`** (project owner, 19 December 2026; task 7,
   item 4; `eb2573a`).
2. **The C header is approved** (project owner, 19 December 2026): 41 functions, the sign-off
   table in [`Phase1_C_API.md`](Phase1_C_API.md#sign-off).
3. **Version 1.0.0-rc.1.** CMake's `VERSION` takes numbers only, so `CMakeLists.txt` keeps
   `VERSION 1.0.0` and adds `ICP_VERSION_SUFFIX` (`-rc.1`); `icp_version()` reports
   `1.0.0-rc.1`, and the version tests in C++, C# and Python check that string. The packages
   follow their own rules: NuGet `1.0.0-rc.1`, Python `1.0.0rc1` (PEP 440), vcpkg
   `1.0.0-rc.1`. The final release drops the suffix.
4. **What the freeze means.** From 1.0.0-rc.1 on, functions are only appended to
   `icpservice.h`; no signature, struct layout, status code or documented behaviour changes,
   and the protocol stays compatible with version 1 peers. The bindings' public APIs follow
   the same rule. Additions (Phase 4 and later) are new functions, new optional handshake
   keys and new frame types sent only to peers that announce them.
