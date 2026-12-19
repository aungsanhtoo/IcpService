# Threading

| What | Runs on |
|---|---|
| Handlers | The server's worker threads (default 2; `start(workers)`), several at a time |
| A blocking call | The calling thread waits; other threads may call on the same client at the same time |
| Results of asynchronous calls | A library callback thread (never the caller's, never an I/O thread) |
| Event callbacks | The client's event thread, one event at a time, in order |
| Python `async def` handlers | An event loop of the library's own, or yours (`icp.set_event_loop(loop)`) |
| C# `async` handlers | The thread pool, after the first `await` |

Handlers must be thread-safe: two requests for the same method may run at the same time.

## Asynchronous calls and handlers

An asynchronous call returns at once with a future or task. An asynchronous handler frees its
worker while it waits, for example for a call to another service, and replies when it is done;
with few workers, this keeps a server responsive while many requests wait.

<!-- example: docs/examples/python/guide.py#async -->
```python
future = icp.call_async(ENDPOINT, "Add", 2, 3)     # concurrent.futures.Future
assert future.result(timeout=5) == 5

@icp.serve
async def AddLater(a, b):          # an async handler: the worker is free while it waits
    await asyncio.sleep(0.01)
    return await icp.acall(ENDPOINT, "Add", a, b)

async def main():
    return await icp.acall(ENDPOINT, "AddLater", 4, 5)

print(asyncio.run(main()))          # 9
```

<!-- example: docs/examples/cpp/guide.cpp#async -->
```cpp
std::future<int> sum = icp::call_async<int>(endpoint, "Add", 2, 3);
std::cout << sum.get() << "\n";   // 5

// An asynchronous handler answers later, from any thread; the worker is free meanwhile.
icp::serve_async("AddLater", [](icp::Respond<int> respond, int a, int b) {
  std::thread([respond, a, b] { respond(a + b); }).detach();
});
std::cout << icp::call<int>(endpoint, "AddLater", 4, 5) << "\n";   // 9
```

<!-- example: docs/examples/dotnet/Program.cs#async -->
```csharp
int sum = await Icp.CallAsync<int>(endpoint, "Add", 2, 3);   // 5

Icp.Serve("AddLater", async (int a, int b) =>      // the worker is free while it awaits
{
    await Task.Delay(10);
    return await Icp.CallAsync<int>(endpoint, "Add", a, b);
});
Console.WriteLine(await Icp.CallAsync<int>(endpoint, "AddLater", 4, 5));   // 9

Icp.Serve("Wait", async (CancellationToken token) =>   // the token: cancelled with the call
{
    await Task.Delay(Timeout.Infinite, token);
    return 0;
});
using var cts = new CancellationTokenSource(TimeSpan.FromMilliseconds(100));
try
{
    await Icp.CallAsync<int>(endpoint, "Wait", cts.Token);   // cancelling also tells the server
}
catch (OperationCanceledException)
{
    Console.WriteLine("cancelled");
}
```

## Rules

- A handler may call other servers, and its own server too (with enough workers, or
  asynchronously): see [Call chains](call-chains.md).
- Never stop or destroy a server from one of its own handlers.
- A result callback may call `icp_*` functions, but a long one delays other results; an event
  callback must not wait for other events of the same client.
- Python: the library releases the GIL while it waits, so other Python threads run during calls.
