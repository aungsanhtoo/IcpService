// IcpService benchmark, C# side: P/Invoke over the C interface of icpservice.dll.
//   icp_bench_cs server <endpoint>
//   icp_bench_cs client <endpoint> [iterations]
//
// The typed Measure method of the M0 evaluation (report Section 22.5), layout of report 22.4:
//   request { "sig": hash, "a": [channel, gain] }   reply { "r": code, "o": [gain, unit] }
// The DLL is taken from ICPSERVICE_DLL. This stands in for the C# binding of Phase 2.

using System.Buffers;
using System.Diagnostics;
using System.Globalization;
using System.Reflection;
using System.Runtime.InteropServices;
using MessagePack;

NativeLibrary.SetDllImportResolver(Assembly.GetExecutingAssembly(), (name, _, _) =>
    name == Icp.Lib && Environment.GetEnvironmentVariable("ICPSERVICE_DLL") is { Length: > 0 } path
        ? NativeLibrary.Load(path) : 0);

if (args.Length < 2)
{
    Console.Error.WriteLine("usage: icp_bench_cs server|client <endpoint> [iterations]");
    return 2;
}
string mode = args[0], endpoint = args[1];
try
{
    return mode == "server"
        ? Server.Run(endpoint)
        : Client.Run(endpoint, args.Length > 2 ? int.Parse(args[2], CultureInfo.InvariantCulture) : 2000);
}
catch (Exception ex)
{
    Console.Error.WriteLine($"ERROR cs: {ex.Message}");
    return 1;
}

[StructLayout(LayoutKind.Sequential)]
unsafe struct ParamDesc
{
    public byte* Name; public int Type; public byte* TypeName; public byte* TypeText;
    public int Dir; public int Pass; public int Optional;
}

[StructLayout(LayoutKind.Sequential)]
unsafe struct MethodDesc
{
    public uint StructSize; public byte* Method; public uint Version;
    public ParamDesc* Params; public nuint ParamCount; public ParamDesc Result;
}

static unsafe partial class Icp
{
    public const string Lib = "icpservice";

    [LibraryImport(Lib)] public static partial nint icp_last_error();
    [LibraryImport(Lib)] public static partial int icp_method_signature(MethodDesc* desc, ulong* hash);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    public static partial int icp_server_create(string endpoint, string? token, out nint server);
    [LibraryImport(Lib)]
    public static partial int icp_server_register_typed(nint server, MethodDesc* desc,
        delegate* unmanaged<byte*, nuint, nint, nint, int> fn, nint user);
    [LibraryImport(Lib)] public static partial int icp_server_start(nint server, int workers);
    [LibraryImport(Lib)] public static partial nint icp_server_endpoint(nint server);
    [LibraryImport(Lib)] public static partial int icp_reply_set(nint reply, byte* data, nuint len);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    public static partial int icp_reply_error(nint reply, string message);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    public static partial int icp_client_connect(string endpoint, string? token, int timeoutMs, out nint client);
    [LibraryImport(Lib)]
    public static partial int icp_client_call(nint client, byte* method, byte* req, nuint reqLen,
                                              byte** resp, nuint* respLen, int timeoutMs);
    [LibraryImport(Lib)] public static partial void icp_buffer_free(byte* buf);

    public static void Check(int status)
    {
        if (status != 0)
            throw new InvalidOperationException($"icpservice error {status}: {Marshal.PtrToStringUTF8(icp_last_error())}");
    }

    // int Measure(int channel, ref double gain, out string unit). Strings and arrays are
    // allocated once and never freed: the descriptor lives as long as the process.
    public static readonly MethodDesc* Measure = CreateMeasure();
    public static readonly ulong Signature = ComputeSignature();
    public static readonly byte* MethodName = Utf8("Measure");

    static byte* Utf8(string s)
    {
        var bytes = System.Text.Encoding.UTF8.GetBytes(s + "\0");
        var p = (byte*)NativeMemory.Alloc((nuint)bytes.Length);
        bytes.CopyTo(new Span<byte>(p, bytes.Length));
        return p;
    }

    static MethodDesc* CreateMeasure()
    {
        var ps = (ParamDesc*)NativeMemory.AllocZeroed((nuint)(3 * sizeof(ParamDesc)));
        ps[0] = new ParamDesc { Name = Utf8("channel"), Type = 2, Dir = 0 };   // in i32
        ps[1] = new ParamDesc { Name = Utf8("gain"), Type = 5, Dir = 2 };      // inout f64
        ps[2] = new ParamDesc { Name = Utf8("unit"), Type = 6, Dir = 1 };      // out string
        var d = (MethodDesc*)NativeMemory.AllocZeroed((nuint)sizeof(MethodDesc));
        d->StructSize = (uint)sizeof(MethodDesc);
        d->Method = Utf8("Measure");
        d->Version = 1;
        d->Params = ps;
        d->ParamCount = 3;
        d->Result = new ParamDesc { Name = Utf8(""), Type = 2, Dir = 1 };       // returns i32
        return d;
    }

    static ulong ComputeSignature()
    {
        ulong hash;
        Check(icp_method_signature(Measure, &hash));
        return hash;
    }
}

static unsafe class Server
{
    public static int Run(string endpoint)
    {
        Icp.Check(Icp.icp_server_create(endpoint, null, out nint server));
        Icp.Check(Icp.icp_server_register_typed(server, Icp.Measure, &OnMeasure, 0));
        Icp.Check(Icp.icp_server_start(server, 0));
        Console.WriteLine($"READY cs {Marshal.PtrToStringUTF8(Icp.icp_server_endpoint(server))}");
        Thread.Sleep(Timeout.Infinite);   // stopped by the runner
        return 0;
    }

    [UnmanagedCallersOnly]
    static int OnMeasure(byte* req, nuint len, nint reply, nint user)
    {
        try
        {
            var reader = new MessagePackReader(new ReadOnlyMemory<byte>(new ReadOnlySpan<byte>(req, (int)len).ToArray()));
            double gain = 0;
            int pairs = reader.ReadMapHeader();
            for (int i = 0; i < pairs; i++)
            {
                if (reader.ReadString() == "a")
                {
                    reader.ReadArrayHeader();
                    reader.ReadInt32();             // channel
                    gain = reader.ReadDouble();
                }
                else reader.Skip();
            }

            var buffer = new ArrayBufferWriter<byte>(64);
            var writer = new MessagePackWriter(buffer);
            writer.WriteMapHeader(2);
            writer.Write("r");
            writer.Write(0);
            writer.Write("o");
            writer.WriteArrayHeader(2);
            writer.Write(gain * 1.1);
            writer.Write("mV");
            writer.Flush();
            fixed (byte* p = buffer.WrittenSpan)
                return Icp.icp_reply_set(reply, p, (nuint)buffer.WrittenCount);
        }
        catch (Exception ex)
        {
            Icp.icp_reply_error(reply, ex.Message);   // never let an exception cross into native code
            return 0;
        }
    }
}

static unsafe class Client
{
    public static int Run(string endpoint, int iterations)
    {
        nint client;
        var wait = Stopwatch.StartNew();
        while (Icp.icp_client_connect(endpoint, null, 2000, out client) != 0)
        {
            if (wait.Elapsed > TimeSpan.FromSeconds(15)) throw new TimeoutException($"no server at {endpoint}");
            Thread.Sleep(50);
        }

        var (code, newGain, unit) = Measure(client, 1, 2.0);
        bool ok = code == 0 && Math.Abs(newGain - 2.2) < 1e-9 && unit == "mV";
        var us = new List<double>(iterations);
        for (int i = 0; i < iterations; i++)
        {
            long t0 = Stopwatch.GetTimestamp();
            Measure(client, 1, 2.0);
            us.Add(Stopwatch.GetElapsedTime(t0).TotalMicroseconds);
        }
        us.Sort();
        double Pct(double p) => us.Count == 0 ? 0 : us[(int)(p * (us.Count - 1))];
        Console.WriteLine(FormattableString.Invariant(
            $"RESULT lang=cs ok={(ok ? 1 : 0)} p50_us={Pct(0.50):F1} p99_us={Pct(0.99):F1}"));
        return ok ? 0 : 1;
    }

    static (int Code, double Gain, string Unit) Measure(nint client, int channel, double gain)
    {
        var request = new ArrayBufferWriter<byte>(64);
        var writer = new MessagePackWriter(request);
        writer.WriteMapHeader(2);
        writer.Write("sig");
        writer.Write(Icp.Signature);
        writer.Write("a");
        writer.WriteArrayHeader(2);
        writer.Write(channel);
        writer.Write(gain);
        writer.Flush();

        byte* resp = null;
        nuint respLen = 0;
        fixed (byte* req = request.WrittenSpan)
            Icp.Check(Icp.icp_client_call(client, Icp.MethodName, req, (nuint)request.WrittenCount, &resp, &respLen, 5000));
        try
        {
            var reader = new MessagePackReader(new ReadOnlyMemory<byte>(new ReadOnlySpan<byte>(resp, (int)respLen).ToArray()));
            int code = 0;
            double newGain = 0;
            string unit = "";
            int pairs = reader.ReadMapHeader();
            for (int i = 0; i < pairs; i++)
            {
                switch (reader.ReadString())
                {
                    case "r": code = reader.ReadInt32(); break;
                    case "o":
                        reader.ReadArrayHeader();
                        newGain = reader.ReadDouble();
                        unit = reader.ReadString() ?? "";
                        break;
                    default: reader.Skip(); break;
                }
            }
            return (code, newGain, unit);
        }
        finally
        {
            Icp.icp_buffer_free(resp);
        }
    }
}
