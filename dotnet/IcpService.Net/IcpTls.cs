using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// The certificate of this side of a <c>tls://</c> connection (TLS 1.3, mutual; see
/// <c>icp_tls_config</c>): PEM files of the CA, this side's certificate and its key.
/// <c>tools/icpcert.py</c> makes them.
/// </summary>
/// <param name="CaFile">The CA certificate(s) that sign the peers.</param>
/// <param name="CertFile">This side's certificate, then any intermediates.</param>
/// <param name="KeyFile">Its private key.</param>
public sealed record IcpTls(string CaFile, string CertFile, string KeyFile)
{
    /// <summary>The key's password, or null when it is not encrypted.</summary>
    public string? KeyPassword { get; init; }

    /// <summary>The CA's revocation list (PEM), or null.</summary>
    public string? CrlFile { get; init; }

    /// <summary>Peer names separated by <c>;</c>. A server admits only these clients (null: any
    /// certificate of the CA); a client accepts only a server with one of these names (null:
    /// the host of the endpoint).</summary>
    public string? Peers { get; init; }

    // Calls 'use' with the C struct; the strings live until it returns.
    internal unsafe int WithNative(Func<nint, int> use)
    {
        var strings = new nint[6];
        try
        {
            string?[] values = [CaFile, CertFile, KeyFile, KeyPassword, CrlFile, Peers];
            for (int i = 0; i < values.Length; i++)
                strings[i] = values[i] is null ? 0 : Marshal.StringToCoTaskMemUTF8(values[i]);
            var config = new Native.TlsConfigNative
            {
                StructSize = (uint)sizeof(Native.TlsConfigNative),
                CaFile = (byte*)strings[0], CertFile = (byte*)strings[1], KeyFile = (byte*)strings[2],
                KeyPassword = (byte*)strings[3], CrlFile = (byte*)strings[4], Peers = (byte*)strings[5],
            };
            return use((nint)(&config));
        }
        finally
        {
            foreach (var p in strings)
                if (p != 0) Marshal.FreeCoTaskMem(p);
        }
    }
}
