// Ice evaluation, C# side.
//   ice_eval_cs server <port>
//   ice_eval_cs client <port> [iterations]
// The client checks the result and prints one line:
//   RESULT lang=cs ok=1 p50_us=.. p99_us=..

using System.Diagnostics;
using System.Globalization;

if (args.Length < 2)
{
    Console.Error.WriteLine("usage: ice_eval_cs server|client <port> [iterations]");
    return 2;
}

string mode = args[0], port = args[1];
int iterations = args.Length > 2 ? int.Parse(args[2], CultureInfo.InvariantCulture) : 2000;

try
{
    using Ice.Communicator communicator = Ice.Util.initialize();

    if (mode == "server")
    {
        var adapter = communicator.createObjectAdapterWithEndpoints("Device", $"tcp -h 127.0.0.1 -p {port}");
        adapter.add(new DeviceI(), Ice.Util.stringToIdentity("device"));
        adapter.activate();
        Console.WriteLine($"READY cs {port}");
        communicator.waitForShutdown();
        return 0;
    }

    Eval.DevicePrx device = Eval.DevicePrxHelper.createProxy(communicator, $"device:tcp -h 127.0.0.1 -p {port}");

    int code = device.measure(1, 2.0, out double newGain, out string unit);
    bool ok = code == 0 && Math.Abs(newGain - 2.2) < 1e-9 && unit == "mV";

    var us = new List<double>(iterations);
    for (int i = 0; i < iterations; i++)
    {
        long t0 = Stopwatch.GetTimestamp();
        device.measure(1, 2.0, out _, out _);
        us.Add(Stopwatch.GetElapsedTime(t0).TotalMicroseconds);
    }
    us.Sort();
    double Pct(double p) => us.Count == 0 ? 0 : us[(int)(p * (us.Count - 1))];
    Console.WriteLine(FormattableString.Invariant(
        $"RESULT lang=cs ok={(ok ? 1 : 0)} p50_us={Pct(0.50):F1} p99_us={Pct(0.99):F1}"));
    return ok ? 0 : 1;
}
catch (Exception ex)
{
    Console.Error.WriteLine($"ERROR cs: {ex.Message}");
    return 1;
}

sealed class DeviceI : Eval.DeviceDisp_
{
    public override int measure(int channel, double gain, out double newGain, out string unit, Ice.Current current)
    {
        newGain = gain * 1.1;
        unit = "mV";
        return 0;
    }
}
