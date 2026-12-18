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

    /// <summary>Time left before the chain's deadline; null without a deadline.</summary>
    public TimeSpan? Remaining
    {
        get
        {
            Info(_handle, out _, out int remainingMs);
            return remainingMs < 0 ? null : TimeSpan.FromMilliseconds(remainingMs);
        }
    }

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
