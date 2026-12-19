# Errors

Every failure has a **status** (the C API's `icp_status`) and a text. In the bindings:

| | Python | C++ | C# |
|---|---|---|---|
| Any failure | `icp.IcpError` (`.status`: `icp.Status`) | `icp::error` (`.status()`) | `IcpException` (`.Status`: `IcpStatus`) |
| The remote handler failed | `icp.RemoteError` | `icp::remote_error` | `IcpRemoteException` |

The remote error type is a subclass of the general one, with status `REMOTE`; its text is the
handler's: the message of the exception it raised, or the text it replied with.

<!-- example: docs/examples/python/guide.py#errors -->
```python
@icp.serve
def Divide(a, b):
    return a / b

try:
    icp.call(ENDPOINT, "Divide", 1, 0)
except icp.RemoteError as e:          # the handler raised: its text arrives
    print("remote:", e)               # remote: division by zero
try:
    icp.call(ENDPOINT, "NoSuchMethod")
except icp.IcpError as e:             # anything else: e.status says what
    print(e.status.name)              # NOT_FOUND
```

<!-- example: docs/examples/cpp/guide.cpp#errors -->
```cpp
icp::serve("Divide", [](int a, int b) {
  if (b == 0) throw std::invalid_argument("division by zero");
  return a / b;
});

try {
  icp::call<int>(endpoint, "Divide", 1, 0);
} catch (const icp::remote_error& e) {   // the handler threw: its text arrives
  std::cout << "remote: " << e.what() << "\n";   // remote: division by zero
} catch (const icp::error& e) {          // anything else: e.status() says what
  std::cout << "status " << e.status() << "\n";
}
```

<!-- example: docs/examples/dotnet/Program.cs#errors -->
```csharp
Icp.Serve("Divide", (int a, int b) => a / b);

try
{
    Icp.Call<int>(endpoint, "Divide", 1, 0);
}
catch (IcpRemoteException e)        // the handler threw: its text arrives
{
    Console.WriteLine($"remote: {e.Message}");   // remote: Attempted to divide by zero.
}
catch (IcpException e)              // anything else: e.Status says what
{
    Console.WriteLine(e.Status);
}
```

## Status codes

| Status | When | What to do |
|---|---|---|
| `INVALID_ARG` | Bad endpoint, topic or argument; request too large; an endpoint already in use | Fix the call |
| `TIMEOUT` | No answer in time, or the call chain's deadline passed | Retry if the operation is safe to repeat |
| `NOT_FOUND` | Unknown method, object or subscription | Check names and versions |
| `DISCONNECTED` | Nothing listens there, or the connection was lost | See below |
| `REMOTE` | The handler failed | Read the text |
| `PROTOCOL` | Malformed data, or a typed method's signature differs from the server's | Update caller or server |
| `AUTH` | Wrong token | Fix the token |
| `STATE` | Wrong moment: register after start, publish before start, 8 hops deep, after shutdown ... | Fix the order |
| `BUSY` | The server has too many requests waiting (10000 or 256 MB) | Retry later, or add workers |
| `CANCELLED` | You cancelled the call | |
| `INTERNAL` | A bug in the library | Report it, with the log |

## What is repeated, and what is not

- A **connection** is reopened by itself: the next call after a lost connection connects again
  (clients, the pool of one-line calls, and event subscriptions all do).
- A **call** is never sent twice by the library. A call whose connection drops while it waits
  fails with `DISCONNECTED`, because the server may already have run it. Only you know whether
  the method is safe to repeat.
- With [heartbeats](deployment.md#heartbeats) on (the default), a dead server or network is
  noticed within 3 s, and waiting calls fail at once instead of waiting for their timeout.

## Timeouts

The default timeout of a call is 5 s; `None` (Python) or a negative value (C++, C#) waits
without limit. A timeout covers connecting and the call. Inside a handler, calls inherit the
remaining time of the chain: see [Call chains](call-chains.md).
