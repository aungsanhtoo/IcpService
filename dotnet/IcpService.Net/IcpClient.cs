namespace IcpService;

/// <summary>
/// A connection to one server (level 2, <c>icp_client_*</c>). Thread-safe: several threads
/// may call at the same time. Most applications use <see cref="Icp.Call{T}"/> instead,
/// which keeps connections in a pool.
/// </summary>
public sealed class IcpClient : IDisposable
{
    /// <summary>Default timeout of calls and connecting, in milliseconds.</summary>
    public const int DefaultTimeoutMs = 5000;

    private readonly ClientHandle _handle;

    private IcpClient(ClientHandle handle) => _handle = handle;

    /// <summary>Connects to a server endpoint (see <see cref="IcpServer(string, string?)"/>).</summary>
    /// <param name="endpoint">For example <c>tcp://127.0.0.1:5555</c> or <c>pipe://Name</c>.</param>
    /// <param name="authToken">The server's token, or null.</param>
    /// <param name="timeoutMs">Time allowed to connect; negative waits without limit.</param>
    public static IcpClient Connect(string endpoint, string? authToken = null, int timeoutMs = DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(endpoint);
        int status = Native.icp_client_connect(endpoint, authToken, timeoutMs, out var handle);
        if (status != 0)
        {
            var error = IcpException.From(status);
            handle.Dispose();
            throw error;
        }
        return new IcpClient(handle);
    }

    /// <summary>Timeout of <see cref="Call{T}"/> and <see cref="Call"/>, in milliseconds
    /// (negative: no limit).</summary>
    public int TimeoutMs { get; set; } = DefaultTimeoutMs;

    /// <summary>Calls a plain function: <c>client.Call&lt;int&gt;("Add", 2, 3)</c>.</summary>
    /// <exception cref="IcpRemoteException">The handler reported an error.</exception>
    /// <exception cref="IcpException">Timeout, unknown method, lost connection, unreadable reply ...</exception>
    public T Call<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(CallRaw(method, Codec.PackArgs(args), TimeoutMs), method, Source);

    /// <summary>Calls a plain function and ignores its result.</summary>
    public void Call(string method, params object?[] args) => CallRaw(method, Codec.PackArgs(args), TimeoutMs);

    /// <summary>One-way call of a plain function: no reply, no remote error.</summary>
    public void Notify(string method, params object?[] args) => NotifyRaw(method, Codec.PackArgs(args));

    /// <summary>Calls a method with a request payload and returns the reply payload.
    /// Blocks only the calling thread.</summary>
    /// <exception cref="IcpRemoteException">The handler reported an error.</exception>
    /// <exception cref="IcpException">Timeout, unknown method, lost connection ...</exception>
    public unsafe byte[] CallRaw(string method, ReadOnlySpan<byte> request, int timeoutMs = DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(method);
        byte* resp = null;
        nuint respLen = 0;
        int status;
        using (IcpChain.EnterCall())
        fixed (byte* req = request)
            status = Native.icp_client_call(_handle, method, req, (nuint)request.Length, &resp, &respLen, timeoutMs);
        if (status != 0) throw IcpException.From(status);
        try
        {
            return respLen == 0 ? [] : new ReadOnlySpan<byte>(resp, checked((int)respLen)).ToArray();
        }
        finally
        {
            Native.icp_buffer_free(resp);
        }
    }

    /// <summary>Asynchronous <see cref="Call{T}"/>: <c>await client.CallAsync&lt;int&gt;("Add", 2, 3)</c>.
    /// Disposing the client completes calls still running with <see cref="IcpStatus.Disconnected"/>.</summary>
    public async Task<T> CallAsync<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(await CallRawAsync(method, Codec.PackArgs(args), TimeoutMs).ConfigureAwait(false), method, Source);

    /// <summary>Asynchronous <see cref="Call"/>: the result is ignored.</summary>
    public Task CallAsync(string method, params object?[] args) => CallRawAsync(method, Codec.PackArgs(args), TimeoutMs);

    /// <summary>Cancellable <see cref="CallAsync{T}(string, object?[])"/>: cancelling the token ends
    /// the call with <see cref="OperationCanceledException"/> and tells the server.</summary>
    public async Task<T> CallAsync<T>(string method, CancellationToken cancellationToken, params object?[] args) =>
        Codec.Unpack<T>(await CallRawAsync(method, Codec.PackArgs(args), TimeoutMs, cancellationToken).ConfigureAwait(false),
                        method, Source);

    /// <summary>Asynchronous <see cref="CallRaw"/>: returns at once; the task gives the reply
    /// payload or fails with <see cref="IcpRemoteException"/> or <see cref="IcpException"/>.</summary>
    public unsafe Task<byte[]> CallRawAsync(string method, ReadOnlySpan<byte> request, int timeoutMs = DefaultTimeoutMs,
                                            CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(method);
        if (cancellationToken.IsCancellationRequested) return Task.FromCanceled<byte[]>(cancellationToken);
        using var chain = IcpChain.EnterCall();
        using var cancel = IcpChain.EnterCancellable(cancellationToken);
        fixed (byte* req = request)
        {
            byte* p = req;   // the DLL copies the request before it returns
            nuint len = (nuint)request.Length;
            return cancel.Watch(AsyncCall.Start(userData =>
                Native.icp_client_call_async(_handle, method, p, len, timeoutMs, AsyncCall.Callback, userData)),
                cancellationToken);
        }
    }

    /// <summary>One-way call: returns once the request is queued; no reply, no remote error.</summary>
    public unsafe void NotifyRaw(string method, ReadOnlySpan<byte> request)
    {
        ArgumentNullException.ThrowIfNull(method);
        using (IcpChain.EnterCall())
        fixed (byte* req = request)
            IcpException.Check(Native.icp_client_notify(_handle, method, req, (nuint)request.Length));
    }

    /// <summary>Closes the connection once no call is running on it.</summary>
    public void Dispose() => _handle.Dispose();
    private RefSource Source => new(null, this, TimeoutMs);
}
