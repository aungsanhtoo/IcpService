using System.Runtime.CompilerServices;

namespace IcpService.Tests;

/// <summary>Runs ObjectTests alone: it forces garbage collections (which pause every thread)
/// and makes hundreds of objects, which would upset the timing tests running beside it.</summary>
[CollectionDefinition("Objects", DisableParallelization = true)]
public sealed class ObjectCollection;

/// <summary>Remote objects (Phase 3, task 6): IcpObject in a handler's result, IcpRef on the
/// caller's side, typed views, leases, revoke and leak checks.</summary>
[Collection("Objects")]
public class ObjectTests : IDisposable
{
    /// <summary>Counts the cameras alive in one test (tests may run in parallel).</summary>
    public sealed class Counter
    {
        private int _alive;
        public int Alive => Volatile.Read(ref _alive);
        public void Add(int delta) => Interlocked.Add(ref _alive, delta);
    }

    public sealed class Camera(int index, Counter counter) : IDisposable
    {
        private int _frames;
        private int _disposed;

        public bool Disposed => _disposed == 1;

        public Camera(int index, Counter counter, bool count) : this(index, counter)
        {
            if (count) counter.Add(1);
        }

        public int Grab(int exposure) => index * 100 + exposure + Interlocked.Increment(ref _frames);
        public int Frames() => _frames;

        public async Task<int> GrabLater(int exposure)
        {
            await Task.Delay(10).ConfigureAwait(false);
            return Grab(exposure);
        }

        public IcpObject Twin(int offset) => new(new Camera(index + offset, counter, count: true));   // an object returning an object
        public int Fail() => throw new InvalidOperationException("lens cap is on");
        public int Overloaded(int a) => a;
        public int Overloaded(int a, int b) => a + b;

        public int WithToken(int a, CancellationToken token) => token.CanBeCanceled ? a : -1;

        public void Dispose()
        {
            if (Interlocked.Exchange(ref _disposed, 1) == 0) counter.Add(-1);
        }
    }

    /// <summary>A typed view of Camera (IcpRef.As).</summary>
    public interface ICamera : IDisposable
    {
        int Grab(int exposure);
        Task<int> GrabLater(int exposure);

        [IcpMethod("Frames")]
        int FrameCount();

        void Fail();
    }

    private readonly Counter _cameras = new();
    private readonly List<Camera> _opened = [];
    private readonly IcpServer _server;
    private readonly string _peer;

    public ObjectTests()
    {
        _server = new IcpServer("tcp://127.0.0.1:0");
        _server.Register("Open", (int index) =>
        {
            var camera = new Camera(index, _cameras, count: true);
            lock (_opened) _opened.Add(camera);
            return new IcpObject(camera);
        });
        _server.Register("OpenLater", async (int index) =>   // exported through a deferred reply
        {
            await Task.Delay(10).ConfigureAwait(false);
            return new IcpObject(new Camera(index, _cameras, count: true));
        });
        _server.Register("OpenPair", (int index) => new Dictionary<string, IcpObject>
        {
            ["left"] = new(new Camera(index, _cameras, count: true)),
            ["right"] = new(new Camera(index + 1, _cameras, count: true)),
        });
        _server.Register("GrabThrough", (IcpRef camera, int exposure) =>   // a reference received as an argument
        {
            if (camera.IsBound) throw new InvalidOperationException("an argument must not be bound");
            return camera.On(_peer!).Call<int>("Grab", exposure);
        });
        _server.Start(workerThreads: 4);
        _peer = _server.Endpoint!;
    }

    public void Dispose()
    {
        _server.Dispose();
        Assert.Equal(0, _cameras.Alive);
    }

    private static bool Eventually(Func<bool> condition, int timeoutMs = 3000)
    {
        var until = Environment.TickCount64 + timeoutMs;
        while (!condition() && Environment.TickCount64 < until) Thread.Sleep(10);
        return condition();
    }

    [Fact]
    public async Task CallAndReleaseThroughThePool()
    {
        var cam = Icp.Call<IcpRef>(_peer, "Open", 3);
        Assert.True(cam.IsBound);
        Assert.Equal(321, cam.Call<int>("Grab", 20));
        Assert.Equal(322, await cam.CallAsync<int>("Grab", 20));
        Assert.Equal(323, await cam.CallAsync<int>("GrabLater", 20));   // a Task method
        Assert.Equal(3, cam.Call<int>("Frames"));
        Assert.Equal(1, _server.ObjectCount);
        Assert.Equal(1, _cameras.Alive);
        cam.Dispose();
        cam.Dispose();   // idempotent
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
        lock (_opened) Assert.True(_opened[0].Disposed);
        var error = Assert.Throws<IcpException>(() => cam.Call<int>("Grab", 0));
        Assert.Equal(IcpStatus.NotFound, error.Status);
    }

    [Fact]
    public void ObjectsReturnedByObjects()
    {
        using (var cam = Icp.Call<IcpRef>(_peer, "Open", 3))
        using (var twin = cam.Call<IcpRef>("Twin", 4))
        {
            Assert.NotEqual(cam.Id, twin.Id);
            Assert.Equal(701, twin.Call<int>("Grab", 0));
            Assert.Equal(2, _server.ObjectCount);
        }
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
    }

    [Fact]
    public void MethodErrors()
    {
        using var cam = Icp.Call<IcpRef>(_peer, "Open", 1);
        Assert.Contains("no method 'Nope'", Assert.Throws<IcpRemoteException>(() => cam.Call<int>("Nope")).Message);
        Assert.Contains("no method 'GetType'", Assert.Throws<IcpRemoteException>(() => cam.Call("GetType")).Message);
        Assert.Contains("no method 'Dispose'", Assert.Throws<IcpRemoteException>(() => cam.Call("Dispose")).Message);
        Assert.Contains("more than one method 'Overloaded'",
                        Assert.Throws<IcpRemoteException>(() => cam.Call<int>("Overloaded", 1)).Message);
        Assert.Contains("lens cap is on", Assert.Throws<IcpRemoteException>(() => cam.Call<int>("Fail")).Message);
        Assert.Throws<IcpRemoteException>(() => cam.Call<int>("Grab"));   // argument count
        Assert.Equal(7, cam.Call<int>("WithToken", 7));                  // the token is not sent
        Assert.Equal(101, cam.Call<int>("Grab", 0));                     // still usable
    }

    [Fact]
    public async Task TypedView()
    {
        var cam = Icp.Call<IcpRef>(_peer, "Open", 2).As<ICamera>();
        Assert.Equal(201, cam.Grab(0));
        Assert.Equal(202, await cam.GrabLater(0));
        Assert.Equal(2, cam.FrameCount());
        Assert.Contains("lens cap is on", Assert.Throws<IcpRemoteException>(() => cam.Fail()).Message);
        cam.Dispose();   // releases the object
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
    }

    [Fact]
    public async Task ClientHandleDeferredReplyAndAsyncCall()
    {
        using (var client = IcpClient.Connect(_peer))
        {
            using var later = client.Call<IcpRef>("OpenLater", 5);
            Assert.Equal(502, later.Call<int>("Grab", 1));
            var cam = await client.CallAsync<IcpRef>("Open", 6);
            Assert.Equal(601, cam.Call<int>("Grab", 0));
            cam.Dispose();   // one-way through the client
            Assert.True(Eventually(() => _server.ObjectCount == 1));
            Assert.Equal(IcpStatus.NotFound, Assert.Throws<IcpException>(() => cam.Call<int>("Grab", 0)).Status);
        }
        Assert.True(Eventually(() => _server.ObjectCount == 0));
    }

    [Fact]
    public void ObjectsInsideALargerResult()
    {
        var pair = Icp.Call<Dictionary<string, IcpRef>>(_peer, "OpenPair", 2);
        Assert.Equal(201, pair["left"].Call<int>("Grab", 0));
        Assert.Equal(301, pair["right"].Call<int>("Grab", 0));
        Assert.Equal(2, _server.ObjectCount);
        foreach (var r in pair.Values) r.Dispose();
        Assert.True(Eventually(() => _server.ObjectCount == 0));
    }

    [Fact]
    public void ReferencePassedAsAnArgument()
    {
        using var cam = Icp.Call<IcpRef>(_peer, "Open", 5);
        Assert.Equal(501, Icp.Call<int>(_peer, "GrabThrough", cam, 0));
        var bound = cam.On(_peer);   // without the lease
        Assert.Equal(502, bound.Call<int>("Grab", 0));
        bound.Dispose();             // does not release
        Thread.Sleep(100);
        Assert.Equal(1, _server.ObjectCount);
    }

    [Fact]
    public void GarbageCollectionReleases()
    {
        OpenAndDrop();
        GC.Collect();
        GC.WaitForPendingFinalizers();   // the finalizer sends the release
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
    }

    [MethodImpl(MethodImplOptions.NoInlining)]   // the reference is dead once this returns
    private void OpenAndDrop() => Assert.Equal(1, Icp.Call<IcpRef>(_peer, "Open", 1).Call<int>("Frames") + 1);

    [Fact]
    public void Revoke()
    {
        using var cam = Icp.Call<IcpRef>(_peer, "Open", 1);
        _server.Revoke(cam.Id);
        Assert.Equal(0, _server.ObjectCount);
        Assert.True(Eventually(() => _cameras.Alive == 0));
        Assert.Equal(IcpStatus.NotFound, Assert.Throws<IcpException>(() => cam.Call<int>("Grab", 0)).Status);
        Assert.Equal(IcpStatus.NotFound, Assert.Throws<IcpException>(() => _server.Revoke(cam.Id)).Status);
    }

    [Fact]
    public void LeaseEndsWhenTheClientGoes()
    {
        _server.ObjectGrace = TimeSpan.Zero;
        var client = IcpClient.Connect(_peer);
        var cam = client.Call<IcpRef>("Open", 1);
        Assert.Equal(1, _server.ObjectCount);
        client.Dispose();
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
        cam.Dispose();   // the client is closed: ignored
    }

    [Fact]
    public void GracePeriodKeepsObjects()
    {
        _server.ObjectGrace = TimeSpan.FromSeconds(30);
        var client = IcpClient.Connect(_peer);
        var cam = client.Call<IcpRef>("Open", 1);
        client.Dispose();
        Thread.Sleep(200);
        Assert.Equal(1, _server.ObjectCount);   // within the grace period; the server stop frees it
        cam.Dispose();
        Assert.Throws<IcpException>(() => _server.ObjectGrace = TimeSpan.FromMilliseconds(-1));
    }

    [Fact]
    public void ServerStopFreesEveryObject()
    {
        var refs = Enumerable.Range(0, 3).Select(i => Icp.Call<IcpRef>(_peer, "Open", i)).ToList();
        Assert.Equal(3, _server.ObjectCount);
        _server.Stop();
        Assert.Equal(0, _server.ObjectCount);
        Assert.Equal(0, _cameras.Alive);
        refs.ForEach(r => r.Dispose());
    }

    [Fact]
    public void ObjectOutsideAResultIsRefused()
    {
        var plain = new IcpServer("tcp://127.0.0.1:0");
        try
        {
            // ... also as an argument of a call a handler makes
            plain.Register("Relay", () => Icp.Call<int>(_peer, "GrabThrough", new IcpObject(new object()), 0));
            plain.Start();
            Assert.Contains("can only be returned", Assert.Throws<IcpRemoteException>(
                () => Icp.Call<int>(plain.Endpoint!, "Relay")).Message);
        }
        finally
        {
            plain.Dispose();
        }
        Assert.Throws<ArgumentNullException>(() => new IcpObject(null!));
    }

    [Fact]
    public void UnboundReference()
    {
        // A reference read outside a reply (e.g. received as an argument) is not bound.
        var server = new IcpServer("tcp://127.0.0.1:0");
        IcpRef? received = null;
        server.Register("Take", (IcpRef r) => { received = r; return r.Id; });
        server.Start();
        try
        {
            using var cam = Icp.Call<IcpRef>(_peer, "Open", 1);
            Assert.Equal(cam.Id, Icp.Call<ulong>(server.Endpoint!, "Take", cam));
            Assert.False(received!.IsBound);
            Assert.Equal(IcpStatus.State, Assert.Throws<IcpException>(() => received.Call<int>("Grab", 0)).Status);
            received.Dispose();   // never releases
            Assert.Equal(1, _server.ObjectCount);
        }
        finally
        {
            server.Dispose();
        }
    }

    [Fact]
    public void ManyObjectsDoNotLeak()
    {
        using (var client = IcpClient.Connect(_peer))
        {
            for (int i = 0; i < 200; i++)
            {
                using var cam = client.Call<IcpRef>("Open", i);
                cam.Call<int>("Grab", 0);
            }
        }
        Assert.True(Eventually(() => _server.ObjectCount == 0 && _cameras.Alive == 0));
    }

    [Fact]
    public void ToStringShowsTheId()
    {
        using var cam = Icp.Call<IcpRef>(_peer, "Open", 1);
        Assert.Equal($"IcpRef {cam.Id:x16}", cam.ToString());
    }
}
