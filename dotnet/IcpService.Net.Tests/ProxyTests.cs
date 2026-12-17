namespace IcpService.Tests;

public interface IBasicDevice
{
    void Reset();
}

public interface IDevice : IBasicDevice
{
    int Measure(int channel, ref double gain, out string unit);
    MoveResult MoveTo(double target, double speed);
    [IcpMethod("Sum")] int Add(int a, int b);
    string[] Split(string text, out int count);
}

public sealed class Device : IDevice
{
    public int Resets;

    public void Reset() => Interlocked.Increment(ref Resets);
    public int Measure(int channel, ref double gain, out string unit) => TypedApiTests.MeasureImpl(channel, ref gain, out unit);
    public MoveResult MoveTo(double target, double speed) => speed <= 0 ? new MoveResult(1, 0) : new MoveResult(0, target);
    public int Add(int a, int b) => a + b;
    public string[] Split(string text, out int count)
    {
        var parts = text.Split(' ');
        count = parts.Length;
        return parts;
    }
}

public interface IDeviceV2
{
    [IcpMethod("Measure", Version = 2)] int Measure(int channel, ref double gain, out string unit);
}

public interface INotAService
{
    int Value { get; }
}

public interface IOverloaded
{
    int Measure(int channel);
    int Measure(int channel, int samples);
}

public interface IBadType
{
    int When(DateTime time);
}

/// <summary>Interface proxies (Icp.Proxy&lt;T&gt;) and services (Register&lt;T&gt;, Icp.Serve&lt;T&gt;).</summary>
public class ProxyTests
{
    private static (IcpServer Server, Device Device) StartDevice()
    {
        var device = new Device();
        var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register<IDevice>(device);
        server.Start(workerThreads: 4);
        return (server, device);
    }

    [Fact]
    public void ProxyCallsLikeALocalObject()
    {
        var (server, device) = StartDevice();
        using var _ = server;
        var proxy = Icp.Proxy<IDevice>(server.Endpoint!);

        double gain = 20.0;
        Assert.Equal(2400, proxy.Measure(3, ref gain, out string unit));
        Assert.Equal((8.0, "mV"), (gain, unit));
        Assert.Equal(new MoveResult(0, 4.5), proxy.MoveTo(4.5, 1));
        Assert.Equal(5, proxy.Add(2, 3));
        Assert.Equal(["a", "b", "c"], proxy.Split("a b c", out int count));
        Assert.Equal(3, count);
        proxy.Reset();   // inherited interface, void, no parameters
        Assert.Equal(1, device.Resets);
    }

    [Fact]
    public void ProxyThroughAClient()
    {
        var (server, _) = StartDevice();
        using var __ = server;
        using var client = IcpClient.Connect(server.Endpoint!);
        var proxy = Icp.Proxy<IDevice>(client);
        Assert.Equal(7, proxy.Add(3, 4));
    }

    [Fact]
    public void FailedCallLeavesArgumentsUnchanged()
    {
        var (server, _) = StartDevice();
        using var __ = server;
        var proxy = Icp.Proxy<IDevice>(server.Endpoint!);
        double gain = 20.0;
        string unit = "unchanged";
        var error = Assert.Throws<IcpRemoteException>(() => proxy.Measure(9, ref gain, out unit));
        Assert.Contains("no channel 9", error.Message);
        Assert.Equal((20.0, "unchanged"), (gain, unit));
    }

    [Fact]
    public void InterfaceAndDelegateDefinitionsInteroperate()
    {
        // Server from an interface, caller from a delegate type, and the other way round.
        var (server, _) = StartDevice();
        using var __ = server;
        var measure = TypedApiTests.Measure.Bind(server.Endpoint!);
        double gain = 2;
        Assert.Equal(200, measure(1, ref gain, out _));

        using var delegateServer = new IcpServer("tcp://127.0.0.1:0");
        delegateServer.Register(TypedApiTests.Measure, TypedApiTests.MeasureImpl);
        delegateServer.Start();
        var proxy = Icp.Proxy<IDevice>(delegateServer.Endpoint!);
        gain = 2;
        Assert.Equal(200, proxy.Measure(1, ref gain, out _));
        var error = Assert.Throws<IcpException>(() => proxy.Add(1, 2));   // not served there
        Assert.Equal(IcpStatus.NotFound, error.Status);
    }

    [Fact]
    public void AttributeNamesAndVersionsTheMethod()
    {
        var (server, _) = StartDevice();
        using var __ = server;
        // Add is served as the typed method "Sum": a plain call has no signature and is refused.
        var plain = Assert.Throws<IcpException>(() => Icp.Call<int>(server.Endpoint!, "Sum", 1, 2));
        Assert.Equal(IcpStatus.Protocol, plain.Status);
        Assert.Equal(IcpStatus.NotFound, Assert.Throws<IcpException>(() => Icp.Call<int>(server.Endpoint!, "Add", 1, 2)).Status);
        var v2 = Icp.Proxy<IDeviceV2>(server.Endpoint!);
        double gain = 1;
        var error = Assert.Throws<IcpException>(() => v2.Measure(1, ref gain, out _));
        Assert.Equal(IcpStatus.Protocol, error.Status);
        Assert.Contains("signature mismatch", error.Message);
    }

    [Fact]
    public void InvalidServiceTypesAreRejected()
    {
        Assert.Throws<ArgumentException>(() => Icp.Proxy<Device>("tcp://127.0.0.1:1"));
        Assert.Throws<ArgumentException>(() => Icp.Proxy<INotAService>("tcp://127.0.0.1:1"));
        Assert.Throws<ArgumentException>(() => Icp.Proxy<IOverloaded>("tcp://127.0.0.1:1"));
        Assert.Throws<ArgumentException>(() => Icp.Proxy<IBadType>("tcp://127.0.0.1:1"));
        using var server = new IcpServer("tcp://127.0.0.1:0");
        Assert.Throws<ArgumentException>(() => server.Register<IOverloaded>(null!));
    }

    [Fact]
    public void ProxyIsThreadSafe()
    {
        var (server, _) = StartDevice();
        using var __ = server;
        var proxy = Icp.Proxy<IDevice>(server.Endpoint!);
        Parallel.For(0, 8, t =>
        {
            for (int i = 0; i < 100; i++)
            {
                Assert.Equal(t + i, proxy.Add(t, i));
                double gain = 1 + (i % 7);
                Assert.Equal((int)(100 * (t % 8) * gain), proxy.Measure(t % 8, ref gain, out _));
            }
        });
    }
}
