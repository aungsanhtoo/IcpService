// eCAL evaluation, C# side (P/Invoke over the eCAL C API).
//   ecal_eval_cs server <service>
//   ecal_eval_cs client <service> [iterations]
//   ecal_eval_cs layout              (prints struct sizes for the layout check)
// Arguments travel as msgpack: request [channel, gain], response [code, newGain, unit].

using System.Buffers;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using EcalEval;
using MessagePack;

if (args.Length == 1 && args[0] == "layout")
{
    Console.WriteLine($"LAYOUT method_info={Unsafe.SizeOf<ServiceMethodInformation>()} response={Unsafe.SizeOf<ServiceResponse>()}");
    return 0;
}
if (args.Length < 2)
{
    Console.Error.WriteLine("usage: ecal_eval_cs server|client <service> [iterations]");
    return 2;
}

string mode = args[0], service = args[1];
int iterations = args.Length > 2 ? int.Parse(args[2], CultureInfo.InvariantCulture) : 2000;

unsafe
{
    uint components = Ecal.InitDefault;
    if (Ecal.Initialize($"ecal_eval_cs_{mode}", &components, 0) != 0)
    {
        Console.Error.WriteLine("ERROR cs: eCAL_Initialize failed");
        return 1;
    }
    nint methodName = Marshal.StringToCoTaskMemUTF8("measure");
    try
    {
        var method = new ServiceMethodInformation { MethodName = methodName };
        return mode == "server" ? Server.Run(service, &method) : Client.Run(service, &method, iterations);
    }
    catch (Exception ex)
    {
        Console.Error.WriteLine($"ERROR cs: {ex.Message}");
        return 1;
    }
    finally
    {
        Marshal.FreeCoTaskMem(methodName);
        Ecal.Finalize();
    }
}

static unsafe class Server
{
    public static int Run(string service, ServiceMethodInformation* method)
    {
        nint server = Ecal.ServerNew(service, 0);
        if (Ecal.ServerSetMethodCallback(server, method, &OnMeasure, null) != 0)
            throw new InvalidOperationException("SetMethodCallback failed");
        Console.WriteLine($"READY cs {service}");
        while (Ecal.Ok() != 0) Thread.Sleep(200);
        Ecal.ServerDelete(server);
        return 0;
    }

    [UnmanagedCallersOnly]
    private static int OnMeasure(ServiceMethodInformation* info, void* request, nuint requestLength,
                                 void** response, nuint* responseLength, void* user)
    {
        try
        {
            var reader = new MessagePackReader(new ReadOnlyMemory<byte>(
                new ReadOnlySpan<byte>(request, (int)requestLength).ToArray()));
            reader.ReadArrayHeader();
            reader.ReadInt32();                 // channel
            double gain = reader.ReadDouble();

            var buffer = new ArrayBufferWriter<byte>();
            var writer = new MessagePackWriter(buffer);
            writer.WriteArrayHeader(3);
            writer.Write(0);
            writer.Write(gain * 1.1);
            writer.Write("mV");
            writer.Flush();

            // eCAL frees the response with its own free(), so it must come from eCAL_Malloc.
            void* block = Ecal.Malloc((nuint)buffer.WrittenCount);
            buffer.WrittenSpan.CopyTo(new Span<byte>(block, buffer.WrittenCount));
            *response = block;
            *responseLength = (nuint)buffer.WrittenCount;
            return 0;
        }
        catch
        {
            return -1;                          // never let an exception cross into native code
        }
    }
}

static unsafe class Client
{
    public static int Run(string service, ServiceMethodInformation* method, int iterations)
    {
        nint client = Ecal.ClientNew(service, method, 1, 0);
        try
        {
            var deadline = Stopwatch.StartNew();
            while (Ecal.ClientIsConnected(client) == 0)
            {
                if (deadline.Elapsed > TimeSpan.FromSeconds(15)) throw new TimeoutException($"no server for service '{service}'");
                Thread.Sleep(50);
            }

            var (code, newGain, unit) = Call(client);
            bool ok = code == 0 && Math.Abs(newGain - 2.2) < 1e-9 && unit == "mV";

            var us = new List<double>(iterations);
            for (int i = 0; i < iterations; i++)
            {
                long t0 = Stopwatch.GetTimestamp();
                Call(client);
                us.Add(Stopwatch.GetElapsedTime(t0).TotalMicroseconds);
            }
            us.Sort();
            double Pct(double p) => us.Count == 0 ? 0 : us[(int)(p * (us.Count - 1))];
            Console.WriteLine(FormattableString.Invariant(
                $"RESULT lang=cs ok={(ok ? 1 : 0)} p50_us={Pct(0.50):F1} p99_us={Pct(0.99):F1}"));
            return ok ? 0 : 1;
        }
        finally
        {
            Ecal.ClientDelete(client);
        }
    }

    private static (int Code, double NewGain, string Unit) Call(nint client)
    {
        var request = new ArrayBufferWriter<byte>();
        var writer = new MessagePackWriter(request);
        writer.WriteArrayHeader(2);
        writer.Write(1);
        writer.Write(2.0);
        writer.Flush();

        ServiceResponse* responses = null;
        nuint count = 0;
        int timeout = 2000;
        fixed (byte* req = request.WrittenSpan)
        {
            if (Ecal.ClientCallWithResponse(client, "measure", req, (nuint)request.WrittenCount, &responses, &count, &timeout) != 0)
            {
                Ecal.Free(responses);
                throw new InvalidOperationException("call failed");
            }
        }
        try
        {
            if (count == 0 || responses[0].CallState != Ecal.CallStateExecuted)
                throw new InvalidOperationException("no executed response");
            var bytes = new ReadOnlySpan<byte>((void*)responses[0].Response, (int)responses[0].ResponseLength).ToArray();
            var reader = new MessagePackReader(new ReadOnlyMemory<byte>(bytes));
            reader.ReadArrayHeader();
            return (reader.ReadInt32(), reader.ReadDouble(), reader.ReadString() ?? "");
        }
        finally
        {
            Ecal.Free(responses);               // one block, allocated by eCAL
        }
    }
}
