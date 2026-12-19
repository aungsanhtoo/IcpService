using System.Text;

namespace IcpService.Tests;

/// <summary>Level 2: IcpServer and IcpClient over the C interface.</summary>
public class ServerClientTests
{
    private static byte[] Utf8(string s) => Encoding.UTF8.GetBytes(s);

    private static IcpServer StartEcho(string endpoint = "tcp://127.0.0.1:0", string? token = null)
    {
        var server = new IcpServer(endpoint, token);
        server.RegisterRaw("Echo", req => req.ToArray());
        server.Start();
        return server;
    }

    [Fact]
    public void SetHeartbeatChecksItsArguments()
    {
        var error = Assert.Throws<IcpException>(() => Icp.SetHeartbeat(3000, 1000));
        Assert.Equal(IcpStatus.InvalidArgument, error.Status);
        Assert.Throws<IcpException>(() => Icp.SetHeartbeat(0, 3000));
        Icp.SetHeartbeat(1000, 3000);   // the default
    }

    [Fact]
    public void ClientConnectsAgainAfterTheServerRestarted()
    {
        var server = StartEcho();
        string endpoint = server.Endpoint!;
        using var client = IcpClient.Connect(endpoint);
        Assert.Equal(Utf8("a"), client.CallRaw("Echo", Utf8("a")));

        server.Dispose();   // the connection closes
        var error = Assert.Throws<IcpException>(() => client.CallRaw("Echo", Utf8("b"), timeoutMs: 500));
        Assert.Contains(error.Status, new[] { IcpStatus.Disconnected, IcpStatus.Timeout });   // refused, or retried past the timeout on Windows

        // A new server on the same endpoint: the same client connects again.
        IcpServer? again = null;
        for (int attempt = 0; attempt < 50 && again is null; attempt++)
        {
            try { again = StartEcho(endpoint); }
            catch (IcpException) { Thread.Sleep(50); }   // port not free yet
        }
        Assert.NotNull(again);
        using (again)
            Assert.Equal(Utf8("c"), client.CallRaw("Echo", Utf8("c")));
    }

    [Fact]
    public void EchoOverTcp()
    {
        using var server = StartEcho();
        Assert.StartsWith("tcp://127.0.0.1:", server.Endpoint);
        Assert.DoesNotContain(":0", server.Endpoint!.Substring(6));

        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Equal(Utf8("hello"), client.CallRaw("Echo", Utf8("hello")));
        Assert.Empty(client.CallRaw("Echo", ReadOnlySpan<byte>.Empty));
    }

    [Fact]
    public void EchoOverNamedPipe()
    {
        if (!OperatingSystem.IsWindows())
        {
            // Named pipes are Windows only (until Phase 6): the server refuses them when created.
            var error = Assert.Throws<IcpException>(() => new IcpServer("pipe://IcpService.NetTests.Linux"));
            Assert.Equal(IcpStatus.InvalidArgument, error.Status);
            return;
        }
        string endpoint = $"pipe://IcpService.NetTests.{Environment.ProcessId}.{Guid.NewGuid():N}";
        using var server = StartEcho(endpoint);
        using var client = IcpClient.Connect(endpoint);
        Assert.Equal(Utf8("pipe"), client.CallRaw("Echo", Utf8("pipe")));
    }

    [Fact]
    public void PipeAccess()
    {
        using (var tcp = new IcpServer("tcp://127.0.0.1:0"))
            Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => tcp.SetPipeAccess("Users")).Status);
        if (!OperatingSystem.IsWindows()) return;
        string endpoint = $"pipe://IcpService.NetTests.{Environment.ProcessId}.{Guid.NewGuid():N}";
        using var server = new IcpServer(endpoint);
        Assert.Equal(IcpStatus.InvalidArgument,
                     Assert.Throws<IcpException>(() => server.SetPipeAccess("NoSuchAccount.IcpService.Test")).Status);
        server.SetPipeAccess(@"BUILTIN\Users");
        server.RegisterRaw("Echo", req => req.ToArray());
        server.Start();
        Assert.Equal(IcpStatus.State, Assert.Throws<IcpException>(() => server.SetPipeAccess(null)).Status);
        using var client = IcpClient.Connect(endpoint);
        Assert.Equal(Utf8("pipe"), client.CallRaw("Echo", Utf8("pipe")));
    }

    [Fact]
    public void EndpointIsNullBeforeStart()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        Assert.Null(server.Endpoint);
    }

    [Fact]
    public void BadEndpointThrowsInvalidArgument()
    {
        var error = Assert.Throws<IcpException>(() => new IcpServer("udp://nowhere"));
        Assert.Equal(IcpStatus.InvalidArgument, error.Status);
        Assert.NotEmpty(error.Message);
    }

    [Fact]
    public void UnknownMethodThrowsNotFound()
    {
        using var server = StartEcho();
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpException>(() => client.CallRaw("Missing", Utf8("x")));
        Assert.Equal(IcpStatus.NotFound, error.Status);
        Assert.Contains("Missing", error.Message);
    }

    [Fact]
    public void HandlerExceptionBecomesRemoteError()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Fail", _ => throw new InvalidOperationException("sensor not ready"));
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpRemoteException>(() => client.CallRaw("Fail", Utf8("x")));
        Assert.Equal(IcpStatus.Remote, error.Status);
        Assert.Contains("sensor not ready", error.Message);

        // The connection stays usable after a remote error.
        Assert.Throws<IcpRemoteException>(() => client.CallRaw("Fail", Utf8("y")));
    }

    [Fact]
    public void NullReplyIsEmptyResult()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Void", _ => null);
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Empty(client.CallRaw("Void", Utf8("x")));
    }

    [Fact]
    public void RegisteringTwiceThrows()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Echo", req => req.ToArray());
        Assert.Throws<IcpException>(() => server.RegisterRaw("Echo", req => req.ToArray()));
    }

    [Fact]
    public void WrongTokenThrowsAuth()
    {
        using var server = StartEcho(token: "secret");
        var error = Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, "wrong"));
        Assert.Equal(IcpStatus.Auth, error.Status);

        using var client = IcpClient.Connect(server.Endpoint!, "secret");
        Assert.Equal(Utf8("ok"), client.CallRaw("Echo", Utf8("ok")));
    }

    [Fact]
    public void SlowHandlerThrowsTimeout()
    {
        using var release = new ManualResetEventSlim();
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Slow", _ => { release.Wait(5000); return null; });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpException>(() => client.CallRaw("Slow", Utf8("x"), timeoutMs: 100));
        Assert.Equal(IcpStatus.Timeout, error.Status);
        release.Set();
    }

    [Fact]
    public void NotifyReachesHandler()
    {
        using var received = new ManualResetEventSlim();
        byte[]? payload = null;
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Event", req => { payload = req.ToArray(); received.Set(); return null; });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        client.NotifyRaw("Event", Utf8("fired"));
        Assert.True(received.Wait(5000));
        Assert.Equal(Utf8("fired"), payload);
    }

    [Fact]
    public void StoppedServerDisconnectsClient()
    {
        using var server = StartEcho();
        using var client = IcpClient.Connect(server.Endpoint!);
        server.Stop();
        server.Stop();   // idempotent
        // The call tries to connect again. Nothing listens: refused at once on Linux; on
        // Windows a refused connect is retried for about 2 s, so the call may time out first.
        var error = Assert.Throws<IcpException>(() => client.CallRaw("Echo", Utf8("x"), timeoutMs: 2000));
        Assert.Contains(error.Status, new[] { IcpStatus.Disconnected, IcpStatus.Timeout });
    }

    [Fact]
    public void StopInsideOwnHandlerThrowsState()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        IcpStatus? seen = null;
        server.RegisterRaw("StopMe", _ =>
        {
            try { server.Stop(); }
            catch (IcpException ex) { seen = ex.Status; }
            return null;
        });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        client.CallRaw("StopMe", Utf8("x"));
        Assert.Equal(IcpStatus.State, seen);
    }

    [Fact]
    public void DisposeInsideOwnHandlerIsSafe()
    {
        var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Quit", _ => { server.Dispose(); return Utf8("bye"); });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        // Connections close as the server goes: the reply may or may not arrive
        // (as in the native test Rpc.StopFromHandlerIsRefusedDestroyIsDeferred).
        try { Assert.Equal(Utf8("bye"), client.CallRaw("Quit", Utf8("x"))); }
        catch (IcpException ex) { Assert.Equal(IcpStatus.Disconnected, ex.Status); }
        Assert.Throws<ObjectDisposedException>(() => server.Start());
    }

    [Fact]
    public void UseAfterDisposeThrowsObjectDisposed()
    {
        var server = StartEcho();
        var client = IcpClient.Connect(server.Endpoint!);
        client.Dispose();
        server.Dispose();
        server.Dispose();   // idempotent
        Assert.Throws<ObjectDisposedException>(() => client.CallRaw("Echo", Utf8("x")));
        Assert.Throws<ObjectDisposedException>(() => server.RegisterRaw("Other", _ => null));
    }

    [Fact]
    public void ConcurrentCallsOnOneClient()
    {
        using var busy = new IcpServer("tcp://127.0.0.1:0");
        busy.RegisterRaw("Echo", req => req.ToArray());
        busy.Start(workerThreads: 4);
        using var client = IcpClient.Connect(busy.Endpoint!);

        Parallel.For(0, 8, t =>
        {
            for (int i = 0; i < 200; i++)
            {
                var message = Utf8($"{t}:{i}");
                Assert.Equal(message, client.CallRaw("Echo", message));
            }
        });
    }

    [Fact]
    public void HandlersSurviveGarbageCollection()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        int calls = 0;
        // The lambda is referenced only by the native server through its GC handle.
        server.RegisterRaw("Count", _ => BitConverter.GetBytes(Interlocked.Increment(ref calls)));
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        for (int i = 1; i <= 50; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
            Assert.Equal(i, BitConverter.ToInt32(client.CallRaw("Count", [1])));
        }
    }

    [Fact]
    public void LargePayloadRoundTrips()
    {
        using var server = StartEcho();
        using var client = IcpClient.Connect(server.Endpoint!);
        var big = new byte[4 * 1024 * 1024];
        new Random(42).NextBytes(big);
        Assert.Equal(big, client.CallRaw("Echo", big, timeoutMs: 20000));
    }
}
