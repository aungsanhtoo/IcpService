using System.Diagnostics;
using MessagePack;

namespace IcpService.Tests;

/// <summary>The asynchronous counterpart of <see cref="IDevice"/>: same wire names and
/// signatures, Task results (Phase 3, task 1).</summary>
public interface IDeviceAsync
{
    Task<MoveResult> MoveTo(double target, double speed);
    [IcpMethod("Sum")] Task<int> AddAsync(int a, int b);
    Task Reset();
}

public interface IAsyncWithRef
{
    Task<int> Measure(int channel, ref double gain);
}

/// <summary>Asynchronous calls: CallAsync, CallRawAsync and proxy methods returning Task.</summary>
public class AsyncTests
{
    private static IcpServer StartServer()
    {
        var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Add", (int a, int b) => a + b);
        server.Register("Sleep", (int ms) => { Thread.Sleep(ms); return ms; });
        server.Register("Fail", (int x) => x > 0 ? throw new InvalidOperationException("sensor 3 is offline") : x);
        server.Register<IDevice>(new Device());
        server.Start(workerThreads: 4);
        return server;
    }

    [Fact]
    public async Task OneLineCallsAsync()
    {
        using var server = StartServer();
        string peer = server.Endpoint!;
        var sums = Enumerable.Range(0, 50).Select(i => Icp.CallAsync<int>(peer, "Add", i, 1000)).ToArray();
        Assert.Equal(Enumerable.Range(1000, 50), await Task.WhenAll(sums));
        await Icp.CallAsync(peer, "Add", 1, 2);
        Assert.Equal(42, await new IcpPeer(peer, 2000).CallAsync<int>("Add", 40, 2));
        byte[] raw = await Icp.CallRawAsync(peer, "Add", MessagePackSerializer.Serialize(new object[] { 1, 2 }));
        Assert.Equal(3, MessagePackSerializer.Deserialize<int>(raw));
    }

    [Fact]
    public async Task ClientCallsRunAtTheSameTime()
    {
        using var server = StartServer();
        using var client = IcpClient.Connect(server.Endpoint!);
        var watch = Stopwatch.StartNew();
        var a = client.CallAsync<int>("Sleep", 200);
        var b = client.CallAsync<int>("Sleep", 200);
        Assert.True(watch.ElapsedMilliseconds < 100, "CallAsync must return before the reply");
        Assert.Equal(400, (await a) + (await b));
        Assert.True(watch.ElapsedMilliseconds < 380, $"took {watch.ElapsedMilliseconds} ms");
    }

    [Fact]
    public async Task ErrorsComeFromTheTask()
    {
        using var server = StartServer();
        string peer = server.Endpoint!;
        var remote = await Assert.ThrowsAsync<IcpRemoteException>(() => Icp.CallAsync<int>(peer, "Fail", 1));
        Assert.Contains("sensor 3 is offline", remote.Message);
        var missing = await Assert.ThrowsAsync<IcpException>(() => Icp.CallAsync<int>(peer, "Missing"));
        Assert.Equal(IcpStatus.NotFound, missing.Status);
        var badPeer = await Assert.ThrowsAsync<IcpException>(() => Icp.CallAsync<int>("pc-b", "Add", 1, 2));
        Assert.Equal(IcpStatus.NotFound, badPeer.Status);

        using var client = IcpClient.Connect(peer);
        client.TimeoutMs = 50;
        var timeout = await Assert.ThrowsAsync<IcpException>(() => client.CallAsync<int>("Sleep", 300));
        Assert.Equal(IcpStatus.Timeout, timeout.Status);
    }

    [Fact]
    public async Task DisposeCompletesRunningCalls()
    {
        using var server = StartServer();
        var client = IcpClient.Connect(server.Endpoint!);
        client.TimeoutMs = -1;
        var call = client.CallAsync<int>("Sleep", 500);
        client.Dispose();
        var ex = await Assert.ThrowsAsync<IcpException>(() => call);
        Assert.Equal(IcpStatus.Disconnected, ex.Status);
    }

    [Fact]
    public async Task ProxyMethodsReturningTask()
    {
        using var server = StartServer();
        var device = Icp.Proxy<IDeviceAsync>(server.Endpoint!);
        // The server serves the synchronous IDevice: the signatures of the Task methods agree,
        // or the server would refuse the calls.
        Assert.Equal(new MoveResult(0, 4.5), await device.MoveTo(4.5, 1));
        Assert.Equal(5, await device.AddAsync(2, 3));
        await device.Reset();

        using var client = IcpClient.Connect(server.Endpoint!);
        Assert.Equal(9, await Icp.Proxy<IDeviceAsync>(client).AddAsync(4, 5));
    }

    [Fact]
    public void TaskMethodsCannotHaveRefParametersOrBeServed()
    {
        Assert.Throws<ArgumentException>(() => Icp.Proxy<IAsyncWithRef>("tcp://127.0.0.1:1"));
        using var server = new IcpServer("tcp://127.0.0.1:0");
        var ex = Assert.Throws<ArgumentException>(() => server.Register<IDeviceAsync>(new DeviceAsync()));
        Assert.Contains("task 2", ex.Message);
    }

    private sealed class DeviceAsync : IDeviceAsync
    {
        public Task<MoveResult> MoveTo(double target, double speed) => Task.FromResult(new MoveResult(0, target));
        public Task<int> AddAsync(int a, int b) => Task.FromResult(a + b);
        public Task Reset() => Task.CompletedTask;
    }
}
