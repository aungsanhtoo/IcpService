using System.Buffers;
using MessagePack;

namespace IcpService;

/// <summary>
/// A typed method described by a delegate type: parameters, directions and result come
/// from <typeparamref name="TDelegate"/>, names included. <c>ref</c> is in/out, <c>out</c> is
/// out (copy-in, copy-out). Caller and server share the definition.
/// <code>
/// public delegate int MeasureFn(int channel, ref double gain, out string unit);
/// static readonly IcpMethod&lt;MeasureFn&gt; Measure = new("Measure");
///
/// Icp.Serve(Measure, (int channel, ref double gain, out string unit) => { gain *= 1.1; unit = "mV"; return 0; });
///
/// MeasureFn measure = Measure.Bind("tcp://127.0.0.1:5555");
/// int code = measure(1, ref gain, out string unit);
/// </code>
/// </summary>
public sealed class IcpMethod<TDelegate> : IcpMethod where TDelegate : Delegate
{
    private readonly DelegateShape _shape;
    private readonly int _sent;       // in and in/out: request "a"
    private readonly int _returned;   // out and in/out: reply "o"

    /// <param name="name">Method name, the same in every language.</param>
    /// <param name="version">Method version, starting at 1; part of the signature.</param>
    public IcpMethod(string name, uint version = 1)
        : this(name, version, new DelegateShape(typeof(TDelegate))) { }

    private IcpMethod(string name, uint version, DelegateShape shape)
        : base(name, version, ResultOf(shape), ParamsOf(shape))
    {
        _shape = shape;
        _sent = shape.Directions.Count(d => d != IcpDirection.Out);
        _returned = shape.Directions.Count(d => d != IcpDirection.In);
    }

    private static IcpParam ResultOf(DelegateShape shape)
    {
        var (type, typeName, elem) = Codec.Describe(shape.Return);
        return new IcpParam("", type, IcpDirection.Out, typeName, elem);
    }

    private static IcpParam[] ParamsOf(DelegateShape shape) => shape.Types.Select((t, i) =>
    {
        var (type, typeName, elem) = Codec.Describe(t);
        return new IcpParam(shape.Names[i], type, shape.Directions[i], typeName, elem);
    }).ToArray();

    /// <summary>A delegate that calls this method on <paramref name="peer"/> through the
    /// connection pool. Out and ref arguments are written after the call, only if it succeeds.</summary>
    public TDelegate Bind(string peer, int timeoutMs = IcpClient.DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(peer);
        ulong sig = Signature;   // fails here, not at the first call, if the description is invalid
        return Invoker.ForCaller<TDelegate>(_shape, sent => ReadReply(Icp.CallRaw(peer, Name, MakeRequest(sig, sent), timeoutMs)));
    }

    /// <summary>A delegate that calls this method through a level 2 client.</summary>
    public TDelegate Bind(IcpClient client, int timeoutMs = IcpClient.DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(client);
        ulong sig = Signature;
        return Invoker.ForCaller<TDelegate>(_shape, sent => ReadReply(client.CallRaw(Name, MakeRequest(sig, sent), timeoutMs)));
    }

    /// <summary>{ "sig": hash, "a": [in and in/out values] }</summary>
    private byte[] MakeRequest(ulong sig, object?[] sent)
    {
        var buffer = new ArrayBufferWriter<byte>(64);
        var writer = new MessagePackWriter(buffer);
        writer.WriteMapHeader(2);
        writer.Write("sig");
        writer.Write(sig);
        writer.Write("a");
        writer.WriteArrayHeader(_sent);
        for (int i = 0, k = 0; i < _shape.Count; i++)
            if (_shape.Directions[i] != IcpDirection.Out)
                Codec.Write(ref writer, _shape.Types[i], sent[k++]);
        writer.Flush();
        return buffer.WrittenSpan.ToArray();
    }

    /// <summary>{ "r": result, "o": [...] } → [result, out and in/out values]. Everything is
    /// decoded before any argument is written back.</summary>
    private object?[] ReadReply(byte[] reply)
    {
        var values = new object?[1 + _returned];
        bool haveR = false, haveO = false;
        try
        {
            var reader = new MessagePackReader(reply);
            int pairs = reader.ReadMapHeader();
            for (int p = 0; p < pairs; p++)
            {
                switch (reader.ReadString())
                {
                    case "r":
                        haveR = true;
                        if (_shape.Return == typeof(void)) reader.Skip();
                        else values[0] = Codec.Read(ref reader, _shape.Return, $"'{Name}' result", IcpStatus.Protocol);
                        break;
                    case "o":
                        haveO = true;
                        if (reader.ReadArrayHeader() != _returned) throw Malformed();
                        for (int i = 0, k = 1; i < _shape.Count; i++)
                            if (_shape.Directions[i] != IcpDirection.In)
                                values[k++] = Codec.Read(ref reader, _shape.Types[i], $"'{Name}' value '{_shape.Names[i]}'", IcpStatus.Protocol);
                        break;
                    default:
                        reader.Skip();
                        break;
                }
            }
        }
        catch (Exception ex) when (ex is MessagePackSerializationException or EndOfStreamException or InvalidOperationException)
        {
            throw Malformed();
        }
        if (!haveR || !haveO) throw Malformed();
        return values;
    }

    private IcpException Malformed() => new(IcpStatus.Protocol, $"'{Name}': malformed typed reply");

    /// <summary>Server side: decodes "a", runs the handler, encodes { r, o }.</summary>
    internal IcpHandler Handler(TDelegate fn)
    {
        ArgumentNullException.ThrowIfNull(fn);
        var run = Invoker.ForHandler(fn, _shape);
        return request =>
        {
            var values = new object?[_shape.Count];
            bool haveA = false;
            var reader = new MessagePackReader(request.ToArray());   // layout already checked by the DLL
            int pairs = reader.ReadMapHeader();
            for (int p = 0; p < pairs; p++)
            {
                if (reader.ReadString() != "a") { reader.Skip(); continue; }
                haveA = true;
                if (reader.ReadArrayHeader() != _sent)
                    throw new IcpException(IcpStatus.InvalidArgument, $"'{Name}': malformed typed request");
                for (int i = 0; i < _shape.Count; i++)
                    if (_shape.Directions[i] != IcpDirection.Out)
                        values[i] = Codec.Read(ref reader, _shape.Types[i], $"'{Name}' argument '{_shape.Names[i]}'",
                                               IcpStatus.InvalidArgument);
            }
            if (!haveA) throw new IcpException(IcpStatus.InvalidArgument, $"'{Name}': malformed typed request");

            object? result = run(values);

            var buffer = new ArrayBufferWriter<byte>(64);
            var writer = new MessagePackWriter(buffer);
            writer.WriteMapHeader(2);
            writer.Write("r");
            if (_shape.Return == typeof(void)) writer.WriteNil();
            else Codec.Write(ref writer, _shape.Return, result);
            writer.Write("o");
            writer.WriteArrayHeader(_returned);
            for (int i = 0; i < _shape.Count; i++)
                if (_shape.Directions[i] != IcpDirection.In)
                    Codec.Write(ref writer, _shape.Types[i], values[i]);
            writer.Flush();
            return buffer.WrittenSpan.ToArray();
        };
    }
}
