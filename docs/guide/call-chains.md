# Call chains

A handler that calls other methods makes a **call chain**: A calls B, B's handler calls C, and
so on, across processes and languages. The library carries the chain along with every call, so
you get these without writing any code:

- **One trace ID** for the whole chain, made by the first call, to follow a request through the
  logs of every process.
- **The hop**: 0 in the first handler, 1 one call deeper, ...
- **One deadline**: the first caller's timeout. Every call in the chain gets the time that is
  left, so a slow service deep in the chain cannot keep the first caller waiting longer than it
  asked; when the deadline passes, the first caller gets `TIMEOUT`.
- **Cancellation** down the chain: when a caller cancels, its deadline passes or its connection
  closes, every handler still running in its chain hears of it.
- **Loop protection**: a call deeper than 8 hops fails with `STATE`.
- **Where an error came from**: when a handler passes on the error of a call it made, the first
  caller sees the path, for example `Inspect ← Detect: model not loaded`.

<!-- example: docs/examples/python/guide.py#chains -->
```python
@icp.serve
def Inner():
    chain = icp.current_chain()          # the same trace, one hop deeper
    return {"trace": chain.trace, "hop": chain.hop}

@icp.serve
def Outer():
    here = icp.current_chain()
    inner = icp.call(ENDPOINT, "Inner")  # continues the chain on its own
    return here.trace == inner["trace"], inner["hop"]

print(icp.call(ENDPOINT, "Outer"))       # [True, 1]

@icp.serve
def Slow():
    chain = icp.current_chain()
    while not chain.cancelled:           # deadline, caller's cancel or lost connection
        time.sleep(0.01)
    raise RuntimeError("stopped")

try:
    icp.call(ENDPOINT, "Slow", timeout=0.2)   # the deadline travels with the call
except icp.IcpError as e:
    print(e.status.name)                 # TIMEOUT
```

<!-- example: docs/examples/cpp/guide.cpp#chains -->
```cpp
icp::serve("Hop", [] { return icp::CallChain::current().hop(); });   // 0, 1, 2 ...
icp::serve("Outer", [endpoint] {
  return icp::call<int>(endpoint, "Hop");   // continues the chain: same trace, one hop deeper
});
std::cout << icp::call<int>(endpoint, "Outer") << "\n";   // 1

icp::serve("Slow", [] {
  const auto chain = icp::CallChain::current();
  while (!chain.cancelled())   // deadline, the caller's cancel or a lost connection
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  throw std::runtime_error("stopped");
});
try {
  icp::proxy(endpoint, 200).call<int>("Slow");   // a 200 ms timeout: the deadline travels along
} catch (const icp::error& e) {
  std::cout << (e.status() == ICP_ERR_TIMEOUT ? "timeout" : e.what()) << "\n";   // timeout
}
```

<!-- example: docs/examples/dotnet/Program.cs#chains -->
```csharp
Icp.Serve("Hop", () => IcpChain.Current!.Hop);                       // 0, 1, 2 ...
Icp.Serve("Outer", () => Icp.Call<int>(endpoint, "Hop"));             // same trace, one hop deeper
Console.WriteLine(Icp.Call<int>(endpoint, "Outer"));                  // 1

Icp.Serve("Slow", async (CancellationToken token) =>   // cancelled by the deadline, the caller or a lost connection
{
    await Task.Delay(Timeout.Infinite, token);
    return 0;
});
try
{
    new IcpPeer(endpoint, 200).Call<int>("Slow");   // a 200 ms timeout: the deadline travels along
}
catch (IcpException e) when (e.Status == IcpStatus.Timeout)
{
    Console.WriteLine("timeout");
}
```

## Stopping when cancelled

Nothing is stopped by force: a handler checks whether its chain was cancelled and stops itself.

| | Python | C++ | C# |
|---|---|---|---|
| Current chain | `icp.current_chain()` (`trace`, `hop`, `remaining`, `cancelled`) | `icp::CallChain::current()` | `IcpChain.Current` |
| Waiting code | `async def` handlers: the task is cancelled | `chain.cancelled()`, `chain.on_cancel(fn)` | a `CancellationToken` parameter |
| Cancel your own calls | `future.cancel()`, or cancel the asyncio task | `icp::CallChain::start()` + `cancel()` | pass a `CancellationToken` |

## Rules

- A call when no time is left fails at once with `TIMEOUT`; a server does not start a request
  whose deadline has passed.
- A call that fails on its own, shorter timeout while the chain still has time is a `REMOTE`
  error at the first caller, not `TIMEOUT`.
- Code that continues on another thread takes the chain with it: Python's asyncio tasks and
  `contextvars.copy_context().run`, C#'s `await` and the C++ wrapper's asynchronous calls do this
  by themselves; elsewhere use `icp_context_get` / `icp_context_set`.
