using System.Text;

namespace IcpService.Tests;

/// <summary>Level 2: IcpServer and IcpClient over the C interface.</summary>
public class ServerClientTests
{
    private static byte[] Utf8(string s) => Encoding.UTF8.GetBytes(s);

    private static IcpServer StartEcho(string endpoint = "tcp://127.0.0.1:0", string? token = null)
    {
        var server = new IcpServer(endpoint, token);
        server.Register("Echo", req => req.ToArray());
        server.Start();
        return server;
    }

    [Fact]
    public void EchoOverTcp()
    {
        using var server = StartEcho();
        Assert.StartsWith("tcp://127.0.0.1:", server.Endpoint);
        Assert.DoesNotContain(":0", server.Endpoint!.Substring(6));

        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Equal(Utf8("hello"), client.Call("Echo", Utf8("hello")));
        Assert.Empty(client.Call("Echo", ReadOnlySpan<byte>.Empty));
    }

    [Fact]
    public void EchoOverNamedPipe()
    {
        if (!OperatingSystem.IsWindows())
        {
            var error = Assert.Throws<IcpException>(() => new IcpServer("pipe://IcpService.NetTests.Linux"));
            Assert.Equal(IcpStatus.InvalidArgument, error.Status);
            return;
        }
        string endpoint = $"pipe://IcpService.NetTests.{Environment.ProcessId}.{Guid.NewGuid():N}";
        using var server = StartEcho(endpoint);
        using var client = IcpClient.Connect(endpoint);
        Assert.Equal(Utf8("pipe"), client.Call("Echo", Utf8("pipe")));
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
        var error = Assert.Throws<IcpException>(() => client.Call("Missing", Utf8("x")));
        Assert.Equal(IcpStatus.NotFound, error.Status);
        Assert.Contains("Missing", error.Message);
    }

    [Fact]
    public void HandlerExceptionBecomesRemoteError()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Fail", _ => throw new InvalidOperationException("sensor not ready"));
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpRemoteException>(() => client.Call("Fail", Utf8("x")));
        Assert.Equal(IcpStatus.Remote, error.Status);
        Assert.Contains("sensor not ready", error.Message);

        // The connection stays usable after a remote error.
        Assert.Throws<IcpRemoteException>(() => client.Call("Fail", Utf8("y")));
    }

    [Fact]
    public void NullReplyIsEmptyResult()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Void", _ => null);
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Empty(client.Call("Void", Utf8("x")));
    }

    [Fact]
    public void RegisteringTwiceThrows()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Echo", req => req.ToArray());
        Assert.Throws<IcpException>(() => server.Register("Echo", req => req.ToArray()));
    }

    [Fact]
    public void WrongTokenThrowsAuth()
    {
        using var server = StartEcho(token: "secret");
        var error = Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, "wrong"));
        Assert.Equal(IcpStatus.Auth, error.Status);

        using var client = IcpClient.Connect(server.Endpoint!, "secret");
        Assert.Equal(Utf8("ok"), client.Call("Echo", Utf8("ok")));
    }

    [Fact]
    public void SlowHandlerThrowsTimeout()
    {
        using var release = new ManualResetEventSlim();
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Slow", _ => { release.Wait(5000); return null; });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpException>(() => client.Call("Slow", Utf8("x"), timeoutMs: 100));
        Assert.Equal(IcpStatus.Timeout, error.Status);
        release.Set();
    }

    [Fact]
    public void NotifyReachesHandler()
    {
        using var received = new ManualResetEventSlim();
        byte[]? payload = null;
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Event", req => { payload = req.ToArray(); received.Set(); return null; });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        client.Notify("Event", Utf8("fired"));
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
        var error = Assert.Throws<IcpException>(() => client.Call("Echo", Utf8("x"), timeoutMs: 2000));
        Assert.Equal(IcpStatus.Disconnected, error.Status);
    }

    [Fact]
    public void StopInsideOwnHandlerThrowsState()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        IcpStatus? seen = null;
        server.Register("StopMe", _ =>
        {
            try { server.Stop(); }
            catch (IcpException ex) { seen = ex.Status; }
            return null;
        });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        client.Call("StopMe", Utf8("x"));
        Assert.Equal(IcpStatus.State, seen);
    }

    [Fact]
    public void DisposeInsideOwnHandlerIsSafe()
    {
        var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Quit", _ => { server.Dispose(); return Utf8("bye"); });
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Equal(Utf8("bye"), client.Call("Quit", Utf8("x")));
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
        Assert.Throws<ObjectDisposedException>(() => client.Call("Echo", Utf8("x")));
        Assert.Throws<ObjectDisposedException>(() => server.Register("Other", _ => null));
    }

    [Fact]
    public void ConcurrentCallsOnOneClient()
    {
        using var busy = new IcpServer("tcp://127.0.0.1:0");
        busy.Register("Echo", req => req.ToArray());
        busy.Start(workerThreads: 4);
        using var client = IcpClient.Connect(busy.Endpoint!);

        Parallel.For(0, 8, t =>
        {
            for (int i = 0; i < 200; i++)
            {
                var message = Utf8($"{t}:{i}");
                Assert.Equal(message, client.Call("Echo", message));
            }
        });
    }

    [Fact]
    public void HandlersSurviveGarbageCollection()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        int calls = 0;
        // The lambda is referenced only by the native server through its GC handle.
        server.Register("Count", _ => BitConverter.GetBytes(Interlocked.Increment(ref calls)));
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);
        for (int i = 1; i <= 50; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
            Assert.Equal(i, BitConverter.ToInt32(client.Call("Count", [1])));
        }
    }

    [Fact]
    public void LargePayloadRoundTrips()
    {
        using var server = StartEcho();
        using var client = IcpClient.Connect(server.Endpoint!);
        var big = new byte[4 * 1024 * 1024];
        new Random(42).NextBytes(big);
        Assert.Equal(big, client.Call("Echo", big, timeoutMs: 20000));
    }
}
