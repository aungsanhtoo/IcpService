# Security

IcpService 1.0 is built for one PC and a trusted local network. What protects a server:

| Endpoint | Who can connect |
|---|---|
| `tcp://127.0.0.1:port` | Programs on this PC |
| `tcp://0.0.0.0:port` or an address | Any PC that reaches the port: always set a token, and a firewall rule |
| `pipe://Name` (Windows) | Programs on this PC running as the server's user (or SYSTEM), plus accounts you admit |

## Tokens

A server created with a token accepts only clients that present the same token; others get
`AUTH` before any method runs. The token is a shared secret, compared in constant time.

<!-- example: docs/examples/python/guide.py#token -->
```python
with icp.Server("tcp://127.0.0.1:0", token="s3cret") as server:
    server.register("Add", lambda a, b: a + b)
    server.start()
    with icp.Client(server.endpoint, token="s3cret") as client:
        print(client.call("Add", 1, 2))  # 3
    try:
        icp.Client(server.endpoint, token="wrong")
    except icp.IcpError as e:
        print(e.status.name)             # AUTH
```

<!-- example: docs/examples/cpp/guide.cpp#token -->
```cpp
icp::Server server("tcp://127.0.0.1:0", "s3cret");   // every client must present the token
server.on("Add", [](int a, int b) { return a + b; });
server.start();
icp::Client client(server.endpoint(), "s3cret");
std::cout << client.call<int>("Add", 1, 2) << "\n";   // 3
```

<!-- example: docs/examples/dotnet/Program.cs#token -->
```csharp
using var server = new IcpServer("tcp://127.0.0.1:0", "s3cret");   // every client must present it
server.Register("Add", (int a, int b) => a + b);
server.Start();
using var client = IcpClient.Connect(server.Endpoint!, "s3cret");
Console.WriteLine(client.Call<int>("Add", 1, 2));   // 3
```

The one-line default server (`listen`) takes no token in 1.0: listen on `127.0.0.1` with it,
and use a `Server` object with a token to accept other PCs.

**`tcp://` traffic is not encrypted**, and the token travels in the clear: on a network, use it
only where the network itself is trusted (a machine network behind a firewall). Between PCs, use
`tls://` (version 1.1): encrypted, and both sides prove who they are with a certificate of your
own CA. [Certificates](certificates.md) sets them up.

## Named pipes

A `pipe://` server is reachable from this PC only (remote clients are refused), and by default
only by the Windows user it runs as, and SYSTEM. Clients identify themselves to the server but
can never be impersonated by it. A server cannot start on a pipe name that another program
already owns.

To admit other accounts, for example a service running as another user, list them before
starting the server:

```python
server = icp.Server("pipe://Plant.Motion")
server.set_pipe_access(r"BUILTIN\Users;CONTOSO\svc-inspect")   # names or SIDs, ';'-separated
server.start()
```

```cpp
icp::Server server("pipe://Plant.Motion");
server.set_pipe_access("BUILTIN\\Users;CONTOSO\\svc-inspect");
server.start();
```

```csharp
var server = new IcpServer("pipe://Plant.Motion");
server.SetPipeAccess(@"BUILTIN\Users;CONTOSO\svc-inspect");
server.Start();
```

Listed accounts may connect as clients but cannot create instances of the pipe, so they cannot
pose as the server. Unknown names fail at once. A string starting with `D:` is a complete DACL
(SDDL) that replaces the default; you are then responsible for it. A token, if set, is still
required.

## Handlers

Everything a handler receives comes from the network: check arguments as you would for any
input. The library limits what a client can make a server hold: request and reply size (64 MB),
requests waiting (10000 or 256 MB, beyond that `BUSY`), events waiting per connection (1000 or
16 MB), and connections that never finish their handshake (closed after 5 s).
