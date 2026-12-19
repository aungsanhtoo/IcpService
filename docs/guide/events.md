# Events

A server **publishes** events on a **topic**; every client subscribed to the topic receives
them, in the order published. Events suit data that flows by itself: sensor readings, images,
progress, state changes.

<!-- example: docs/examples/python/guide.py#events -->
```python
with icp.Server("tcp://127.0.0.1:0") as server:
    server.start()
    with icp.Client(server.endpoint) as client:
        got = threading.Event()

        def on_temp(value, dropped):          # dropped: events lost before this one
            print(f"temp {value}")
            got.set()

        with client.subscribe("temp", on_temp):
            server.publish("temp", 21.5)      # to every subscriber; never waits
            got.wait(5)

        async def first_three():
            values = []
            async for value in client.events("count"):   # unsubscribes when the loop ends
                values.append(value)
                if len(values) == 3:
                    return values
```

<!-- example: docs/examples/cpp/guide.cpp#events -->
```cpp
icp::Server server("tcp://127.0.0.1:0");
server.start();
icp::Client client(server.endpoint());

std::mutex mutex;
std::condition_variable cv;
std::vector<double> temps;
icp::Subscription sub = client.subscribe<double>("temp", [&](double t, std::uint64_t dropped) {
  std::lock_guard lock(mutex);   // runs on the client's event thread
  if (dropped > 0) std::cout << dropped << " readings lost\n";   // a slow subscriber
  temps.push_back(t);
  cv.notify_all();
});

server.publish("temp", 21.5);    // to every subscriber; never waits
std::unique_lock lock(mutex);
cv.wait_for(lock, std::chrono::seconds(5), [&] { return !temps.empty(); });
// destroying 'sub' (or sub.reset()) unsubscribes
```

<!-- example: docs/examples/dotnet/Program.cs#events -->
```csharp
using var server = new IcpServer("tcp://127.0.0.1:0");
server.Start();
using var client = IcpClient.Connect(server.Endpoint!);

using var got = new ManualResetEventSlim();
using (client.Subscribe<double>("temp", (t, dropped) =>   // on the client's event thread
       {
           Console.WriteLine($"temp {t}");                 // dropped: events lost before this one
           got.Set();
       }))
{
    server.Publish("temp", 21.5);                          // to every subscriber; never waits
    got.Wait(5000);
}

// Or as a stream; leaving the loop unsubscribes:
// await foreach (double t in client.Events<double>("temp", token)) { ... }
```

| | Python | C++ | C# |
|---|---|---|---|
| Publish | `server.publish(topic, value)` | `server.publish(topic, value)` | `server.Publish(topic, value)` |
| Subscribe | `client.subscribe(topic, fn)`: a `Subscription` (`with`, `close()`) | `client.subscribe<T>(topic, fn)`: an `icp::Subscription` (destroy or `reset()`) | `client.Subscribe<T>(topic, fn)`: an `IcpSubscription` (`Dispose`) |
| As a stream | `async for v in client.events(topic)` | | `await foreach (var v in client.Events<T>(topic))` |
| Bytes | `publish_raw`, `subscribe(..., raw=True)` | `publish_raw`, `subscribe_raw` | `PublishRaw`, `SubscribeRaw` |

The callback may take the value only, or the value and `dropped`.

## Rules

- **Topics** are names like method names: 1 to 255 bytes. There are no wildcards: subscribe to
  each topic you want.
- **Callbacks** run on the client's event thread, one at a time, in order. A slow callback delays
  that client's other events, never its calls or other clients. Once unsubscribing returns, the
  callback no longer runs, so whatever it uses may be freed.
- **A slow subscriber never blocks the publisher.** The server keeps at most 1000 events (or
  16 MB) waiting for each connection, and the client as many waiting for its callbacks. Beyond
  that the oldest are dropped, and the next event of the same topic reports how many
  (`dropped`). The async streams keep at most 1000 waiting for a slow loop.
- **Events are not stored.** A client that is not connected misses them. After a lost
  connection, the client reconnects and subscribes again by itself; events published meanwhile
  are lost.
- Publishing needs a started server (`Server` objects; the one-line default server has no
  publish). A subscription needs a `Client` object.
