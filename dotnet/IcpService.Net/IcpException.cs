namespace IcpService;

/// <summary>Status codes of icpservice.h (<c>icp_status</c>), with the same numbers.</summary>
public enum IcpStatus
{
    Ok = 0,
    InvalidArgument = 1,
    Timeout = 2,
    NotFound = 3,
    Disconnected = 4,
    Remote = 5,
    Protocol = 6,
    Auth = 7,
    State = 8,
    Busy = 9,
    Cancelled = 10,
    Internal = 99,
}

/// <summary>
/// Any failure reported by icpservice. <see cref="Status"/> says what kind (timeout, not
/// found, disconnected ...); the message is the DLL's error text.
/// </summary>
public class IcpException : Exception
{
    public IcpException(IcpStatus status, string message)
        : base(string.IsNullOrEmpty(message) ? $"icpservice: {status}" : message) => Status = status;

    public IcpStatus Status { get; }

    /// <summary>Exception for a non-OK status, with the error text of the calling thread.</summary>
    internal static IcpException From(int status, string? text = null)
    {
        text ??= Native.LastError();
        return status == (int)IcpStatus.Remote
            ? new IcpRemoteException(text)
            : new IcpException((IcpStatus)status, text);
    }

    /// <summary>Throws unless status is ICP_OK. Call right after the native function, on the
    /// same thread, so the error text belongs to it.</summary>
    internal static void Check(int status)
    {
        if (status != 0) throw From(status);
    }
}

/// <summary>The remote handler reported an error (it threw, or replied with an error);
/// the message is its text. Status is always <see cref="IcpStatus.Remote"/>.</summary>
public sealed class IcpRemoteException(string message) : IcpException(IcpStatus.Remote, message);
