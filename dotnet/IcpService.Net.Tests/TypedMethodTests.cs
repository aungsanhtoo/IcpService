using System.Buffers;
using MessagePack;

namespace IcpService.Tests;

/// <summary>Typed methods at byte level: descriptions, signature hash, DLL-side checks.</summary>
public class TypedMethodTests
{
    // int Measure(int channel, ref double gain, out string unit): the M0 test case.
    private static readonly IcpMethod Measure = new("Measure", 1, IcpType.I32,
        new IcpParam("channel", IcpType.I32),
        new IcpParam("gain", IcpType.F64, IcpDirection.InOut),
        new IcpParam("unit", IcpType.String, IcpDirection.Out));

    [Fact]
    public void SignatureMatchesGoldenValue()
    {
        // Measure@1(in i32,inout f64,out string)->i32, same value as the native test.
        Assert.Equal(0x32ca1932fce7092fUL, Measure.Signature);
    }

    [Fact]
    public void ParameterNamesAreNotPartOfTheSignature()
    {
        var renamed = new IcpMethod("Measure", 1, IcpType.I32,
            new IcpParam("ch", IcpType.I32),
            new IcpParam("g", IcpType.F64, IcpDirection.InOut),
            new IcpParam("u", IcpType.String, IcpDirection.Out));
        Assert.Equal(Measure.Signature, renamed.Signature);

        var version2 = new IcpMethod("Measure", 2, IcpType.I32, Measure.Parameters);
        Assert.NotEqual(Measure.Signature, version2.Signature);
    }

    [Fact]
    public void InvalidDescriptionThrows()
    {
        var optionalOut = new IcpMethod("Bad", 1, IcpType.Void,
            new IcpParam("x", IcpType.I32, IcpDirection.Out, Optional: true));
        var error = Assert.Throws<IcpException>(() => optionalOut.Signature);
        Assert.Equal(IcpStatus.InvalidArgument, error.Status);
    }

    [Fact]
    public void RemoteReferenceIsRefusedUntilItsPhase()
    {
        var method = new IcpMethod("Open", 1, IcpType.Void,
            new IcpParam("session", IcpType.Object, TypeName: "Session", Pass: IcpPassMode.RemoteRef));
        using var server = new IcpServer("tcp://127.0.0.1:0");
        Assert.Throws<IcpException>(() => server.RegisterRaw(method, _ => null));
        // The failed registration leaves the name free.
        server.RegisterRaw("Open", _ => null);
    }

    [Fact]
    public void TypedCallChecksSignatureAndArguments()
    {
        using var server = new IcpServer("tcp://127.0.0.1:0");
        server.RegisterRaw(Measure, MeasureHandler);
        server.Start();
        using var client = IcpClient.Connect(server.Endpoint!);

        var reply = client.CallRaw("Measure", Request(Measure.Signature, 1, 2.0));
        var reader = new MessagePackReader(reply);
        Assert.Equal(2, reader.ReadMapHeader());
        Assert.Equal("r", reader.ReadString());
        Assert.Equal(0, reader.ReadInt32());
        Assert.Equal("o", reader.ReadString());
        Assert.Equal(2, reader.ReadArrayHeader());
        Assert.Equal(2.2, reader.ReadDouble(), 9);
        Assert.Equal("mV", reader.ReadString());

        var mismatch = Assert.Throws<IcpException>(() =>
            client.CallRaw("Measure", Request(0x1234, 1, 2.0)));
        Assert.Equal(IcpStatus.Protocol, mismatch.Status);
        Assert.Contains("signature mismatch", mismatch.Message);

        var tooFew = Assert.Throws<IcpException>(() =>
            client.CallRaw("Measure", Request(Measure.Signature, 1, null)));
        Assert.Equal(IcpStatus.Protocol, tooFew.Status);
    }

    private static byte[] MeasureHandler(ReadOnlySpan<byte> request)
    {
        var reader = new MessagePackReader(request.ToArray());
        double gain = 0;
        int pairs = reader.ReadMapHeader();
        for (int i = 0; i < pairs; i++)
        {
            if (reader.ReadString() == "a")
            {
                reader.ReadArrayHeader();
                reader.ReadInt32();
                gain = reader.ReadDouble();
            }
            else reader.Skip();
        }
        var buffer = new ArrayBufferWriter<byte>();
        var w = new MessagePackWriter(buffer);
        w.WriteMapHeader(2);
        w.Write("r"); w.Write(0);
        w.Write("o"); w.WriteArrayHeader(2); w.Write(gain * 1.1); w.Write("mV");
        w.Flush();
        return buffer.WrittenSpan.ToArray();
    }

    /// <summary>{ "sig": sig, "a": [channel, gain] }, or [channel] without a gain.</summary>
    private static byte[] Request(ulong sig, int channel, double? gain)
    {
        var buffer = new ArrayBufferWriter<byte>();
        var w = new MessagePackWriter(buffer);
        w.WriteMapHeader(2);
        w.Write("sig"); w.Write(sig);
        w.Write("a"); w.WriteArrayHeader(gain is null ? 1 : 2);
        w.Write(channel);
        if (gain is { } g) w.Write(g);
        w.Flush();
        return buffer.WrittenSpan.ToArray();
    }
}
