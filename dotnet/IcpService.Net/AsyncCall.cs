using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// Bridges <c>icp_*_call_async</c> to a <see cref="Task"/>: the DLL calls back exactly once
/// when the call was started, on one of its callback threads. Continuations run on the
/// thread pool, never on the DLL's thread.
/// </summary>
internal static unsafe class AsyncCall
{
    /// <summary>Starts a call; <paramref name="start"/> passes the callback and user data to
    /// the DLL and returns its status. Errors, also one that stops the call from starting,
    /// come from the task.</summary>
    public static Task<byte[]> Start(Func<nint, int> start)
    {
        var tcs = new TaskCompletionSource<byte[]>(TaskCreationOptions.RunContinuationsAsynchronously);
        var handle = GCHandle.Alloc(tcs);
        int status;
        try
        {
            status = start(GCHandle.ToIntPtr(handle));
        }
        catch
        {
            handle.Free();
            throw;
        }
        if (status != 0)
        {
            handle.Free();
            return Task.FromException<byte[]>(IcpException.From(status));
        }
        return tcs.Task;
    }

    /// <summary>The callback for <c>icp_*_call_async</c>.</summary>
    public static delegate* unmanaged<int, byte*, nuint, nint, void> Callback => &OnResult;

    [UnmanagedCallersOnly]
    private static void OnResult(int status, byte* data, nuint len, nint userData)
    {
        var handle = GCHandle.FromIntPtr(userData);
        var tcs = (TaskCompletionSource<byte[]>)handle.Target!;
        handle.Free();
        try
        {
            if (status == 0)
                tcs.TrySetResult(len == 0 ? [] : new ReadOnlySpan<byte>(data, checked((int)len)).ToArray());
            else
                tcs.TrySetException(IcpException.From(status, Native.LastError()));
        }
        catch (Exception ex)
        {
            tcs.TrySetException(ex);   // never let an exception cross into native code
        }
    }
}
