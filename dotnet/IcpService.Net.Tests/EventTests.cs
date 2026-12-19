using System.Collections.Concurrent;

namespace IcpService.Tests;

/// <summary>Events (Phase 4, task 1): Publish, Subscribe (typed, raw, drop counts, errors,
/// Dispose), Events as an async stream, and disposing the client while a callback runs.</summary>
public class EventTests : IDisposable
{
    private readonly IcpServer _server = new("tcp://127.0.0.1:0");
    private readonly IcpClient _client;

    public EventTests()
    {
        _server.Start(workerThreads: 2);
        _client = IcpClient.Connect(_server.Endpoint!);
    }

    public void Dispose()
    {
        _client.Dispose();
        _server.Dispose();
    }

    private static bool Eventually(Func<bool> condition, int timeoutMs = 5000)
    {
        var until = Environment.TickCount64 + timeoutMs;
        while (!condition() && Environment.TickCount64 < until) Thread.Sleep(10);
        return condition();
    }

    [Fact]
    public void ValuesArriveInOrder()
    {
        var got = new ConcurrentQueue<int>();
        using (var sub = _client.Subscribe<int>("count", got.Enqueue))
        {
            Assert.Equal("count", sub.Topic);
            for (int i = 0; i < 100; i++) _server.Publish("count", i);
            Assert.True(Eventually(() => got.Count == 100));
        }
        Assert.Equal(Enumerable.Range(0, 100), got);
    }

    [Fact]
    public void TypedRawAndDropCount()
    {
        var lists = new ConcurrentQueue<(int[] Values, ulong Dropped)>();
        var raw = new ConcurrentQueue<byte[]>();
        using var a = _client.Subscribe<int[]>("list", (v, dropped) => lists.Enqueue((v, dropped)));
        using var b = _client.SubscribeRaw("raw", (data, _) => raw.Enqueue(data));
        _server.Publish("list", new[] { 1, 2, 3 });
        _server.PublishRaw("raw", [0x01, 0x02]);
        Assert.True(Eventually(() => lists.Count == 1 && raw.Count == 1));
        Assert.True(lists.TryPeek(out var first));
        Assert.Equal([1, 2, 3], first.Values);
        Assert.Equal(0ul, first.Dropped);
        Assert.Equal(new byte[] { 0x01, 0x02 }, raw.Single());
    }

    [Fact]
    public void ErrorsGoToOnErrorAndTheEventsGoOn()
    {
        var got = new ConcurrentQueue<double>();
        var errors = new ConcurrentQueue<Exception>();
        using var sub = _client.Subscribe<double>("temp", t =>
        {
            if (t < 0) throw new InvalidOperationException("below zero");
            got.Enqueue(t);
        }, errors.Enqueue);
        _server.Publish("temp", 1.5);
        _server.Publish("temp", -1.0);            // throws in the callback
        _server.Publish("temp", "not a number");  // not a double
        _server.Publish("temp", 2.5);
        Assert.True(Eventually(() => got.Count == 2 && errors.Count == 2));
        Assert.Equal([1.5, 2.5], got);
        Assert.IsType<InvalidOperationException>(errors.ElementAt(0));
        Assert.IsType<IcpException>(errors.ElementAt(1), exactMatch: false);
    }

    [Fact]
    public void DisposeStopsTheCallback()
    {
        var got = new ConcurrentQueue<int>();
        var marker = new ConcurrentQueue<string>();
        var sub = _client.Subscribe<int>("t", got.Enqueue);
        _server.Publish("t", 1);
        Assert.True(Eventually(() => got.Count == 1));
        sub.Dispose();
        sub.Dispose();   // idempotent
        for (int i = 0; i < 20; i++) _server.Publish("t", 2);
        using var m = _client.Subscribe<string>("marker", marker.Enqueue);
        _server.Publish("marker", "m");   // after the marker a "t" event would have arrived
        Assert.True(Eventually(() => marker.Count == 1));
        Assert.Equal([1], got);
        using var again = _client.Subscribe<int>("t", got.Enqueue);
        _server.Publish("t", 3);
        Assert.True(Eventually(() => got.Count == 2));
    }

    [Fact]
    public void Errors()
    {
        Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => _server.Publish("", 1)).Status);
        using var sub = _client.Subscribe<int>("t", _ => { });
        Assert.Equal(IcpStatus.State, Assert.Throws<IcpException>(() => _client.Subscribe<int>("t", _ => { })).Status);
        using var idle = new IcpServer("tcp://127.0.0.1:0");
        Assert.Equal(IcpStatus.State, Assert.Throws<IcpException>(() => idle.Publish("t", 1)).Status);
    }

    [Fact]
    public void DisposingTheClientWaitsForARunningCallback()
    {
        var client = IcpClient.Connect(_server.Endpoint!);
        using var running = new ManualResetEventSlim();
        int finished = 0;
        var sub = client.Subscribe<int>("t", _ =>
        {
            running.Set();
            Thread.Sleep(300);
            Volatile.Write(ref finished, 1);
        });
        _server.Publish("t", 1);
        Assert.True(running.Wait(5000));
        client.Dispose();
        Assert.Equal(1, Volatile.Read(ref finished));
        sub.Dispose();   // nothing left to do
    }

    [Fact]
    public async Task EventsAsAnAsyncStream()
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        var got = new List<int>();
        var consume = Task.Run(async () =>
        {
            await foreach (var v in _client.Events<int>("n", cts.Token))
            {
                got.Add(v);
                if (got.Count == 3) break;
            }
        });
        // Publish until the subscription is in place, then two more.
        while (!consume.IsCompleted && got.Count == 0)
        {
            _server.Publish("n", -1);
            await Task.Delay(20);
        }
        _server.Publish("n", 1);
        _server.Publish("n", 2);
        await consume.WaitAsync(TimeSpan.FromSeconds(10));
        Assert.Equal(3, got.Count);
        Assert.Equal(-1, got[0]);
        using var again = _client.Subscribe<int>("n", _ => { });   // leaving the loop unsubscribed
    }
}
