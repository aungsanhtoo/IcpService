using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// A request handler at byte level: receives the request payload (MessagePack) and
/// returns the reply payload, or null for an empty reply (a void method). An exception
/// is sent to the caller as an error (<see cref="IcpRemoteException"/> there).
/// Runs on a DLL worker thread; <paramref name="request"/> is valid only during the call.
/// </summary>
public delegate byte[]? IcpHandler(ReadOnlySpan<byte> request);

/// <summary>
/// An asynchronous request handler at byte level (Phase 3): returns a task of the reply
/// payload (null: empty reply). The worker thread is free while the task runs; the reply is
/// sent when it completes. A faulted task is sent to the caller as an error. The request is
/// a copy the handler may keep.
/// </summary>
public delegate Task<byte[]?> IcpAsyncHandler(ReadOnlyMemory<byte> request);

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
    internal nint Pin(IcpHandler handler) => Pin(new Dispatch.Registration(handler, null, Id));

    internal nint Pin(IcpAsyncHandler handler) => Pin(new Dispatch.Registration(null, handler, Id));

    private nint Pin(Dispatch.Registration registration)
    {
        var gc = GCHandle.Alloc(registration);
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
    private readonly List<GCHandle> _subscriptions = [];

    public ClientHandle() : base(0, ownsHandle: true) { }

    public override bool IsInvalid => handle == 0;

    /// <summary>Pins an event callback while the client may call it; the result is the
    /// <c>user_data</c> for <c>icp_client_subscribe</c>.</summary>
    internal GCHandle Pin(object callback)
    {
        var gc = GCHandle.Alloc(callback);
        lock (_subscriptions) _subscriptions.Add(gc);
        return gc;
    }

    /// <summary>Frees a pinned callback, unless the client's release already did.</summary>
    internal void Unpin(GCHandle gc)
    {
        lock (_subscriptions)
            if (!_subscriptions.Remove(gc)) return;
        gc.Free();
    }

    protected override bool ReleaseHandle()
    {
        Native.icp_client_destroy(handle);   // no event callback runs after it
        lock (_subscriptions)
        {
            foreach (var gc in _subscriptions) gc.Free();
            _subscriptions.Clear();
        }
        return true;
    }
}

/// <summary>The single native entry point for every managed handler.</summary>
internal static unsafe class Dispatch
{
    /// <summary>One registered handler: synchronous or asynchronous.</summary>
    internal sealed record Registration(IcpHandler? Handler, IcpAsyncHandler? AsyncHandler, int ServerId);

    /// <summary>Server id for handlers of the process-wide default server.</summary>
    internal const int DefaultServerId = -1;

    [ThreadStatic] private static int t_currentServerId;

    /// <summary>Id of the server whose handler runs on this thread, or 0.</summary>
    internal static int CurrentServerId => t_currentServerId;

    internal static delegate* unmanaged<byte*, nuint, nint, nint, int> Entry => &OnRequest;

    /// <summary>Pins a handler of the default server. Its handlers live as long as the
    /// process, like the default server itself, so the handle is never freed.</summary>
    internal static nint PinForever(IcpHandler handler) =>
        GCHandle.ToIntPtr(GCHandle.Alloc(new Registration(handler, null, DefaultServerId)));

    internal static nint PinForever(IcpAsyncHandler handler) =>
        GCHandle.ToIntPtr(GCHandle.Alloc(new Registration(null, handler, DefaultServerId)));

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
        Registration registration;
        try
        {
            registration = (Registration)GCHandle.FromIntPtr(userData).Target!;
        }
        catch (Exception ex)
        {
            try { Native.icp_reply_error(reply, ex.Message); } catch { /* nothing left to do */ }
            return 0;
        }
        return Run(registration, req, len, reply);
    }

    /// <summary>Runs a handler: a registered method, or a method of a remote object.</summary>
    internal static int Run(Registration registration, byte* req, nuint len, nint reply)
    {
        int previous = t_currentServerId;
        var previousChain = IcpChain.EnterHandler();
        var previousSlot = ObjectExport.s_slot.Value;
        try
        {
            t_currentServerId = registration.ServerId;
            if (registration.AsyncHandler is { } asyncHandler)
                return StartAsync(asyncHandler, new ReadOnlySpan<byte>(req, checked((int)len)).ToArray(), reply);
            var slot = new ReplySlot(reply);   // objects in the result are exported through 'reply'
            ObjectExport.s_slot.Value = slot;
            byte[]? result;
            try
            {
                result = registration.Handler!(new ReadOnlySpan<byte>(req, checked((int)len)));
            }
            finally
            {
                slot.Close();
            }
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
            IcpChain.Restore(previousChain);
            ObjectExport.s_slot.Value = previousSlot;
        }
    }

    /// <summary>Defers the reply, starts the handler and finishes the reply when its task
    /// completes (on the thread that completes it, or here if it already has).</summary>
    private static int StartAsync(IcpAsyncHandler handler, byte[] request, nint reply)
    {
        nint deferred;
        if (Native.icp_reply_defer(reply, &deferred) != 0)
        {
            Native.icp_reply_error(reply, Native.LastError());
            return 0;
        }
        var slot = new ReplySlot(deferred);   // flows into the handler's task
        ObjectExport.s_slot.Value = slot;
        Task<byte[]?> task;
        try
        {
            task = handler(request);
        }
        catch (Exception ex)
        {
            Finish(slot, null, ex);
            return 0;
        }
        if (task.IsCompleted)
            Complete(task, slot);
        else
            task.ContinueWith(static (t, state) => Complete(t, (ReplySlot)state!), slot, CancellationToken.None,
                              TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);
        return 0;
    }

    private static void Complete(Task<byte[]?> task, ReplySlot deferred)
    {
        if (task.IsCompletedSuccessfully) Finish(deferred, task.Result, null);
        else if (task.IsCanceled) Finish(deferred, null, new OperationCanceledException("the handler was canceled"));
        else Finish(deferred, null, task.Exception!.InnerExceptions.Count == 1 ? task.Exception.InnerException! : task.Exception);
    }

    /// <summary>Sends a deferred reply exactly once (icp_reply_set or icp_reply_error).</summary>
    private static void Finish(ReplySlot slot, byte[]? result, Exception? error)
    {
        slot.Close();   // no exports through a sent reply
        nint deferred = slot.Reply;
        try
        {
            if (error is null)
            {
                int status;
                fixed (byte* p = result) status = Native.icp_reply_set(deferred, p, (nuint)(result?.Length ?? 0));
                if (status == 0) return;
                error = IcpException.From(status);   // e.g. reply too large: the handle is still ours
            }
            Native.icp_reply_error(deferred, error.Message);
        }
        catch
        {
            // nothing may escape into a continuation or native code
        }
    }
}
