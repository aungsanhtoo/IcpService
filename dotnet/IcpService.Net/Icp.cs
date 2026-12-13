using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// Entry point of the C# binding. Phase 0 skeleton: version and last error only;
/// Icp.Call, Icp.Serve and typed proxies follow in Phase 2.
/// </summary>
public static class Icp
{
    /// <summary>Version of the loaded icpservice.dll, for example "0.1.0".</summary>
    public static string Version => Marshal.PtrToStringUTF8(Native.icp_version()) ?? "";

    /// <summary>Last error reported by the DLL on the calling thread, or "".</summary>
    public static string LastError => Marshal.PtrToStringUTF8(Native.icp_last_error()) ?? "";
}
