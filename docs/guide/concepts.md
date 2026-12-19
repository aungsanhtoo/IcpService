# Concepts

## Servers, clients and endpoints

A **server** listens on one **endpoint** and runs a **handler** for each request it receives,
on one of its worker threads. A **client** connects to an endpoint and calls methods by name.

| Endpoint | Meaning |
|---|---|
| `tcp://127.0.0.1:5555` | TCP, this PC only |
| `tcp://0.0.0.0:5555` | TCP, other PCs too: use a token (see [Security](security.md)) |
| `tcp://127.0.0.1:0` | A free port, chosen when the server starts; read the actual endpoint from the server |
| `pipe://Name` | A Windows named pipe: this PC, and only the server's own user unless you admit others |

Each binding has three levels; use the highest that fits:

| Level | Server | Client | Use it for |
|---|---|---|---|
| One-line | `serve` + `listen` (one default server per process) | `call(peer, method, args...)` with a pool of connections | Most programs |
| Objects | `Server` (any number, each with its own endpoint, token and workers) | `Client` (one connection, reconnects by itself) | Several endpoints, tokens, events, pipe access |
| Bytes | `serve_raw` / `register_raw` | `call_raw` | Your own serialization |

| | Python | C++ | C# |
|---|---|---|---|
| Server object | `icp.Server(endpoint, token)` | `icp::Server(endpoint, token)` | `new IcpServer(endpoint, token)` |
| Register | `server.register("Add", fn)` | `server.on("Add", fn)` | `server.Register("Add", fn)` |
| Client object | `icp.Client(endpoint, token)` | `icp::Client(endpoint, token)` | `IcpClient.Connect(endpoint, token)` |
| Call | `client.call("Add", 2, 3)` | `client.call<int>("Add", 2, 3)` | `client.Call<int>("Add", 2, 3)` |

## Values

Arguments and results are MessagePack values, the same in every language:

| MessagePack | Python | C++ | C# |
|---|---|---|---|
| nil | `None` | `void` result | `null` |
| bool, integer, float | `bool`, `int`, `float` | `bool`, `int`, `std::int64_t`, `double` ... | `bool`, `int`, `long`, `double` ... |
| string, binary | `str`, `bytes` | `std::string`, `icp::bytes` | `string`, `byte[]` |
| array | `list` (`tuple` when sending) | `std::vector<T>` | `T[]`, `List<T>` |
| map | `dict` | `std::map<K, V>`, structs with `MSGPACK_DEFINE_MAP` | `Dictionary<K, V>`, `[MessagePackObject]` classes with string keys |

A struct crosses languages as a map with the same keys, for example `{"x": 1.5, "kind": "scratch"}`.

## Typed methods

A plain call matches arguments by position only. A **typed method** is declared once with a name,
a version and its parameters, each **in**, **out** or **in/out**. Caller and server compute a
signature hash from the declaration, and the server refuses a call whose hash differs, so a
change of signature fails clearly instead of misreading arguments; versions 1 and 2 of a method
can be served side by side. Out and in/out values come back to the caller.

**Python**: a stub declares the method; out values come back after the result, as a tuple.

<!-- example: docs/examples/python/guide.py#typed -->
```python
@icp.method(version=1)
def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

@icp.serve(Measure)
def measure(channel, gain):          # in and in/out values come in ...
    return 100 * channel, gain * 2, "mV"   # ... result, then in/out and out values go out

value, gain, unit = Measure.call(ENDPOINT, 1, 1.5)   # (100, 3.0, 'mV')
```

**C++**: an `icp::Method` declares it; in/out and out parameters are references.

<!-- example: docs/examples/cpp/guide.cpp#typed-definition -->
```cpp
// int Measure(int channel, ref double gain, out string unit), shared by caller and server
const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> Measure{
    "Measure", 1, {"channel", "gain", "unit"}};
```

<!-- example: docs/examples/cpp/guide.cpp#typed -->
```cpp
icp::serve(Measure, [](int channel, double& gain, std::string& unit) {
  gain *= 2;      // in/out: the caller sees the new value
  unit = "mV";    // out
  return 100 * channel;
});

double gain = 1.5;
std::string unit;
const int value = Measure.call(endpoint, 1, gain, unit);   // 100, gain 3.0, unit "mV"
```

**C#**: an interface declares the methods; `ref` is in/out, `out` is out. A proxy implements the
interface by calling the server.

<!-- example: docs/examples/dotnet/Program.cs#typed-interface -->
```csharp
public interface IDevice
{
    int Measure(int channel, ref double gain, out string unit);
}

public sealed class Device : IDevice
{
    public int Measure(int channel, ref double gain, out string unit)
    {
        gain *= 2;      // ref: the caller sees the new value
        unit = "mV";    // out
        return 100 * channel;
    }
}
```

<!-- example: docs/examples/dotnet/Program.cs#typed -->
```csharp
Icp.Serve<IDevice>(new Device());                    // every method of the interface

IDevice device = Icp.Proxy<IDevice>(endpoint);       // calls go to the server
double gain = 1.5;
int value = device.Measure(1, ref gain, out string unit);   // 100, gain 3.0, unit "mV"
```

The same interfaces exist in Python (`@icp.interface` classes, `icp.proxy(Device, peer)`) and C++
(structs of `icp::Method`, bound to a peer with `Method::bind(peer)`).

## Generated code

A service can be defined once in a TOML file and generated for all three languages with
`tools/icpgen.py`; the generated code holds the typed methods, structs and proxies, so the three
always agree. See [`idl/README.md`](../../idl/README.md) and the
[samples](../../samples/README.md), which use one definition (`idl/device.toml`) for servers and
clients in all three languages.
