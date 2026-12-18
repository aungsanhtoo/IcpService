using System.Buffers;
using MessagePack;

namespace IcpService;

/// <summary>The typed wire layout of one method, shared by <see cref="IcpMethod{TDelegate}"/>
/// and interface proxies: request { "sig", "a" }, reply { "r", "o" }.</summary>
internal sealed class TypedCodec
{
    private readonly DelegateShape _shape;
    private readonly int _sent;       // in and in/out: request "a"
    private readonly int _returned;   // out and in/out: reply "o"

    public TypedCodec(string name, DelegateShape shape)
    {
        Name = name;
        _shape = shape;
        _sent = shape.Directions.Count(d => d != IcpDirection.Out);
        _returned = shape.Directions.Count(d => d != IcpDirection.In);
    }

    public string Name { get; }

    /// <summary>The wire description of a shape: result and parameters.</summary>
    public static (IcpParam Result, IcpParam[] Params) Describe(DelegateShape shape)
    {
        var (type, typeName, text) = Codec.Describe(shape.Return);
        var result = new IcpParam("", type, IcpDirection.Out, typeName, text);
        var ps = shape.Types.Select((t, i) =>
        {
            var (pt, pn, px) = Codec.Describe(t);
            return new IcpParam(shape.Names[i], pt, shape.Directions[i], pn, px);
        }).ToArray();
        return (result, ps);
    }

    /// <summary>{ "sig": hash, "a": [in and in/out values] }</summary>
    public byte[] MakeRequest(ulong sig, object?[] sent)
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
    public object?[] ReadReply(byte[] reply)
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
    public IcpHandler Handler(Func<object?[], object?> run)
    {
        return request =>
        {
            var values = ReadValues(request);
            return WriteReply(run(values), values);
        };
    }

    /// <summary>Server side of a method returning Task or Task&lt;T&gt; (in parameters only).</summary>
    public IcpAsyncHandler AsyncHandler(Func<object?[], object?> run)
    {
        var resultOf = Invoker.TaskResult(_shape.Return);
        return async request =>
        {
            var values = ReadValues(request.Span);
            var task = (Task?)run(values) ?? throw new InvalidOperationException($"'{Name}' returned a null task");
            await task.ConfigureAwait(false);
            return WriteReply(resultOf(task), values);
        };
    }

    private object?[] ReadValues(ReadOnlySpan<byte> request)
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
        return values;
    }

    private byte[] WriteReply(object? result, object?[] values)
    {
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
    }
}
