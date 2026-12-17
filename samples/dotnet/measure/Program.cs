// C# sample of the device service (idl/device.toml), interchangeable with the C++ and Python
// samples: any client works with any server.
//
//   MeasureSample server [endpoint]    serves until its input is closed or Enter is pressed;
//                                      prints "listening on <endpoint>" once it accepts calls
//   MeasureSample client [--bench N] [endpoint]
//                                      calls the server; exit code 0 if every check passed.
//                                      --bench N then times N typed Measure calls and prints
//                                      "bench: Measure p50 <us> us p99 <us> us (N calls)"
//
// The endpoint defaults to tcp://127.0.0.1:5555. The library is found next to the program or
// through ICPSERVICE_DLL.

using IcpSamples.Device;   // generated from idl/device.toml: IDevice, MoveResult
using IcpService;

if (args.Length < 1 || args[0] is not ("server" or "client"))
{
    Console.Error.WriteLine("usage: MeasureSample server|client [endpoint]");
    return 2;
}
string endpoint = "tcp://127.0.0.1:5555";
int benchCalls = 0;
for (int i = 1; i < args.Length; i++)
{
    if (args[i] == "--bench" && i + 1 < args.Length) benchCalls = Math.Max(1, int.Parse(args[++i]));
    else endpoint = args[i];
}
try
{
    return args[0] == "server" ? Sample.Serve(endpoint) : Sample.RunClient(endpoint, benchCalls);
}
catch (IcpException ex)
{
    Console.Error.WriteLine($"MeasureSample: {ex.Message} (status {ex.Status})");
    return 1;
}

/// <summary>The device: implements the generated interface.</summary>
sealed class Device : IDevice
{
    public int Measure(int channel, ref double gain, out string unit)
    {
        if (channel is < 0 or > 7) throw new ArgumentOutOfRangeException(nameof(channel), $"no channel {channel}");
        gain = Math.Clamp(gain, 1.0, 8.0);   // the device supports gains 1 to 8
        unit = "mV";
        return (int)(100 * channel * gain);
    }

    public MoveResult MoveTo(double target, double speed) => speed <= 0 ? new(1, 0.0) : new(0, target);
}

static class Sample
{
    public static int Serve(string endpoint)
    {
        Icp.Serve<IDevice>(new Device());
        Icp.Serve("Add", (int a, int b) => a + b);   // a plain function: no definition needed
        Icp.Listen(endpoint);
        Console.WriteLine($"listening on {Icp.ListenEndpoint}");
        Console.Out.Flush();
        Console.In.ReadLine();   // Enter or end of input stops the server
        Icp.Shutdown();
        return 0;
    }

    static int failures;

    static void Expect(bool ok, string what)
    {
        Console.WriteLine($"  {what,-48} {(ok ? "ok" : "FAILED")}");
        if (!ok) failures++;
    }

    public static int RunClient(string peer, int benchCalls)
    {
        Console.WriteLine($"calling {peer}");

        // 1. One-line call of a plain function.
        int sum = Icp.Call<int>(peer, "Add", 2, 3);
        Console.WriteLine($"Add(2, 3) = {sum}");
        Expect(sum == 5, "plain call");

        // 2. Typed call through the generated interface: gain and unit are written back.
        var device = Icp.Proxy<IDevice>(peer);
        double gain = 12.0;   // more than the device supports
        int value = device.Measure(3, ref gain, out string unit);
        Console.WriteLine($"Measure(3, gain) = {value} {unit}, gain used {gain:F1}");
        Expect(value == 2400 && unit == "mV" && gain == 8.0, "in/out and out parameters");

        // 3. A struct as result.
        MoveResult move = device.MoveTo(12.5, 100.0);
        Console.WriteLine($"MoveTo(12.5, 100) = code {move.Code}, position {move.Position:F1}");
        Expect(move == new MoveResult(0, 12.5), "struct result");

        // 4. An error in the handler arrives as IcpRemoteException; arguments stay unchanged.
        gain = 2.0;
        try
        {
            device.Measure(42, ref gain, out unit);
            Expect(false, "remote error");
        }
        catch (IcpRemoteException ex)
        {
            Console.WriteLine($"Measure(42, gain) failed: {ex.Message}");
            Expect(gain == 2.0, "remote error, arguments unchanged");
        }

        // 5. A peer keeps the endpoint and the timeout.
        var peerWithTimeout = new IcpPeer(peer, 1000);
        Expect(peerWithTimeout.Call<int>("Add", 40, 2) == 42, "peer with timeout");

        Console.WriteLine(failures == 0 ? "all checks passed" : $"{failures} check(s) failed");
        if (benchCalls > 0 && failures == 0) Bench(device, benchCalls);
        return failures == 0 ? 0 : 1;
    }

    /// <summary>Times typed calls after a warm-up; prints the median and the 99th percentile.</summary>
    static void Bench(IDevice device, int calls)
    {
        double gain = 2.0;
        for (int i = 0; i < 200; i++) device.Measure(1, ref gain, out _);
        var us = new double[calls];
        for (int i = 0; i < calls; i++)
        {
            long start = System.Diagnostics.Stopwatch.GetTimestamp();
            device.Measure(1, ref gain, out _);
            us[i] = System.Diagnostics.Stopwatch.GetElapsedTime(start).TotalMicroseconds;
        }
        Array.Sort(us);
        Console.WriteLine(FormattableString.Invariant(
            $"bench: Measure p50 {us[calls / 2]:F1} us p99 {us[calls * 99 / 100]:F1} us ({calls} calls)"));
    }
}
