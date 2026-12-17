using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// A request handler at byte level: receives the request payload (MessagePack) and
/// returns the reply payload, or null for an empty reply (a void method). An exception
/// is sent to the caller as an error (<see cref="IcpRemoteException"/> there).
/// Runs on a DLL worker thread; <paramref name="request"/> is valid only during the call.
/// </summary>
public delegate byte[]? IcpHandler(ReadOnlySpan<byte> request);

/// <summary>Owns an <c>icp_server*</c> and the GC handles of its registered handlers.</summary>
internal sealed class ServerHandle : SafeHandle
{
    private static int s_nextId;
    private readonly List<GCHandle> _handlers = [];

    public ServerHandle() : base(0, ownsHandle: true) { }

    public override bool IsInvalid => handle == 0;

    /// <summary>Identifies this server to <see cref="Dispatch"/>, which notes on each worker
    /// thread whose handler is running.</summary>
    internal int Id { get; } = Interlocked.Increment(ref s_nextId);

    /// <summary>Pins a handler for the lifetime of the native server; the result is the
    /// <c>user_data</c> for registration.</summary>
    internal nint Pin(IcpHandler handler)
    {
        var gc = GCHandle.Alloc(new Dispatch.Registration(handler, Id));
        lock (_handlers) _handlers.Add(gc);
        return GCHandle.ToIntPtr(gc);
    }

    /// <summary>Drops a handler pinned for a registration that failed.</summary>
    internal void Unpin(nint userData)
    {
        var gc = GCHandle.FromIntPtr(userData);
        lock (_handlers) _handlers.Remove(gc);
        gc.Free();
    }

    protected override bool ReleaseHandle()
    {
        // icp_server_destroy waits for running handlers, so the handlers can be freed after
        // it. Inside one of this server's own handlers the DLL finishes the destroy later on
        // a helper thread: the handlers may still run until then, so they are left pinned.
        bool deferred = Dispatch.CurrentServerId == Id;
        Native.icp_server_destroy(handle);
        if (!deferred)
        {
            lock (_handlers)
            {
                foreach (var gc in _handlers) gc.Free();
                _handlers.Clear();
            }
        }
        return true;
    }
}

/// <summary>Owns an <c>icp_client*</c>.</summary>
internal sealed class ClientHandle : SafeHandle
{
    public ClientHandle() : base(0, ownsHandle: true) { }

    public override bool IsInvalid => handle == 0;

    protected override bool ReleaseHandle()
    {
        Native.icp_client_destroy(handle);
        return true;
    }
}

/// <summary>The single native entry point for every managed handler.</summary>
internal static unsafe class Dispatch
{
    internal sealed record Registration(IcpHandler Handler, int ServerId);

    /// <summary>Server id for handlers of the process-wide default server.</summary>
    internal const int DefaultServerId = -1;

    [ThreadStatic] private static int t_currentServerId;

    /// <summary>Id of the server whose handler runs on this thread, or 0.</summary>
    internal static int CurrentServerId => t_currentServerId;

    internal static delegate* unmanaged<byte*, nuint, nint, nint, int> Entry => &OnRequest;

    /// <summary>Pins a handler of the default server. Its handlers live as long as the
    /// process, like the default server itself, so the handle is never freed.</summary>
    internal static nint PinForever(IcpHandler handler) =>
        GCHandle.ToIntPtr(GCHandle.Alloc(new Registration(handler, DefaultServerId)));

    /// <summary>Throws for a failed default-server registration and frees its handle.</summary>
    internal static void CheckOrUnpin(int status, nint userData)
    {
        if (status == 0) return;
        var error = IcpException.From(status);
        GCHandle.FromIntPtr(userData).Free();
        throw error;
    }

    [UnmanagedCallersOnly]
    private static int OnRequest(byte* req, nuint len, nint reply, nint userData)
    {
        int previous = t_currentServerId;
        try
        {
            var registration = (Registration)GCHandle.FromIntPtr(userData).Target!;
            t_currentServerId = registration.ServerId;
            byte[]? result = registration.Handler(new ReadOnlySpan<byte>(req, checked((int)len)));
            if (result is not { Length: > 0 }) return 0;   // ICP_OK without a reply: empty result
            int status;
            fixed (byte* p = result) status = Native.icp_reply_set(reply, p, (nuint)result.Length);
            if (status != 0) Native.icp_reply_error(reply, Native.LastError());   // e.g. reply too large
            return 0;
        }
        catch (Exception ex)
        {
            // Never let an exception cross into native code.
            try { Native.icp_reply_error(reply, ex.Message); } catch { /* nothing left to do */ }
            return 0;
        }
        finally
        {
            t_currentServerId = previous;
        }
    }
}
