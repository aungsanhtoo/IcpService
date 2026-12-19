using System.Diagnostics;

namespace IcpService.Tests;

/// <summary>Cancellation (Phase 3, task 5): a CancellationToken ends a call and tells the
/// server; handlers see it through IcpChain.Current, also after an await.</summary>
public class CancelTests : IDisposable
{
    private readonly IcpServer _server;
    private readonly string _peer;
    private int _runs;
    private readonly TaskCompletionSource _started = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private readonly TaskCompletionSource<long> _sawCancel = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private readonly Stopwatch _watch = Stopwatch.StartNew();

    public CancelTests()
    {
        _server = new IcpServer("tcp://127.0.0.1:0");
        _server.Register("Wait", async () =>
        {
            Interlocked.Increment(ref _runs);
            var token = IcpChain.Current!.CancellationToken;
            _started.TrySetResult();
            try
            {
                await Task.Delay(5000, token).ConfigureAwait(false);
                return 0;
            }
            catch (OperationCanceledException)
            {
                _sawCancel.TrySetResult(_watch.ElapsedMilliseconds);
                throw;
            }
        });
        _server.Register("Poll", () =>
        {
            Interlocked.Increment(ref _runs);
            _started.TrySetResult();
            var chain = IcpChain.Current!;
            var until = _watch.ElapsedMilliseconds + 5000;
            while (!chain.IsCancelled && _watch.ElapsedMilliseconds < until) Thread.Sleep(5);
            if (chain.IsCancelled) _sawCancel.TrySetResult(_watch.ElapsedMilliseconds);
            return 0;
        });
        _server.Register("Relay", async () => await Icp.CallAsync<int>(_peer!, "Wait").ConfigureAwait(false));
        _server.Register("Sum", async (int a, CancellationToken token, int b) =>   // the token is not sent
        {
            if (a < 0)
            {
                try { await Task.Delay(5000, token); }
                catch (OperationCanceledException) { _sawCancel.TrySetResult(_watch.ElapsedMilliseconds); throw; }
            }
            return a + b;
        });
        _server.Start(workerThreads: 4);
        _peer = _server.Endpoint!;
    }

    public void Dispose() => _server.Dispose();

    [Fact]
    public void StatusValue() => Assert.Equal(10, (int)IcpStatus.Cancelled);

    [Fact]
    public async Task TokenEndsTheCallAndTheAsyncHandlerHearsOfIt()
    {
        using var cts = new CancellationTokenSource();
        var call = Icp.CallAsync<int>(_peer, "Wait", cts.Token);
        await _started.Task.WaitAsync(TimeSpan.FromSeconds(5));
        long cancelledAt = _watch.ElapsedMilliseconds;
        cts.Cancel();
        var error = await Assert.ThrowsAnyAsync<OperationCanceledException>(() => call);
        Assert.Equal(cts.Token, error.CancellationToken);
        Assert.True(_watch.ElapsedMilliseconds - cancelledAt < 1000, "the call must end at once");
        long seen = await _sawCancel.Task.WaitAsync(TimeSpan.FromSeconds(2));
        Assert.True(seen - cancelledAt < 1000, $"the handler heard of it after {seen - cancelledAt} ms");
    }

    [Fact]
    public async Task SyncHandlerPollsIsCancelled()
    {
        using var client = IcpClient.Connect(_peer);
        using var cts = new CancellationTokenSource();
        var call = client.CallAsync<int>("Poll", cts.Token);
        await _started.Task.WaitAsync(TimeSpan.FromSeconds(5));
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => call);
        await _sawCancel.Task.WaitAsync(TimeSpan.FromSeconds(2));
    }

    [Fact]
    public async Task CancelledTokenFailsBeforeSending()
    {
        using var cts = new CancellationTokenSource();
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => Icp.CallAsync<int>(_peer, "Poll", cts.Token));
        await Task.Delay(100);
        Assert.Equal(0, Volatile.Read(ref _runs));
    }

    [Fact]
    public async Task CancelTravelsDownTheChain()
    {
        using var cts = new CancellationTokenSource();
        var call = Icp.CallAsync<int>(_peer, "Relay", cts.Token);   // Relay awaits Wait
        await _started.Task.WaitAsync(TimeSpan.FromSeconds(5));
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => call);
        await _sawCancel.Task.WaitAsync(TimeSpan.FromSeconds(2));   // the handler one hop down stopped
    }

    [Fact]
    public async Task DeadlineCancelsTheHandlersToken()
    {
        long start = _watch.ElapsedMilliseconds;
        var error = await Assert.ThrowsAnyAsync<IcpException>(() => new IcpPeer(_peer, 300).CallAsync<int>("Wait"));
        // The caller's timer and the server's deadline end at about the same time: either the
        // call times out here, or the handler's "cancelled" reply arrives first (busy machines).
        Assert.True(error.Status == IcpStatus.Timeout ||
                    (error.Status == IcpStatus.Remote && error.Message.Contains("cancelled")),
                    $"{error.Status}: {error.Message}");
        long seen = await _sawCancel.Task.WaitAsync(TimeSpan.FromSeconds(3));
        Assert.True(seen - start < 2000, $"took {seen - start} ms");
    }

    [Fact]
    public void OutsideAHandlerThereIsNothingToCancel() => Assert.Null(IcpChain.Current);

    [Fact]
    public async Task PlainFunctionTakesATokenParameter()
    {
        Assert.Equal(5, await Icp.CallAsync<int>(_peer, "Sum", 2, 3));   // the token is not sent
        using var cts = new CancellationTokenSource();
        var call = Icp.CallAsync<int>(_peer, "Sum", cts.Token, -1, 3);
        await Task.Delay(100);
        cts.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => call);
        await _sawCancel.Task.WaitAsync(TimeSpan.FromSeconds(2));
    }
}
