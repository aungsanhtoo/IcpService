using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace IcpService;

/// <summary>
/// The call chain the current code runs in (call chaining, Phase 3). A handler's calls
/// continue the chain of its request: same <see cref="TraceId"/>, one hop deeper, and a
/// timeout cut to the time left. A call deeper than 8 hops fails with
/// <see cref="IcpStatus.State"/>; a call when no time is left fails at once with
/// <see cref="IcpStatus.Timeout"/>.
/// <para>The chain flows with the handler's async code like any <see cref="AsyncLocal{T}"/>:
/// across <c>await</c> and into <c>Task.Run</c>. Work that should not count against the
/// caller's deadline (for example a background job the handler starts and does not wait
/// for) can be started inside <c>ExecutionContext.SuppressFlow()</c>.</para>
/// </summary>
public sealed unsafe class IcpChain
{
    private static readonly AsyncLocal<ContextHandle?> s_current = new();

    private readonly ContextHandle _handle;

    private IcpChain(ContextHandle handle)
    {
        _handle = handle;
        TraceId = Info(handle, out int hop, out _);
        Hop = hop;
        (Caller, Origin) = Names(handle);
    }

    /// <summary>The chain of the running handler, or null outside handlers.</summary>
    public static IcpChain? Current
    {
        get
        {
            var handle = s_current.Value ?? ContextHandle.FromThread();
            return handle is null ? null : new IcpChain(handle);
        }
    }

    /// <summary>Trace ID made by the first call of the chain.</summary>
    public string TraceId { get; }

    /// <summary>Depth: 0 in the handler of a call from outside any handler, 1 one call deeper ...</summary>
    public int Hop { get; }

    /// <summary>The verified name of the caller of the request this chain belongs to (Phase 5):
    /// the name in its certificate over <c>tls://</c>, its Windows account over <c>pipe://</c>
    /// (<c>PC1\alice</c>), "" over <c>tcp://</c> or outside a request.</summary>
    public string Caller { get; }

    /// <summary>The first caller of the chain, as the callers in between report it: for logs and
    /// diagnostics, never for decisions (only as trustworthy as those servers).</summary>
    public string Origin { get; }

    /// <summary>Time left before the chain's deadline; null without a deadline.</summary>
    public TimeSpan? Remaining
    {
        get
        {
            Info(_handle, out _, out int remainingMs);
            return remainingMs < 0 ? null : TimeSpan.FromMilliseconds(remainingMs);
        }
    }

    /// <summary>True once the chain is cancelled: by its caller, because its deadline passed,
    /// its caller's connection closed or its server is stopping.</summary>
    public bool IsCancelled
    {
        get
        {
            bool added = false;
            try
            {
                _handle.DangerousAddRef(ref added);
                return Native.icp_context_cancelled(_handle.DangerousGetHandle()) == 1;
            }
            finally
            {
                if (added) _handle.DangerousRelease();
            }
        }
    }

    /// <summary>Cancelled when the chain is (see <see cref="IsCancelled"/>): pass it to the
    /// work a handler does, so that the handler stops when nobody waits for it any more.</summary>
    public CancellationToken CancellationToken => _handle.Token;

    public override string ToString() => $"trace {TraceId}, hop {Hop}";

    private static string Info(ContextHandle handle, out int hop, out int remainingMs)
    {
        byte* trace = stackalloc byte[128];
        int h = 0, left = -1;
        bool added = false;
        try
        {
            handle.DangerousAddRef(ref added);
            IcpException.Check(Native.icp_context_info(handle.DangerousGetHandle(), trace, 128, &left, &h));
        }
        finally
        {
            if (added) handle.DangerousRelease();
        }
        hop = h;
        remainingMs = left;
        return Marshal.PtrToStringUTF8((nint)trace) ?? "";
    }

    private static (string, string) Names(ContextHandle handle)
    {
        byte* caller = stackalloc byte[512];
        byte* origin = stackalloc byte[512];
        bool added = false;
        try
        {
            handle.DangerousAddRef(ref added);
            IcpException.Check(Native.icp_context_caller(handle.DangerousGetHandle(), caller, 512, origin, 512));
        }
        finally
        {
            if (added) handle.DangerousRelease();
        }
        return (Marshal.PtrToStringUTF8((nint)caller) ?? "", Marshal.PtrToStringUTF8((nint)origin) ?? "");
    }

    /// <summary>Handler entry: the request's chain becomes the chain of the handler's code.
    /// Returns the previous value for <see cref="Restore"/>.</summary>
    internal static ContextHandle? EnterHandler()
    {
        var previous = s_current.Value;
        s_current.Value = ContextHandle.FromThread();
        return previous;
    }

    internal static void Restore(ContextHandle? previous) => s_current.Value = previous;

    /// <summary>Around a native call: makes the chain of the calling code the DLL's chain of
    /// this thread, which differs after an <c>await</c> resumed on another thread.</summary>
    internal static NativeScope EnterCall()
    {
        var handle = s_current.Value;
        if (handle is null) return default;
        bool added = false;
        handle.DangerousAddRef(ref added);
        nint previous = Native.icp_context_get();
        Native.icp_context_set(handle.DangerousGetHandle());   // the DLL keeps its own reference
        handle.DangerousRelease();
        return new NativeScope(previous, true);
    }

    /// <summary>Around a native call with a <see cref="CancellationToken"/>: the call runs in a
    /// new context of the current chain (icp_context_create), which the token cancels.
    /// Call after <see cref="EnterCall"/>; pass the call's task to <see cref="CallCancel.Watch"/>.</summary>
    internal static CallCancel EnterCancellable(CancellationToken token)
    {
        if (!token.CanBeCanceled) return default;
        nint context = Native.icp_context_create(-1);
        if (context == 0) throw new OutOfMemoryException("icp_context_create failed");
        nint previous = Native.icp_context_get();
        Native.icp_context_set(context);
        return new CallCancel(context, previous);
    }

    internal readonly struct CallCancel(nint context, nint previous) : IDisposable
    {
        /// <summary>Puts this thread back in the chain it was in; the context stays with the call.</summary>
        public void Dispose()
        {
            if (context == 0) return;
            Native.icp_context_set(previous);
            Native.icp_context_free(previous);
        }

        /// <summary>Cancels the call when <paramref name="token"/> is cancelled; the task then
        /// fails with <see cref="OperationCanceledException"/>.</summary>
        public Task<byte[]> Watch(Task<byte[]> call, CancellationToken token) =>
            context == 0 ? call : CancelWatch.WatchAsync(call, context, token);
    }

    internal readonly struct NativeScope(nint previous, bool active) : IDisposable
    {
        public void Dispose()
        {
            if (!active) return;
            Native.icp_context_set(previous);
            Native.icp_context_free(previous);
        }
    }
}

/// <summary>A reference to a call chain (icp_context_get), released with icp_context_free.</summary>
internal sealed class ContextHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    private ContextHandle() : base(ownsHandle: true) { }

    private readonly object _gate = new();
    private CancellationTokenSource? _cancel;

    /// <summary>A token the DLL cancels with the chain (icp_context_on_cancel), made on first use.</summary>
    internal unsafe CancellationToken Token
    {
        get
        {
            lock (_gate)
            {
                if (_cancel is null)
                {
                    var source = new CancellationTokenSource();
                    var pin = GCHandle.Alloc(source);   // freed by OnCancel, which runs exactly once
                    bool added = false;
                    try
                    {
                        DangerousAddRef(ref added);
                        int status = Native.icp_context_on_cancel(DangerousGetHandle(), &OnCancel, GCHandle.ToIntPtr(pin));
                        if (status != 0)
                        {
                            pin.Free();
                            throw IcpException.From(status);
                        }
                    }
                    finally
                    {
                        if (added) DangerousRelease();
                    }
                    _cancel = source;
                }
                return _cancel.Token;
            }
        }
    }

    [UnmanagedCallersOnly]
    private static void OnCancel(int cancelled, nint userData)
    {
        try
        {
            var pin = GCHandle.FromIntPtr(userData);
            var source = (CancellationTokenSource)pin.Target!;
            pin.Free();
            if (cancelled != 0) source.Cancel();
        }
        catch
        {
            // nothing may escape into native code
        }
    }

    /// <summary>The DLL's chain of this thread, or null.</summary>
    internal static ContextHandle? FromThread()
    {
        nint h = Native.icp_context_get();
        if (h == 0) return null;
        var handle = new ContextHandle();
        handle.SetHandle(h);
        return handle;
    }

    protected override bool ReleaseHandle()
    {
        Native.icp_context_free(handle);
        return true;
    }
}

/// <summary>Awaits a cancellable call (outside <see cref="IcpChain"/>, which is unsafe code).</summary>
internal static class CancelWatch
{
    internal static async Task<byte[]> WatchAsync(Task<byte[]> call, nint context, CancellationToken token)
    {
        var registration = token.UnsafeRegister(static state => Native.icp_context_cancel((nint)state!), context);
        try
        {
            return await call.ConfigureAwait(false);
        }
        catch (IcpException ex) when (ex.Status == IcpStatus.Cancelled && token.IsCancellationRequested)
        {
            throw new OperationCanceledException(ex.Message, ex, token);
        }
        finally
        {
            registration.Dispose();   // waits for a running cancel
            Native.icp_context_free(context);
        }
    }
}
