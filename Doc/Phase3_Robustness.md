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
