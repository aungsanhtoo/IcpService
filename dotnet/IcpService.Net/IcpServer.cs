using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// A server on one endpoint (level 2, <c>icp_server_*</c>): register methods, then start.
/// <code>
/// using var server = new IcpServer("tcp://127.0.0.1:0");
/// server.Register("Add", (int a, int b) => a + b);
/// server.Start();
/// Console.WriteLine(server.Endpoint);   // tcp://127.0.0.1:50123
/// </code>
/// Keep a reference while it serves: Dispose, or the garbage collector, stops it.
/// </summary>
public sealed class IcpServer : IDisposable
{
    private readonly ServerHandle _handle;

    /// <summary>Creates a server for <c>tcp://host:port</c> (port 0 picks a free port) or
    /// <c>pipe://Name</c> (Windows: this PC and the same user only).</summary>
    /// <param name="endpoint">Where to listen.</param>
    /// <param name="authToken">Secret every client must present; null for none.</param>
    public IcpServer(string endpoint, string? authToken = null)
    {
        ArgumentNullException.ThrowIfNull(endpoint);
        int status = Native.icp_server_create(endpoint, authToken, out _handle);
        if (status != 0)
        {
            var error = IcpException.From(status);
            _handle.Dispose();
            throw error;
        }
    }

    /// <summary>Registers a plain function before <see cref="Start"/>: the request is a
    /// MessagePack array of the arguments, the reply the result (as <c>icp::Server::on</c>).
    /// A name can be registered once.</summary>
    /// <example><c>server.Register("Add", (int a, int b) => a + b);</c></example>
    /// <remarks>A function returning <see cref="Task"/> or <see cref="Task{T}"/> is served
    /// asynchronously: the worker thread is free while the task runs
    /// (<c>server.Register("Inspect", async (string path) => await ...)</c>).</remarks>
    public void Register(string method, Delegate function)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(function);
        if (Invoker.DynamicAsync(method, function) is { } asyncHandler) RegisterRawAsync(method, asyncHandler);
        else RegisterRaw(method, Invoker.Dynamic(method, function));
    }

    /// <summary>Registers a typed method; the handler has the method's delegate type.</summary>
    public void Register<TDelegate>(IcpMethod<TDelegate> method, TDelegate handler) where TDelegate : Delegate
    {
        ArgumentNullException.ThrowIfNull(method);
        RegisterRaw(method, method.Handler(handler));
    }

    /// <summary>Registers every method of a service interface, implemented by
    /// <paramref name="implementation"/>; each becomes a typed method (name and version from
    /// <see cref="IcpMethodAttribute"/>, else the method name and 1).
    /// <c>server.Register&lt;IDevice&gt;(new Device());</c></summary>
    public void Register<TService>(TService implementation) where TService : class =>
        ServiceContract.For(typeof(TService)).Register(implementation, RegisterRaw, RegisterRawAsync);

    /// <summary>Registers a byte-level handler before <see cref="Start"/>. A name can be registered once.</summary>
    public unsafe void RegisterRaw(string method, IcpHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = _handle.Pin(handler);
        int status = Native.icp_server_register(_handle, method, Dispatch.Entry, user);
        if (status != 0) Fail(status, user);
    }

    /// <summary>Registers a typed method: the DLL checks the signature hash and the argument
    /// count before the handler runs. Requests are <c>{ "sig": hash, "a": [...] }</c>; the
    /// handler replies <c>{ "r": result, "o": [...] }</c>.</summary>
    public unsafe void RegisterRaw(IcpMethod method, IcpHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = _handle.Pin(handler);
        int status;
        using (var native = new NativeMethod(method))
            status = Native.icp_server_register_typed(_handle, native.Pointer, Dispatch.Entry, user);
        if (status != 0) Fail(status, user);
    }

    /// <summary>Registers an asynchronous byte-level handler (see <see cref="IcpAsyncHandler"/>).</summary>
    public unsafe void RegisterRawAsync(string method, IcpAsyncHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = _handle.Pin(handler);
        int status = Native.icp_server_register(_handle, method, Dispatch.Entry, user);
        if (status != 0) Fail(status, user);
    }

    /// <summary>Registers an asynchronous typed byte-level handler.</summary>
    public unsafe void RegisterRawAsync(IcpMethod method, IcpAsyncHandler handler)
    {
        ArgumentNullException.ThrowIfNull(method);
        ArgumentNullException.ThrowIfNull(handler);
        nint user = _handle.Pin(handler);
        int status;
        using (var native = new NativeMethod(method))
            status = Native.icp_server_register_typed(_handle, native.Pointer, Dispatch.Entry, user);
        if (status != 0) Fail(status, user);
    }

    /// <summary>Starts listening, with <paramref name="workerThreads"/> handler threads
    /// (0: the default, 2). A failed start, for example a port in use, may be retried.</summary>
    public void Start(int workerThreads = 0) =>
        IcpException.Check(Native.icp_server_start(_handle, workerThreads));

    /// <summary>Actual endpoint after <see cref="Start"/>, with the chosen port; null before.</summary>
    public string? Endpoint => Marshal.PtrToStringUTF8(Native.icp_server_endpoint(_handle));

    /// <summary>Stops accepting, closes connections, drops queued requests and waits for
    /// running handlers (not for the tasks of asynchronous handlers: their replies are dropped). A stopped server cannot be started again. Fails with
    /// <see cref="IcpStatus.State"/> inside one of its own handlers.</summary>
    public void Stop() => IcpException.Check(Native.icp_server_stop(_handle));

    /// <summary>Frees an exported object (<see cref="IcpObject"/>) now, whoever holds its
    /// lease; later calls fail with <see cref="IcpStatus.NotFound"/>.</summary>
    public void Revoke(ulong id) => IcpException.Check(Native.icp_server_revoke(_handle, id));

    /// <summary>Before <see cref="Start"/>, for a <c>pipe://</c> server: also admits these accounts
    /// as clients (<c>@"BUILTIN\Users;CONTOSO\svc-icp"</c>), besides the server's own user and
    /// SYSTEM. They cannot create instances of the pipe, so they cannot pose as the server. A
    /// string starting with <c>"D:"</c> is a complete DACL (SDDL) that replaces the default.
    /// Null or empty: the default again.</summary>
    /// <exception cref="IcpException"><see cref="IcpStatus.InvalidArgument"/> for an unknown
    /// account, invalid SDDL, a <c>tcp://</c> server or off Windows; <see cref="IcpStatus.State"/>
    /// once started.</exception>
    public void SetPipeAccess(string? accounts) =>
        IcpException.Check(Native.icp_server_set_pipe_access(_handle, accounts));

    /// <summary>Before <see cref="Start"/>, for a <c>tls://</c> server: its certificate, and which
    /// clients it admits (<see cref="IcpTls.Peers"/>; null: any certificate of the CA). Reads the
    /// files now.</summary>
    /// <exception cref="IcpException"><see cref="IcpStatus.InvalidArgument"/> for a server that is
    /// not <c>tls://</c> or a file that cannot be used; <see cref="IcpStatus.State"/> once started.</exception>
    public void SetTls(IcpTls tls)
    {
        ArgumentNullException.ThrowIfNull(tls);
        IcpException.Check(tls.WithNative(config => Native.icp_server_set_tls(_handle, config)));
    }

    /// <summary>Who may call the methods matching <paramref name="method"/> (Phase 5): a method name,
    /// a prefix ending in <c>*</c> (<c>"Motion.*"</c>), or <c>"*"</c> for every method without a
    /// more specific rule. <paramref name="names"/> lists verified caller names, comma-separated and
    /// compared without case (<c>"pc-a, pc-b"</c>); <c>"*"</c> admits any verified caller, <c>""</c>
    /// nobody, and null removes the rule. Methods without a rule are open to every connected client.
    /// Callers a rule does not admit get <see cref="IcpStatus.Auth"/>. Allowed at any time.</summary>
    /// <exception cref="IcpException"><see cref="IcpStatus.InvalidArgument"/> for an invalid pattern.</exception>
    public void Allow(string method, string? names)
    {
        ArgumentNullException.ThrowIfNull(method);
        IcpException.Check(Native.icp_server_allow(_handle, method, names));
    }

    /// <summary>How long a client's objects outlive its last connection (default 10 s).</summary>
    public TimeSpan ObjectGrace
    {
        set => IcpException.Check(Native.icp_server_set_object_grace(_handle, checked((int)value.TotalMilliseconds)));
    }

    /// <summary>The number of objects the server holds (for leak checks).</summary>
    public int ObjectCount => Native.icp_server_object_count(_handle);

    /// <summary>Events (Phase 4): sends <paramref name="value"/> to every client subscribed to
    /// <paramref name="topic"/> (<see cref="IcpClient.Subscribe{T}(string, Action{T}, Action{Exception}?)"/>):
    /// <c>server.Publish("temp", 21.5)</c>. Never waits for subscribers; a slow one loses its
    /// oldest events and is told how many.</summary>
    /// <exception cref="IcpException"><see cref="IcpStatus.State"/> if the server is not running,
    /// <see cref="IcpStatus.InvalidArgument"/> for a bad topic.</exception>
    public void Publish<T>(string topic, T value) => PublishRaw(topic, Codec.PackValue(value));

    /// <summary><see cref="Publish{T}"/> with the event's bytes, for your own serialization.</summary>
    public unsafe void PublishRaw(string topic, ReadOnlySpan<byte> data)
    {
        ArgumentNullException.ThrowIfNull(topic);
        fixed (byte* p = data)
            IcpException.Check(Native.icp_server_publish(_handle, topic, p, (nuint)data.Length));
    }

    /// <summary>Stops the server if needed and releases it. Allowed inside one of its own
    /// handlers: the release then completes after that handler returns.</summary>
    public void Dispose() => _handle.Dispose();

    private void Fail(int status, nint user)
    {
        var error = IcpException.From(status);   // read the text before anything else runs
        _handle.Unpin(user);
        throw error;
    }
}
