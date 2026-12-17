using System.Diagnostics;

namespace IcpService.Tests;

/// <summary>Runs the C++ sample server (samples/cpp/measure) and calls it from C#: the
/// C++ server ↔ C# client pair of the language matrix. Skipped when the sample is not built
/// next to the DLL in ICPSERVICE_DLL.</summary>
public sealed class CppMeasureServer : IDisposable
{
    private readonly Process? _process;

    public CppMeasureServer()
    {
        var dll = Environment.GetEnvironmentVariable("ICPSERVICE_DLL");
        if (string.IsNullOrEmpty(dll)) return;
        var exe = Path.Combine(Path.GetDirectoryName(dll)!, OperatingSystem.IsWindows() ? "measure_server.exe" : "measure_server");
        if (!File.Exists(exe)) return;

        _process = Process.Start(new ProcessStartInfo(exe, "tcp://127.0.0.1:0")
        {
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            UseShellExecute = false,
        })!;
        var line = _process.StandardOutput.ReadLineAsync().WaitAsync(TimeSpan.FromSeconds(15)).GetAwaiter().GetResult();
        const string prefix = "listening on ";
        if (line is null || !line.StartsWith(prefix, StringComparison.Ordinal))
            throw new InvalidOperationException($"measure_server did not start: {line}");
        Endpoint = line[prefix.Length..].Trim();
    }

    public string? Endpoint { get; }

    public void Dispose()
    {
        if (_process is null) return;
        try
        {
            _process.StandardInput.Close();   // end of input stops the server
            if (!_process.WaitForExit(5000)) _process.Kill();
        }
        finally
        {
            _process.Dispose();
        }
    }
}

/// <summary>The typed methods of the C++ sample (idl/device.toml, written by hand here).</summary>
public interface ICppDevice
{
    int Measure(int channel, ref double gain, out string unit);
    MoveResult MoveTo(double target, double speed);
}

public class CppInteropTests(CppMeasureServer cpp) : IClassFixture<CppMeasureServer>
{
    private string Endpoint => cpp.Endpoint!;

    [Fact]
    public void TypedMeasureOnCppServer()
    {
        if (cpp.Endpoint is null) return;
        var measure = TypedApiTests.Measure.Bind(Endpoint);
        double gain = 2.0;
        Assert.Equal(200, measure(1, ref gain, out string unit));
        Assert.Equal((2.0, "mV"), (gain, unit));

        gain = 0.5;   // the C++ device clamps the gain to 1..8
        Assert.Equal(300, measure(3, ref gain, out _));
        Assert.Equal(1.0, gain);
    }

    [Fact]
    public void CppExceptionReachesCSharp()
    {
        if (cpp.Endpoint is null) return;
        var measure = TypedApiTests.Measure.Bind(Endpoint);
        double gain = 2.0;
        var error = Assert.Throws<IcpRemoteException>(() => measure(9, ref gain, out _));
        Assert.Contains("no channel 9", error.Message);
        Assert.Equal(2.0, gain);
    }

    [Fact]
    public void CppStructResult()
    {
        if (cpp.Endpoint is null) return;
        var moveTo = TypedApiTests.MoveTo.Bind(Endpoint);
        Assert.Equal(new MoveResult(0, 12.5), moveTo(12.5, 3.0));
        Assert.Equal(new MoveResult(1, 0.0), moveTo(12.5, 0.0));
    }

    [Fact]
    public void ProxyForTheCppServer()
    {
        if (cpp.Endpoint is null) return;
        var device = Icp.Proxy<ICppDevice>(Endpoint);
        double gain = 9.0;
        Assert.Equal(800, device.Measure(1, ref gain, out string unit));
        Assert.Equal((8.0, "mV"), (gain, unit));
        Assert.Equal(new MoveResult(0, 1.5), device.MoveTo(1.5, 1.0));
    }

    [Fact]
    public void GeneratedInterfaceCallsTheGeneratedCppService()
    {
        // Both sides generated from idl/device.toml: C# interface, C++ DeviceService.
        if (cpp.Endpoint is null) return;
        var device = Icp.Proxy<IcpSamples.Device.IDevice>(Endpoint);
        double gain = 3.0;
        Assert.Equal(600, device.Measure(2, ref gain, out string unit));
        Assert.Equal((3.0, "mV"), (gain, unit));
        Assert.Equal(new IcpSamples.Device.MoveResult(0, 2.5), device.MoveTo(2.5, 1.0));
    }

    [Fact]
    public void CppPlainFunction()
    {
        if (cpp.Endpoint is null) return;
        Assert.Equal(5, Icp.Call<int>(Endpoint, "Add", 2, 3));
        Assert.Equal(7, new IcpPeer(Endpoint, TimeoutMs: 2000).Call<int>("Add", 3, 4));
    }

    [Fact]
    public void CppRejectsAWrongSignature()
    {
        if (cpp.Endpoint is null) return;
        // Same name, but gain as in instead of in/out: a different signature.
        var wrong = new IcpMethod<Func<int, double, int>>("Measure");
        var call = wrong.Bind(Endpoint);
        var error = Assert.Throws<IcpException>(() => call(1, 2.0));
        Assert.Equal(IcpStatus.Protocol, error.Status);
    }
}
