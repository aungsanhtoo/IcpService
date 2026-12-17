using System.Text;

namespace IcpService.Tests;

/// <summary>Starts the process-wide default server once for all one-line tests.</summary>
public sealed class DefaultServerFixture
{
    public DefaultServerFixture()
    {
        Icp.ServeRaw("Upper", req => Encoding.UTF8.GetBytes(Encoding.UTF8.GetString(req).ToUpperInvariant()));
        Icp.Listen("tcp://127.0.0.1:0");
        Endpoint = Icp.ListenEndpoint!;
    }

    public string Endpoint { get; }
}

[CollectionDefinition("DefaultServer")]
public sealed class DefaultServerCollection : ICollectionFixture<DefaultServerFixture>;

/// <summary>Level 3: Icp.CallRaw, Icp.ServeRaw, Icp.Listen. Icp.Shutdown is once per process
/// and is not tested here.</summary>
[Collection("DefaultServer")]
public class OneLineTests(DefaultServerFixture fixture)
{
    private static byte[] Utf8(string s) => Encoding.UTF8.GetBytes(s);

    [Fact]
    public void ListenEndpointHasAPort()
    {
        Assert.StartsWith("tcp://127.0.0.1:", fixture.Endpoint);
        Assert.False(fixture.Endpoint.EndsWith(":0", StringComparison.Ordinal));
    }

    [Fact]
    public void MethodServedBeforeListen()
    {
        Assert.Equal(Utf8("ABC"), Icp.CallRaw(fixture.Endpoint, "Upper", Utf8("abc")));
    }

    [Fact]
    public void MethodServedAfterListen()
    {
        Icp.ServeRaw("Reverse", req => req.ToArray().Reverse().ToArray());
        Assert.Equal(Utf8("cba"), Icp.CallRaw(fixture.Endpoint, "Reverse", Utf8("abc")));
    }

    [Fact]
    public void ServingANameTwiceThrows()
    {
        Icp.ServeRaw("Once", _ => null);
        Assert.Throws<IcpException>(() => Icp.ServeRaw("Once", _ => null));
    }

    [Fact]
    public void SecondListenThrows()
    {
        Assert.Throws<IcpException>(() => Icp.Listen("tcp://127.0.0.1:0"));
    }

    [Fact]
    public void RemoteErrorKeepsItsText()
    {
        Icp.ServeRaw("Broken", _ => throw new ArgumentException("bad channel 7"));
        var error = Assert.Throws<IcpRemoteException>(() => Icp.CallRaw(fixture.Endpoint, "Broken", Utf8("x")));
        Assert.Contains("bad channel 7", error.Message);
    }

    [Fact]
    public void UnknownMethodThrowsNotFound()
    {
        var error = Assert.Throws<IcpException>(() => Icp.CallRaw(fixture.Endpoint, "Nope", Utf8("x")));
        Assert.Equal(IcpStatus.NotFound, error.Status);
        Assert.Contains("Nope", error.Message);
    }

    [Fact]
    public void PeerNameNeedsConfiguration()
    {
        var error = Assert.Throws<IcpException>(() => Icp.CallRaw("pc-b", "Upper", Utf8("x")));
        Assert.Equal(IcpStatus.NotFound, error.Status);
    }

    [Fact]
    public void ConfigureIsNotAvailableYet()
    {
        var error = Assert.Throws<IcpException>(() => Icp.Configure("peers.toml"));
        Assert.Equal(IcpStatus.State, error.Status);
    }

    [Fact]
    public void CallToClosedPortThrowsDisconnected()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Start();
        string endpoint = server.Endpoint!;
        server.Dispose();
        var error = Assert.Throws<IcpException>(() => Icp.CallRaw(endpoint, "Upper", Utf8("x"), timeoutMs: 5000));
        Assert.True(error.Status is IcpStatus.Disconnected or IcpStatus.Timeout, error.Status.ToString());
    }

    [Fact]
    public void OneLineCallToALevel2Server()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw("Len", req => BitConverter.GetBytes(req.Length));
        server.Start();
        Assert.Equal(5, BitConverter.ToInt32(Icp.CallRaw(server.Endpoint!, "Len", Utf8("hello"))));
    }

    [Fact]
    public void ManyThreadsShareThePool()
    {
        Parallel.For(0, 8, t =>
        {
            for (int i = 0; i < 100; i++)
                Assert.Equal(Utf8($"T{t}-{i}"), Icp.CallRaw(fixture.Endpoint, "Upper", Utf8($"t{t}-{i}")));
        });
    }

    [Fact]
    public void ServiceOnTheDefaultServer()
    {
        Icp.Serve<IDevice>(new Device());
        var proxy = Icp.Proxy<IDevice>(fixture.Endpoint);
        Assert.Equal(9, proxy.Add(4, 5));
        double gain = 2;
        Assert.Equal(400, proxy.Measure(2, ref gain, out var unit));
        Assert.Equal("mV", unit);
    }

    [Fact]
    public void SetLoggerAcceptsAndClears()
    {
        Icp.SetLogger((_, _) => { }, IcpLogLevel.Debug);
        Icp.SetLogger(null);
    }
}
