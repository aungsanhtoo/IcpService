namespace IcpService;

/// <summary>
/// A peer with a fixed timeout, for plain-function calls through the connection pool
/// (C++: <c>icp::proxy</c>).
/// <code>
/// var device = new IcpPeer("tcp://pc-b:5555", timeoutMs: 1000);
/// int sum = device.Call&lt;int&gt;("Add", 2, 3);
/// </code>
/// </summary>
/// <param name="Peer">Endpoint such as <c>tcp://pc-b:5555</c>.</param>
/// <param name="TimeoutMs">Covers connecting and each call; negative waits without limit.</param>
public sealed record IcpPeer(string Peer, int TimeoutMs = IcpClient.DefaultTimeoutMs)
{
    public string Peer { get; } = Peer ?? throw new ArgumentNullException(nameof(Peer));

    /// <summary>Calls a plain function and returns its result.</summary>
    public T Call<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(Icp.CallRaw(Peer, method, Codec.PackArgs(args), TimeoutMs), method, Source);

    /// <summary>Calls a plain function and ignores its result.</summary>
    public void Call(string method, params object?[] args) =>
        Icp.CallRaw(Peer, method, Codec.PackArgs(args), TimeoutMs);

    /// <summary>Asynchronous <see cref="Call{T}"/>; errors come from the task.</summary>
    public async Task<T> CallAsync<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(await Icp.CallRawAsync(Peer, method, Codec.PackArgs(args), TimeoutMs).ConfigureAwait(false), method,
                        Source);

    /// <summary>Asynchronous <see cref="Call"/>: the result is ignored.</summary>
    public Task CallAsync(string method, params object?[] args) =>
        Icp.CallRawAsync(Peer, method, Codec.PackArgs(args), TimeoutMs);

    /// <summary>Cancellable <see cref="CallAsync{T}(string, object?[])"/>.</summary>
    public async Task<T> CallAsync<T>(string method, CancellationToken cancellationToken, params object?[] args) =>
        Codec.Unpack<T>(await Icp.CallRawAsync(Peer, method, Codec.PackArgs(args), TimeoutMs, cancellationToken)
                            .ConfigureAwait(false), method, Source);

    private RefSource Source => new(Peer, null, TimeoutMs);
}
