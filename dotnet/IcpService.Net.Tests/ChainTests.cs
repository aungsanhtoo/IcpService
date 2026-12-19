using System.Diagnostics;

namespace IcpService.Tests;

/// <summary>Call chaining (Phase 3, task 4): trace ID, hop and deadline travel with the
/// calls a handler makes, also after an await; loops stop; errors show their origin.</summary>
public class ChainTests : IDisposable
{
    private const string Arrow = " \u2190 ";

    private readonly IcpServer _server;
    private readonly string _peer;
    private int _loops;
    private readonly TaskCompletionSource<(IcpStatus Status, long Ms)> _nested =
        new(TaskCreationOptions.RunContinuationsAsynchronously);

    private static string Describe()
    {
        var chain = IcpChain.Current;
        if (chain is null) return "none";
        return $"{chain.TraceId} {chain.Hop} {(chain.Remaining is { } left ? (int)left.TotalMilliseconds : -1)}";
    }

    public ChainTests()
    {
        _server = new IcpServer("tcp://127.0.0.1:0");
        _server.Register("Here", () => Describe());
        _server.Register("Relay", () => Describe() + ";" + Icp.Call<string>(_peer!, "Here"));
        _server.Register("AsyncRelay", async () =>
        {
            string own = Describe();
            await Task.Delay(20).ConfigureAwait(false);   // resumes on a thread-pool thread
            string viaAsync = await Icp.CallAsync<string>(_peer!, "Here").ConfigureAwait(false);
            string viaSync = Icp.Call<string>(_peer!, "Here");
            return own + ";" + viaAsync + ";" + viaSync + ";" + Describe();
        });
        _server.Register("Sleep", (int ms) => { Thread.Sleep(ms); return ms; });
        _server.Register("Deadline", async () =>
        {
            var watch = Stopwatch.StartNew();
            try
            {
                await new IcpPeer(_peer!, 10000).CallAsync<int>("Sleep", 2000).ConfigureAwait(false);
                _nested.TrySetResult((IcpStatus.Ok, watch.ElapsedMilliseconds));
            }
            catch (IcpException ex)
            {
                _nested.TrySetResult((ex.Status, watch.ElapsedMilliseconds));
                throw;
            }
            return 0;
        });
        _server.Register("Loop", async () =>
        {
            Interlocked.Increment(ref _loops);
            await Task.Yield();
            return await Icp.CallAsync<int>(_peer!, "Loop").ConfigureAwait(false);
        });
        _server.Register("Detect", () => (int)Fail("model not loaded"));
        _server.Register("Inspect", async () => await Icp.CallAsync<int>(_peer!, "Detect").ConfigureAwait(false));
        _server.Start(workerThreads: 4);
        _peer = _server.Endpoint!;
    }

    private static object Fail(string message) => throw new InvalidOperationException(message);

    public void Dispose() => _server.Dispose();

    private static (string Trace, int Hop, int Left) Parse(string part)
    {
        var f = part.Split(' ');
        return (f[0], int.Parse(f[1]), int.Parse(f[2]));
    }

    [Fact]
    public void OutsideAHandlerThereIsNoChain() => Assert.Null(IcpChain.Current);

    [Fact]
    public void SyncHandlerPassesTheChainOn()
    {
        var parts = new IcpPeer(_peer, 5000).Call<string>("Relay").Split(';');
        var own = Parse(parts[0]);
        var nested = Parse(parts[1]);
        Assert.Equal(16, own.Trace.Length);
        Assert.Equal(own.Trace, nested.Trace);
        Assert.Equal((0, 1), (own.Hop, nested.Hop));
        Assert.InRange(own.Left, 1, 5000);
        Assert.InRange(nested.Left, 1, own.Left);
    }

    [Fact]
    public async Task AsyncHandlerKeepsTheChainAcrossAwait()
    {
        var parts = (await Icp.CallAsync<string>(_peer, "AsyncRelay")).Split(';');
        Assert.Equal(4, parts.Length);
        var own = Parse(parts[0]);
        foreach (var part in parts.Skip(1))
            Assert.Equal(own.Trace, Parse(part).Trace);
        Assert.Equal(new[] { 0, 1, 1, 0 }, parts.Select(p => Parse(p).Hop));
        Assert.Null(IcpChain.Current);   // the caller's own code is in no chain
    }

    [Fact]
    public async Task DeadlineCutsTheTimeoutOfNestedCalls()
    {
        var error = Assert.ThrowsAny<IcpException>(() => new IcpPeer(_peer, 500).Call<int>("Deadline"));
        Assert.Equal(IcpStatus.Timeout, error.Status);   // whichever reply came first
        var nested = await _nested.Task.WaitAsync(TimeSpan.FromSeconds(10));
        // A timeout proves the nested call was cut to the deadline: with its own 10 s it would
        // have waited for Sleep's reply (Ok after 2 s). No stopwatch: on a busy machine the
        // continuation after the timeout can wait a long time for a thread.
        Assert.Equal(IcpStatus.Timeout, nested.Status);
    }

    [Fact]
    public void LoopStopsAfterEightHops()
    {
        var error = Assert.Throws<IcpRemoteException>(() => new IcpPeer(_peer, 10000).Call<int>("Loop"));
        Assert.Contains("deeper than 8 hops", error.Message);
        Assert.Equal(9, Volatile.Read(ref _loops));
    }

    [Fact]
    public void ErrorShowsWhereItCameFrom()
    {
        var direct = Assert.Throws<IcpRemoteException>(() => Icp.Call<int>(_peer, "Detect"));
        Assert.Equal("model not loaded", direct.Message);
        var chained = Assert.Throws<IcpRemoteException>(() => Icp.Call<int>(_peer, "Inspect"));
        Assert.Equal("Inspect" + Arrow + "Detect: model not loaded", chained.Message);
    }
}
