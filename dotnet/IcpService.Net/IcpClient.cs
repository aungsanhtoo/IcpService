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

    /// <summary>Connects to a <c>tls://</c> endpoint with this side's certificate.</summary>
    /// <param name="endpoint">For example <c>tls://motion-pc:5555</c>.</param>
    /// <param name="tls">This side's certificate; it is used again for reconnects.</param>
    /// <param name="authToken">The server's token, or null.</param>
    /// <param name="timeoutMs">Time allowed to connect; negative waits without limit.</param>
    /// <exception cref="IcpException"><see cref="IcpStatus.Auth"/> when the server's certificate
    /// is not accepted or the server refuses this one; <see cref="IcpStatus.InvalidArgument"/> for
    /// a file that cannot be used.</exception>
    public static IcpClient Connect(string endpoint, IcpTls tls, string? authToken = null,
                                    int timeoutMs = DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(endpoint);
        ArgumentNullException.ThrowIfNull(tls);
        ClientHandle? handle = null;
        int status = tls.WithNative(config =>
        {
            int rc = Native.icp_client_connect_tls(endpoint, config, authToken, timeoutMs, out var h);
            handle = h;
            return rc;
        });
        if (status != 0)
        {
            var error = IcpException.From(status);
            handle?.Dispose();
            throw error;
        }
        return new IcpClient(handle!);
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

    /// <summary>Events (Phase 4): <paramref name="onEvent"/> runs for every event the server
    /// publishes on <paramref name="topic"/>, on the client's event thread, one at a time, in
    /// order. Returns once the server confirmed. If the connection closes the client connects
    /// and subscribes again by itself. Dispose the result to stop; disposing the client stops all.</summary>
    /// <param name="onError">Called with an exception from <paramref name="onEvent"/>, or with an
    /// <see cref="IcpException"/> for an event that is not a <typeparamref name="T"/>; the event
    /// is skipped either way. Null: ignored.</param>
    /// <exception cref="IcpException"><see cref="IcpStatus.State"/> if already subscribed.</exception>
    public IcpSubscription Subscribe<T>(string topic, Action<T> onEvent, Action<Exception>? onError = null)
    {
        ArgumentNullException.ThrowIfNull(onEvent);
        return Subscribe<T>(topic, (value, _) => onEvent(value), onError);
    }

    /// <summary><see cref="Subscribe{T}(string, Action{T}, Action{Exception}?)"/> that is also told
    /// how many events of the topic were lost before each one (0 normally).</summary>
    public IcpSubscription Subscribe<T>(string topic, Action<T, ulong> onEvent, Action<Exception>? onError = null)
    {
        ArgumentNullException.ThrowIfNull(onEvent);
        return SubscribeRaw(topic, (data, dropped) =>
            onEvent(Codec.Unpack<T>(data, $"event '{topic}'"), dropped), onError);
    }

    /// <summary>The bytes of each event of <paramref name="topic"/>, for your own serialization.</summary>
    public IcpSubscription SubscribeRaw(string topic, Action<byte[], ulong> onEvent, Action<Exception>? onError = null)
    {
        ArgumentNullException.ThrowIfNull(topic);
        ArgumentNullException.ThrowIfNull(onEvent);
        return IcpSubscription.Start(_handle, topic, new IcpSubscription.Callback(onEvent, onError));
    }

    /// <summary>The events of <paramref name="topic"/> as an async stream:
    /// <c>await foreach (var t in client.Events&lt;double&gt;("temp")) Show(t);</c>
    /// Leaving the loop (or cancelling) unsubscribes. If the loop falls behind, at most 1000
    /// events wait and the oldest are dropped. Events that are not a <typeparamref name="T"/> are skipped.</summary>
    public async IAsyncEnumerable<T> Events<T>(string topic,
        [System.Runtime.CompilerServices.EnumeratorCancellation] CancellationToken cancellationToken = default)
    {
        var channel = System.Threading.Channels.Channel.CreateBounded<T>(
            new System.Threading.Channels.BoundedChannelOptions(1000)
            {
                FullMode = System.Threading.Channels.BoundedChannelFullMode.DropOldest,
                SingleReader = true,
                SingleWriter = true,
            });
        using var subscription = await Task.Run(() => Subscribe<T>(topic, value => channel.Writer.TryWrite(value)),
                                                cancellationToken).ConfigureAwait(false);
        while (await channel.Reader.WaitToReadAsync(cancellationToken).ConfigureAwait(false))
            while (channel.Reader.TryRead(out var value))
                yield return value;
    }

    /// <summary>Closes the connection once no call is running on it.</summary>
    public void Dispose() => _handle.Dispose();
    private RefSource Source => new(null, this, TimeoutMs);
}
