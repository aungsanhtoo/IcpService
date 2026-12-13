// gRPC evaluation, C# side.
//   grpc_eval_cs server <port>    ASP.NET Core (Kestrel), HTTP/2 without TLS
//   grpc_eval_cs client <port> [iterations]

using System.Diagnostics;
using System.Globalization;
using Grpc.Core;
using Grpc.Net.Client;
using GrpcEval;
using Microsoft.AspNetCore.Server.Kestrel.Core;

if (args.Length < 2)
{
    Console.Error.WriteLine("usage: grpc_eval_cs server|client <port> [iterations]");
    return 2;
}

string mode = args[0];
int port = int.Parse(args[1], CultureInfo.InvariantCulture);
int iterations = args.Length > 2 ? int.Parse(args[2], CultureInfo.InvariantCulture) : 2000;

try
{
    return mode == "server" ? RunServer(port) : RunClient(port, iterations);
}
catch (Exception ex)
{
    Console.Error.WriteLine($"ERROR cs: {ex.Message}");
    return 1;
}

static int RunServer(int port)
{
    var builder = WebApplication.CreateSlimBuilder();
    builder.Logging.ClearProviders();
    builder.WebHost.ConfigureKestrel(k =>
        k.Listen(System.Net.IPAddress.Loopback, port, o => o.Protocols = HttpProtocols.Http2));
    builder.Services.AddGrpc();
    var app = builder.Build();
    app.MapGrpcService<DeviceService>();
    app.Start();
    Console.WriteLine($"READY cs {port}");
    app.WaitForShutdown();
    return 0;
}

static int RunClient(int port, int iterations)
{
    using var channel = GrpcChannel.ForAddress($"http://127.0.0.1:{port}");
    var device = new DeviceClientWrapper(new Device.DeviceClient(channel));

    // Wait (up to 15 s) for the server to accept calls.
    var deadline = Stopwatch.StartNew();
    double gain = 2.0;
    int code;
    string unit;
    while (true)
    {
        try { code = device.Measure(1, ref gain, out unit); break; }
        catch (RpcException) when (deadline.Elapsed < TimeSpan.FromSeconds(15)) { Thread.Sleep(100); }
    }
    bool ok = code == 0 && Math.Abs(gain - 2.2) < 1e-9 && unit == "mV";

    var us = new List<double>(iterations);
    for (int i = 0; i < iterations; i++)
    {
        double g = 2.0;
        long t0 = Stopwatch.GetTimestamp();
        device.Measure(1, ref g, out _);
        us.Add(Stopwatch.GetElapsedTime(t0).TotalMicroseconds);
    }
    us.Sort();
    double Pct(double p) => us.Count == 0 ? 0 : us[(int)(p * (us.Count - 1))];
    Console.WriteLine(FormattableString.Invariant(
        $"RESULT lang=cs ok={(ok ? 1 : 0)} p50_us={Pct(0.50):F1} p99_us={Pct(0.99):F1}"));
    return ok ? 0 : 1;
}

sealed class DeviceService : Device.DeviceBase
{
    public override Task<MeasureReply> Measure(MeasureRequest request, ServerCallContext context) =>
        Task.FromResult(new MeasureReply { Code = 0, Gain = request.Gain * 1.1, Unit = "mV" });
}

/// <summary>The thin wrapper: gives the generated stub the ref/out signature of the test case.</summary>
sealed class DeviceClientWrapper(Device.DeviceClient client)
{
    public int Measure(int channel, ref double gain, out string unit)
    {
        var reply = client.Measure(new MeasureRequest { Channel = channel, Gain = gain },
                                   deadline: DateTime.UtcNow.AddSeconds(2));
        gain = reply.Gain;
        unit = reply.Unit;
        return reply.Code;
    }
}
