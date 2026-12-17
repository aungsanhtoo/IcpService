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
10. **Serving asynchronous methods is task 2.** C# interfaces with `Task` methods and Python
    interfaces with `async def` stubs can be used by proxies now; registering them on a server
    is refused with a message that points to task 2.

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
