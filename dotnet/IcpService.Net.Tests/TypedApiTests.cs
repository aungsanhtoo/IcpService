using MessagePack;

namespace IcpService.Tests;

public delegate int MeasureFn(int channel, ref double gain, out string unit);
public delegate void SplitFn(string text, out string head, out string tail);
public delegate MoveResult MoveToFn(double target, double speed);

[IcpStruct("MoveResult"), MessagePackObject]
public sealed record MoveResult([property: Key(0)] int Code, [property: Key(1)] double Position);

/// <summary>Plain functions (Call/Serve) and typed methods (IcpMethod&lt;TDelegate&gt;).</summary>
public class TypedApiTests
{
    internal static readonly IcpMethod<MeasureFn> Measure = new("Measure");
    internal static readonly IcpMethod<MoveToFn> MoveTo = new("MoveTo");

    internal static int MeasureImpl(int channel, ref double gain, out string unit)
    {
        if (channel is < 0 or > 7) throw new ArgumentOutOfRangeException(nameof(channel), $"no channel {channel}");
        gain = Math.Clamp(gain, 1.0, 8.0);
        unit = "mV";
        return (int)(100 * channel * gain);
    }

    private static IcpServer Start(Action<IcpServer> register)
    {
        var server = new IcpServer("tcp://127.0.0.1:0");
        register(server);
        server.Start();
        return server;
    }

    // ---- plain functions --------------------------------------------------------------------

    [Fact]
    public void PlainFunctionsWithCommonTypes()
    {
        using var server = Start(s =>
        {
            s.Register("Add", (int a, int b) => a + b);
            s.Register("Concat", (string a, string b) => a + b);
            s.Register("Scale", (double[] values, double factor) => values.Select(v => v * factor).ToArray());
            s.Register("Count", (Dictionary<string, int> map) => map.Values.Sum());
            s.Register("Reverse", (byte[] data) => data.Reverse().ToArray());
            s.Register("Big", (long a, ulong b) => (ulong)a + b);
            s.Register("Flag", (bool b) => !b);
            s.Register("Move", (double target) => new MoveResult(0, target));
            s.Register("Nothing", () => { });
        });
        using var client = IcpClient.Connect(server.Endpoint!);

        Assert.Equal(5, client.Call<int>("Add", 2, 3));
        Assert.Equal("ab", client.Call<string>("Concat", "a", "b"));
        Assert.Equal([2.0, 4.0], client.Call<double[]>("Scale", new[] { 1.0, 2.0 }, 2.0));
        Assert.Equal(6, client.Call<int>("Count", new Dictionary<string, int> { ["a"] = 1, ["b"] = 5 }));
        Assert.Equal(new byte[] { 3, 2, 1 }, client.Call<byte[]>("Reverse", new byte[] { 1, 2, 3 }));
        Assert.Equal(ulong.MaxValue, client.Call<ulong>("Big", 0L, ulong.MaxValue));
        Assert.True(client.Call<bool>("Flag", false));
        Assert.Equal(new MoveResult(0, 12.5), client.Call<MoveResult>("Move", 12.5));
        client.Call("Nothing");
    }

    [Fact]
    public void PlainFunctionArgumentErrorsReachTheCaller()
    {
        using var server = Start(s => s.Register("Add", (int a, int b) => a + b));
        using var client = IcpClient.Connect(server.Endpoint!);

        var count = Assert.Throws<IcpRemoteException>(() => client.Call<int>("Add", 1));
        Assert.Contains("expects 2 argument(s)", count.Message);

        var type = Assert.Throws<IcpRemoteException>(() => client.Call<int>("Add", "one", 2));
        Assert.Contains("argument 1 has the wrong type", type.Message);

        var result = Assert.Throws<IcpException>(() => client.Call<string>("Add", 1, 2));
        Assert.Equal(IcpStatus.Protocol, result.Status);
    }

    [Fact]
    public void PlainFunctionExceptionReachesTheCaller()
    {
        using var server = Start(s => s.Register("Div", (int a, int b) => a / b));
        using var client = IcpClient.Connect(server.Endpoint!);
        var error = Assert.Throws<IcpRemoteException>(() => client.Call<int>("Div", 1, 0));
        Assert.Contains("divide by zero", error.Message, StringComparison.OrdinalIgnoreCase);
    }

    [Fact]
    public void NotifyCallsAPlainFunction()
    {
        using var received = new ManualResetEventSlim();
        string? seen = null;
        using var server = Start(s => s.Register("Log", (string text, int level) => { seen = $"{level}:{text}"; received.Set(); }));
        using var client = IcpClient.Connect(server.Endpoint!);
        client.Notify("Log", "started", 2);
        Assert.True(received.Wait(5000));
        Assert.Equal("2:started", seen);
    }

    [Fact]
    public void PlainFunctionsRejectRefAndOut()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        Assert.Throws<ArgumentException>(() => server.Register("Measure", (MeasureFn)MeasureImpl));
    }

    [Fact]
    public void AsyncPlainFunctionsAreAccepted()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register("Later", async () => await Task.Delay(1));   // Phase 3: served asynchronously
        Assert.Throws<ArgumentException>(() => server.Register("Value", () => new ValueTask<int>(1)));
    }

    // ---- typed methods ------------------------------------------------------------------------

    [Fact]
    public void DelegateGivesTheSameSignatureAsCpp()
    {
        // icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)>: golden value.
        Assert.Equal(0x32ca1932fce7092fUL, Measure.Signature);
        Assert.Equal(["channel", "gain", "unit"], Measure.Parameters.Select(p => p.Name));
        Assert.Equal([IcpDirection.In, IcpDirection.InOut, IcpDirection.Out], Measure.Parameters.Select(p => p.Direction));
    }

    [Fact]
    public void StructResultIsDescribedByName()
    {
        var handWritten = new IcpMethod("MoveTo", 1, new IcpParam("", IcpType.Struct, IcpDirection.Out, "MoveResult"),
            new IcpParam("target", IcpType.F64), new IcpParam("speed", IcpType.F64));
        Assert.Equal(handWritten.Signature, MoveTo.Signature);
    }

    [Fact]
    public void IntegerTypesMapLikeCpp()
    {
        var method = new IcpMethod<Func<sbyte, short, byte, ushort, uint, long, ulong, float, bool>>("Ints");
        Assert.Equal(
            [IcpType.I32, IcpType.I32, IcpType.I32, IcpType.I32, IcpType.I64, IcpType.I64, IcpType.U64, IcpType.F64],
            method.Parameters.Select(p => p.Type));
        var lists = new IcpMethod<Func<List<int>, int[][], IReadOnlyList<MoveResult>, Dictionary<string, double>, byte[]>>("Lists");
        Assert.Equal(
            ["array<i32>", "array<array<i32>>", "array<struct:MoveResult>", "map<string,f64>"],
            lists.Parameters.Select(p => p.TypeText));
        Assert.Equal([IcpType.Array, IcpType.Array, IcpType.Array, IcpType.Map], lists.Parameters.Select(p => p.Type));
        Assert.Equal(IcpType.Bytes, lists.Result.Type);
        // The same golden value as the native (test_signature.cpp, test_wrapper.cpp) and Python tests.
        Assert.Equal(0xc001b71998440f86UL, lists.Signature);
        var other = new IcpMethod<Func<List<int>, long[][], IReadOnlyList<MoveResult>, Dictionary<string, double>, byte[]>>("Lists");
        Assert.NotEqual(lists.Signature, other.Signature);
    }

    [Fact]
    public void MapKeysMustBeScalar() =>
        Assert.Throws<ArgumentException>(() => new IcpMethod<Func<Dictionary<double, int>, int>>("BadKey"));

    [Fact]
    public void UnsupportedTypesAreRejected()
    {
        Assert.Throws<ArgumentException>(() => new IcpMethod<Func<DateTime, int>>("When"));
        Assert.Throws<ArgumentException>(() => new IcpMethod<Func<Version, int>>("NoName"));   // no [IcpStruct]
        Assert.Throws<ArgumentException>(() => new IcpMethod<Func<Task<int>>>("Async"));
    }

    [Fact]
    public void TypedCallWritesRefAndOutArguments()
    {
        using var server = Start(s => s.Register(Measure, MeasureImpl));
        using var client = IcpClient.Connect(server.Endpoint!);
        var measure = Measure.Bind(client);

        double gain = 20.0;
        int value = measure(3, ref gain, out string unit);
        Assert.Equal(2400, value);
        Assert.Equal(8.0, gain);
        Assert.Equal("mV", unit);
    }

    [Fact]
    public void FailedTypedCallLeavesArgumentsUnchanged()
    {
        using var server = Start(s => s.Register(Measure, MeasureImpl));
        var measure = Measure.Bind(server.Endpoint!);

        double gain = 20.0;
        string unit = "unchanged";
        var error = Assert.Throws<IcpRemoteException>(() => measure(9, ref gain, out unit));
        Assert.Contains("no channel 9", error.Message);
        Assert.Equal(20.0, gain);
        Assert.Equal("unchanged", unit);
    }

    [Fact]
    public void VoidTypedMethodWithSeveralOuts()
    {
        var split = new IcpMethod<SplitFn>("Split");
        using var server = Start(s => s.Register(split, (string text, out string head, out string tail) =>
        {
            int i = text.IndexOf(' ');
            head = i < 0 ? text : text[..i];
            tail = i < 0 ? "" : text[(i + 1)..];
        }));
        var call = split.Bind(server.Endpoint!);
        call("hello typed world", out var head, out var tail);
        Assert.Equal(("hello", "typed world"), (head, tail));
    }

    [Fact]
    public void StructResultRoundTrips()
    {
        using var server = Start(s => s.Register(MoveTo, (double target, double speed) =>
            speed <= 0 ? new MoveResult(1, 0) : new MoveResult(0, target)));
        var moveTo = MoveTo.Bind(server.Endpoint!);
        Assert.Equal(new MoveResult(0, 42.5), moveTo(42.5, 10));
        Assert.Equal(new MoveResult(1, 0), moveTo(42.5, 0));
    }

    [Fact]
    public void VersionMismatchIsRejectedByTheServer()
    {
        using var server = Start(s => s.Register(Measure, MeasureImpl));
        var measureV2 = new IcpMethod<MeasureFn>("Measure", version: 2).Bind(server.Endpoint!);
        double gain = 1;
        var error = Assert.Throws<IcpException>(() => measureV2(1, ref gain, out _));
        Assert.Equal(IcpStatus.Protocol, error.Status);
        Assert.Contains("signature mismatch", error.Message);
    }

    [Fact]
    public void TypedHandlerSurvivesGarbageCollection()
    {
        using var server = Start(s => s.Register(Measure, MeasureImpl));
        var measure = Measure.Bind(server.Endpoint!);
        for (int i = 0; i < 20; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
            double gain = 2;
            Assert.Equal(200, measure(1, ref gain, out _));
        }
    }

    [Fact]
    public void ConcurrentTypedCalls()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.Register(Measure, MeasureImpl);
        server.Start(workerThreads: 4);
        var measure = Measure.Bind(server.Endpoint!);
        Parallel.For(0, 8, t =>
        {
            for (int i = 0; i < 100; i++)
            {
                double gain = 1 + (i % 7);
                Assert.Equal((int)(100 * (t % 8) * gain), measure(t % 8, ref gain, out var unit));
                Assert.Equal("mV", unit);
            }
        });
    }
}
