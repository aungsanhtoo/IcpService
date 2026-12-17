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
    private readonly TypedCodec _codec;

    /// <param name="name">Method name, the same in every language.</param>
    /// <param name="version">Method version, starting at 1; part of the signature.</param>
    public IcpMethod(string name, uint version = 1)
        : this(name, version, new DelegateShape(typeof(TDelegate))) { }

    private IcpMethod(string name, uint version, DelegateShape shape)
        : base(name, version, TypedCodec.Describe(shape).Result, TypedCodec.Describe(shape).Params)
    {
        _shape = shape;
        _codec = new TypedCodec(name, shape);
    }

    /// <summary>A delegate that calls this method on <paramref name="peer"/> through the
    /// connection pool. Out and ref arguments are written after the call, only if it succeeds.</summary>
    public TDelegate Bind(string peer, int timeoutMs = IcpClient.DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(peer);
        ulong sig = Signature;   // fails here, not at the first call, if the description is invalid
        return Invoker.ForCaller<TDelegate>(_shape, sent => _codec.ReadReply(Icp.CallRaw(peer, Name, _codec.MakeRequest(sig, sent), timeoutMs)));
    }

    /// <summary>A delegate that calls this method through a level 2 client.</summary>
    public TDelegate Bind(IcpClient client, int timeoutMs = IcpClient.DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(client);
        ulong sig = Signature;
        return Invoker.ForCaller<TDelegate>(_shape, sent => _codec.ReadReply(client.CallRaw(Name, _codec.MakeRequest(sig, sent), timeoutMs)));
    }

    /// <summary>Server side: decodes "a", runs the handler, encodes { r, o }.</summary>
    internal IcpHandler Handler(TDelegate fn)
    {
        ArgumentNullException.ThrowIfNull(fn);
        return _codec.Handler(Invoker.ForHandler(fn, _shape));
    }
}
