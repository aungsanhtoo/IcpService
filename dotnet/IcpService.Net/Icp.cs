using System.Runtime.InteropServices;
using MessagePack;

namespace IcpService;

/// <summary>Log levels of icpservice.h (<c>icp_log_level</c>).</summary>
public enum IcpLogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 }

/// <summary>
/// Entry point of the C# binding: one-line calls through a process-wide connection pool,
/// the process-wide default server, version, logging.
/// <code>
/// Icp.Serve("Add", (int a, int b) => a + b);
/// Icp.Listen("tcp://127.0.0.1:5555");
/// int sum = Icp.Call&lt;int&gt;("tcp://127.0.0.1:5555", "Add", 2, 3);
/// </code>
/// Typed methods with ref and out parameters: <see cref="IcpMethod{TDelegate}"/>. The Raw
/// functions take and return MessagePack payloads, for your own serialization.
/// </summary>
public static unsafe class Icp
{
    /// <summary>Version of the loaded icpservice.dll, for example "0.1.0".</summary>
    public static string Version => Marshal.PtrToStringUTF8(Native.icp_version()) ?? "";

    /// <summary>Last error reported by the DLL on the calling thread, or "".</summary>
    public static string LastError => Native.LastError();

    /// <summary>MessagePack options for every value the binding packs or unpacks. The default
    /// is contractless (classes without attributes travel as maps of their public members)
    /// with the limits for untrusted data.</summary>
    public static MessagePackSerializerOptions SerializerOptions
    {
        get => s_options;
        set => s_options = value ?? throw new ArgumentNullException(nameof(value));
    }

    private static volatile MessagePackSerializerOptions s_options = Codec.DefaultOptions;

    // ---- One-line calls ------------------------------------------------------------

    /// <summary>Calls a plain function on a peer through the connection pool:
    /// <c>Icp.Call&lt;int&gt;("tcp://pc-b:5555", "Add", 2, 3)</c>. For another timeout use
    /// <see cref="IcpPeer"/>.</summary>
    /// <exception cref="IcpRemoteException">The handler reported an error.</exception>
    /// <exception cref="IcpException">Timeout, unknown method, lost connection, unreadable reply ...</exception>
    public static T Call<T>(string peer, string method, params object?[] args) =>
        new IcpPeer(peer).Call<T>(method, args);

    /// <summary>
    /// A proxy for a service interface on <paramref name="peer"/>: every method call is a typed
    /// call through the connection pool, with ref and out arguments written back.
    /// <code>
    /// var device = Icp.Proxy&lt;IDevice&gt;("tcp://pc-b:5555");
    /// int value = device.Measure(1, ref gain, out string unit);
    /// </code>
    /// </summary>
    /// <exception cref="ArgumentException">The type is not a usable service interface.</exception>
    public static TService Proxy<TService>(string peer, int timeoutMs = IcpClient.DefaultTimeoutMs) where TService : class
    {
        ArgumentNullException.ThrowIfNull(peer);
        return IcpProxy.Create<TService>((method, request) => CallRaw(peer, method, request, timeoutMs),
                                         (method, request) => CallRawAsync(peer, method, request, timeoutMs));
    }

    /// <summary>A proxy for a service interface through a level 2 client.</summary>
    public static TService Proxy<TService>(IcpClient client, int timeoutMs = IcpClient.DefaultTimeoutMs) where TService : class
    {
        ArgumentNullException.ThrowIfNull(client);
        return IcpProxy.Create<TService>((method, request) => client.CallRaw(method, request, timeoutMs),
                                         (method, request) => client.CallRawAsync(method, request, timeoutMs));
    }

    /// <summary>Calls a plain function on a peer and ignores its result.</summary>
    public static void Call(string peer, string method, params object?[] args) =>
        new IcpPeer(peer).Call(method, args);

    /// <summary>Asynchronous <see cref="Call{T}"/>: <c>int sum = await Icp.CallAsync&lt;int&gt;(peer, "Add", 2, 3)</c>.
    /// Errors come from the task.</summary>
    public static Task<T> CallAsync<T>(string peer, string method, params object?[] args) =>
        new IcpPeer(peer).CallAsync<T>(method, args);

    /// <summary>Asynchronous <see cref="Call(string, string, object?[])"/>: the result is ignored.</summary>
    public static Task CallAsync(string peer, string method, params object?[] args) =>
        new IcpPeer(peer).CallAsync(method, args);

    /// <summary>Cancellable <see cref="CallAsync{T}(string, string, object?[])"/>: cancelling
    /// <paramref name="cancellationToken"/> ends the call with <see cref="OperationCanceledException"/>
    /// and tells the server, which cancels the handler's chain.</summary>
    public static Task<T> CallAsync<T>(string peer, string method, CancellationToken cancellationToken,
                                       params object?[] args) =>
        new IcpPeer(peer).CallAsync<T>(method, cancellationToken, args);

    /// <summary>
    /// Asynchronous <see cref="CallRaw"/>: returns at once; the task gives the reply payload.
    /// A peer without an open connection is connected on a DLL thread.
    /// </summary>
    public static Task<byte[]> CallRawAsync(string peer, string method, ReadOnlySpan<byte> request,
                                            int timeoutMs = IcpClient.DefaultTimeoutMs,
                                            CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(peer);
        ArgumentNullException.ThrowIfNull(method);
        if (cancellationToken.IsCancellationRequested) return Task.FromCanceled<byte[]>(cancellationToken);
        using var chain = IcpChain.EnterCall();
        using var cancel = IcpChain.EnterCancellable(cancellationToken);
        fixed (byte* req = request)
        {
            byte* p = req;   // the DLL copies the request before it returns
            nuint len = (nuint)request.Length;
            return cancel.Watch(AsyncCall.Start(userData =>
                Native.icp_call_async(peer, method, p, len, timeoutMs, AsyncCall.Callback, userData)), cancellationToken);
        }
    }

    // icp_call delivers the result on the calling thread before it returns, so a
    // thread-static slot carries it out of the callback without any pinning.
    [ThreadStatic] private static byte[]? t_result;
    [ThreadStatic] private static string? t_error;

    /// <summary>
    /// Calls a method on a peer and returns the reply payload. <paramref name="peer"/> is an
    /// endpoint such as <c>tcp://pc-b:5555</c> (peer names come with the configuration file).
    /// The connection is opened on first use and kept. A call whose connection drops is not
    /// repeated: it fails with <see cref="IcpStatus.Disconnected"/>, since it may have run.
    /// </summary>
    /// <param name="timeoutMs">Covers connecting and the call; negative waits without limit.</param>
    /// <exception cref="IcpRemoteException">The handler reported an error.</exception>
    /// <exception cref="IcpException">Timeout, unknown method, lost connection ...</exception>
    public static byte[] CallRaw(string peer, string method, ReadOnlySpan<byte> request,
                                 int timeoutMs = IcpClient.DefaultTimeoutMs)
    {
        ArgumentNullException.ThrowIfNull(peer);
        ArgumentNullException.ThrowIfNull(method);
        t_result = null;
        t_error = null;
        int status;
        using (IcpChain.EnterCall())
        fixed (byte* req = request)
            status = Native.icp_call(peer, method, req, (nuint)request.Length, timeoutMs, &OnResult, 0);
        byte[]? result = t_result;
        string? error = t_error;
        t_result = null;
        t_error = null;
        if (status != 0) throw IcpException.From(status, error);
        return result ?? [];
    }

    [UnmanagedCallersOnly]
    private static void OnResult(int status, byte* data, nuint len, nint userData)
    {
        try
        {
            if (status == 0)
                t_result = len == 0 ? [] : new ReadOnlySpan<byte>(data, checked((int)len)).ToArray();
            else
                t_error = Native.LastError();
        }
        catch (Exception ex)
        {
            t_error = ex.Message;   // never let an exception cross into native code
        }
    }

    // ---- Default server ------------------------------------------------------------

    /// <summary>Serves a plain function on the default server:
    /// <c>Icp.Serve("Add", (int a, int b) => a + b)</c>. Arguments arrive as a MessagePack array;
    /// an exception reaches the caller as <see cref="IcpRemoteException"/>.</summary>
    public static void Serve(string method, Delegate function)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(function);
        if (Invoker.DynamicAsync(method, function) is { } asyncHandler) ServeRawAsync(method, asyncHandler);
        else ServeRaw(method, Invoker.Dynamic(method, function));
    }

    /// <summary>Serves a typed method on the default server; the handler has the method's
    /// delegate type.</summary>
    public static void Serve<TDelegate>(IcpMethod<TDelegate> method, TDelegate handler) where TDelegate : Delegate
    {
        ArgumentNullException.ThrowIfNull(method);
        ServeRaw(method, method.Handler(handler));
    }

    /// <summary>Serves a method on the process-wide default server. Before
    /// <see cref="Listen"/> the method waits for it; afterwards it is served at once.
    /// The handler is kept for the life of the process.</summary>
    public static void ServeRaw(string method, IcpHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = Dispatch.PinForever(handler);
        Dispatch.CheckOrUnpin(Native.icp_serve(method, Dispatch.Entry, user), user);
    }

    /// <summary>Typed form of <see cref="ServeRaw"/> (see <see cref="IcpServer.Register(IcpMethod, IcpHandler)"/>).</summary>
    public static void ServeRaw(IcpMethod method, IcpHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = Dispatch.PinForever(handler);
        int status;
        using (var native = new NativeMethod(method))
            status = Native.icp_serve_typed(native.Pointer, Dispatch.Entry, user);
        Dispatch.CheckOrUnpin(status, user);
    }

    /// <summary>Asynchronous form of <see cref="ServeRaw(string, IcpHandler)"/> (see <see cref="IcpAsyncHandler"/>).</summary>
    public static void ServeRawAsync(string method, IcpAsyncHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = Dispatch.PinForever(handler);
        Dispatch.CheckOrUnpin(Native.icp_serve(method, Dispatch.Entry, user), user);
    }

    /// <summary>Asynchronous typed form of <see cref="ServeRaw(IcpMethod, IcpHandler)"/>.</summary>
    public static void ServeRawAsync(IcpMethod method, IcpAsyncHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = Dispatch.PinForever(handler);
        int status;
        using (var native = new NativeMethod(method))
            status = Native.icp_serve_typed(native.Pointer, Dispatch.Entry, user);
        Dispatch.CheckOrUnpin(status, user);
    }

    /// <summary>Serves every method of a service interface on the default server:
    /// <c>Icp.Serve&lt;IDevice&gt;(new Device())</c>.</summary>
    public static void Serve<TService>(TService implementation) where TService : class =>
        ServiceContract.For(typeof(TService)).Register(implementation, ServeRaw, ServeRawAsync);

    /// <summary>Starts the default server, once per process (a failed listen may be retried).
    /// It requires no auth token yet: listen on 127.0.0.1, or use <see cref="IcpServer"/>
    /// with a token to accept other PCs.</summary>
    /// <param name="endpoint">For example <c>tcp://127.0.0.1:5555</c>, <c>tcp://127.0.0.1:0</c> or <c>pipe://Name</c>.</param>
    /// <param name="workerThreads">Handler threads; 0 for the default (2).</param>
    public static void Listen(string endpoint, int workerThreads = 0)
    {
        ArgumentNullException.ThrowIfNull(endpoint);
        IcpException.Check(Native.icp_listen(endpoint, workerThreads));
    }

    /// <summary>Actual endpoint of the default server, or null before <see cref="Listen"/>.</summary>
    public static string? ListenEndpoint => Marshal.PtrToStringUTF8(Native.icp_listen_endpoint());

    /// <summary>Loads peer names, addresses and tokens from a configuration file.
    /// Not available before Phase 5: fails with <see cref="IcpStatus.State"/>.</summary>
    public static void Configure(string configPath)
    {
        ArgumentNullException.ThrowIfNull(configPath);
        IcpException.Check(Native.icp_configure(configPath));
    }

    /// <summary>Stops the default server and closes pooled connections. One-line calls
    /// fail afterwards. Not needed at process exit.</summary>
    public static void Shutdown() => Native.icp_shutdown();

    /// <summary>Heartbeats of connections opened after this call, one-line calls and
    /// <see cref="IcpClient"/> alike. An idle connection sends a heartbeat every
    /// <paramref name="intervalMs"/>; a connection that has received nothing for
    /// <paramref name="timeoutMs"/> is closed, and calls waiting on it fail at once with
    /// <see cref="IcpStatus.Disconnected"/>. The next call opens a new connection; a call is
    /// never sent again by itself. Defaults: 1000 and 3000 ms. <c>SetHeartbeat(0, 0)</c>
    /// turns heartbeats off.</summary>
    /// <exception cref="IcpException">Unless both are 0 or 0 &lt; intervalMs &lt; timeoutMs.</exception>
    public static void SetHeartbeat(int intervalMs, int timeoutMs) =>
        IcpException.Check(Native.icp_set_heartbeat(intervalMs, timeoutMs));

    /// <summary>The process's certificate for one-line calls to <c>tls://</c> peers (each server is
    /// checked against the host of its endpoint) and a later <see cref="Listen"/> on a <c>tls://</c>
    /// endpoint (admitting the clients in <see cref="IcpTls.Peers"/>). Null removes it.</summary>
    public static void SetTls(IcpTls? tls) =>
        IcpException.Check(tls is null ? Native.icp_set_tls(0) : tls.WithNative(Native.icp_set_tls));

    /// <summary><see cref="IcpServer.Allow"/> for the default server, before or after
    /// <see cref="Listen"/>.</summary>
    public static void Allow(string method, string? names)
    {
        ArgumentNullException.ThrowIfNull(method);
        IcpException.Check(Native.icp_allow(method, names));
    }

    /// <summary>True: plain <c>tcp://</c> to or on an address that is not loopback is refused in this
    /// process with <see cref="IcpStatus.InvalidArgument"/>, for servers at start and clients at
    /// connect. <c>tls://</c>, <c>pipe://</c> and loopback are not affected.</summary>
    public static void SetRequireTls(bool on) => IcpException.Check(Native.icp_set_require_tls(on ? 1 : 0));

    // ---- Logging -------------------------------------------------------------------

    private static volatile Action<IcpLogLevel, string>? s_logger;

    /// <summary>Routes DLL log messages at or above <paramref name="minLevel"/> to
    /// <paramref name="logger"/>, which may run on any thread; null switches logging off.
    /// Exceptions from the logger are ignored.</summary>
    public static void SetLogger(Action<IcpLogLevel, string>? logger, IcpLogLevel minLevel = IcpLogLevel.Info)
    {
        s_logger = logger;
        Native.icp_set_logger(logger is null ? null : &OnLog, (int)minLevel, 0);
    }

    [UnmanagedCallersOnly]
    private static void OnLog(int level, byte* msg, nint userData)
    {
        try
        {
            s_logger?.Invoke((IcpLogLevel)level, Marshal.PtrToStringUTF8((nint)msg) ?? "");
        }
        catch
        {
            // never let an exception cross into native code
        }
    }
}
