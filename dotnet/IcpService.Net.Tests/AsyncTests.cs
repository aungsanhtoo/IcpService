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
        int overlapRunning = 0;
        server.Register("Overlap", () =>   // 1 if another Overlap call ran beside this one (waits up to 5 s)
        {
            Interlocked.Increment(ref overlapRunning);
            try
            {
                var until = Environment.TickCount64 + 5000;
                while (Volatile.Read(ref overlapRunning) < 2 && Environment.TickCount64 < until) Thread.Sleep(5);
                return Volatile.Read(ref overlapRunning) >= 2 ? 1 : 0;
            }
            finally
            {
                Thread.Sleep(50);   // let the other call see this one too
                Interlocked.Decrement(ref overlapRunning);
            }
        });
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
        // Checked on the server, not with a stopwatch: on a busy machine (CI) the thread pool
        // can delay the awaits by a second. Each Overlap call waits until the other one runs
        // beside it, so the calls only finish (with 1) if the client sent both at once.
        var a = client.CallAsync<int>("Overlap");
        Assert.False(a.IsCompleted, "CallAsync must return before the reply");   // a waits for b
        var b = client.CallAsync<int>("Overlap");
        Assert.Equal((1, 1), (await a, await b));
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
    public void TaskMethodsCannotHaveRefParameters()
    {
        Assert.Throws<ArgumentException>(() => Icp.Proxy<IAsyncWithRef>("tcp://127.0.0.1:1"));
        using var server = new IcpServer("tcp://127.0.0.1:0");
        Assert.Throws<ArgumentException>(() => server.Register<IAsyncWithRef>(null!));
    }

    // ---- asynchronous handlers (Phase 3, task 2) ----------------------------------------------

    private sealed class DeviceAsync : IDeviceAsync
    {
        public int Resets;
        public async Task<MoveResult> MoveTo(double target, double speed)
        {
            await Task.Delay(10);
            return speed <= 0 ? throw new ArgumentException("speed must be positive") : new MoveResult(0, target);
        }
        public Task<int> AddAsync(int a, int b) => Task.FromResult(a + b);
        public Task Reset()
        {
            Interlocked.Increment(ref Resets);
            return Task.CompletedTask;
        }
    }

    [Fact]
    public async Task AsyncHandlersFreeTheWorker()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        int running = 0, mostRunning = 0;
        server.Register("SlowAdd", async (int a, int b) =>   // waits (up to 5 s) until all four run at once
        {
            int now = Interlocked.Increment(ref running);
            InterlockedMax(ref mostRunning, now);
            var until = Environment.TickCount64 + 5000;
            while (Volatile.Read(ref mostRunning) < 4 && Environment.TickCount64 < until) await Task.Delay(5);
            Interlocked.Decrement(ref running);
            return a + b;
        });
        server.Register("Ping", async () => await Task.Yield());
        server.Register("Fails", async (int x) =>
        {
            await Task.Delay(1);
            return x > 0 ? throw new InvalidOperationException("failed later") : x;
        });
        server.RegisterRawAsync("RawLater", async request =>
        {
            await Task.Delay(1);
            return request.ToArray().Reverse().ToArray();
        });
        server.Start(workerThreads: 1);   // four calls run at once only if the worker is free
        using var client = IcpClient.Connect(server.Endpoint!);

        // Checked on the server, not with a stopwatch (busy CI machines delay the awaits).
        var sums = Enumerable.Range(0, 4).Select(i => client.CallAsync<int>("SlowAdd", i, 10)).ToArray();
        int[] results = await Task.WhenAll(sums);
        Assert.Equal(new[] { 10, 11, 12, 13 }, results);
        Assert.Equal(4, Volatile.Read(ref mostRunning));

        client.Call("Ping");
        var ex = Assert.Throws<IcpRemoteException>(() => client.Call<int>("Fails", 1));
        Assert.Contains("failed later", ex.Message);
        Assert.Equal(new byte[] { 3, 2, 1 }, client.CallRaw("RawLater", new byte[] { 1, 2, 3 }));
    }

    [Fact]
    public async Task AsyncInterfaceIsServed()
    {
        var device = new DeviceAsync();
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register<IDeviceAsync>(device);
        server.Start(workerThreads: 1);
        var proxy = Icp.Proxy<IDeviceAsync>(server.Endpoint!);
        Assert.Equal(new MoveResult(0, 2.5), await proxy.MoveTo(2.5, 1));
        Assert.Equal(7, await proxy.AddAsync(3, 4));
        await proxy.Reset();
        Assert.Equal(1, device.Resets);
        var ex = await Assert.ThrowsAsync<IcpRemoteException>(() => proxy.MoveTo(1, 0));
        Assert.Contains("speed must be positive", ex.Message);
    }

    /// <summary>A -> B -> A with one worker on A (report Section 25.4): A's handler awaits B,
    /// B calls back into A; A's worker is free while A's handler waits.</summary>
    [Fact]
    public async Task ChainCallsBackIntoTheCaller()
    {
        using var a = new IcpServer("tcp://127.0.0.1:0");
        using var b = new IcpServer("tcp://127.0.0.1:0");
        string? aEndpoint = null, bEndpoint = null;
        a.Register("Inner", (int x) => x + 1);
        a.Register("Outer", async (int x) => 10 * await Icp.CallAsync<int>(bEndpoint!, "Middle", x));
        b.Register("Middle", (int x) => Icp.Call<int>(aEndpoint!, "Inner", x * 2));
        a.Start(workerThreads: 1);
        b.Start(workerThreads: 1);
        (aEndpoint, bEndpoint) = (a.Endpoint, b.Endpoint);
        Assert.Equal(110, await Icp.CallAsync<int>(aEndpoint!, "Outer", 5));
    }

    private static void InterlockedMax(ref int target, int value)
    {
        int current;
        while (value > (current = Volatile.Read(ref target)) &&
               Interlocked.CompareExchange(ref target, value, current) != current)
        {
        }
    }
}
