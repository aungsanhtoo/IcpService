namespace IcpService.Tests;

/// <summary>TLS (Phase 5, task 1): tls:// with <see cref="IcpTls"/>, <see cref="IcpServer.SetTls"/>,
/// <see cref="IcpClient.Connect(string, IcpTls, string?, int)"/> and <see cref="Icp.SetTls"/>.
/// Certificates: ICP_TEST_PKI (tools/icpcert.py test-pki, the ctest fixture); without them the
/// tests return at once.</summary>
public class TlsTests
{
    private static readonly string Pki = Environment.GetEnvironmentVariable("ICP_TEST_PKI") ?? "";
    private static bool HavePki => File.Exists(Path.Combine(Pki, "ca.pem"));

    private static IcpTls Tls(string name, string ca = "ca.pem") =>
        new(Path.Combine(Pki, ca), Path.Combine(Pki, name + ".pem"), Path.Combine(Pki, name + ".key"));

    private static byte[] Utf8(string s) => System.Text.Encoding.UTF8.GetBytes(s);

    private static IcpServer Start(IcpTls tls, string? token = null)
    {
        var server = new IcpServer("tls://127.0.0.1:0", token);
        server.RegisterRaw("Echo", req => req.ToArray());
        server.SetTls(tls);
        server.Start();
        return server;
    }

    [Fact]
    public void RoundTrip()
    {
        if (!HavePki) return;
        using var server = Start(Tls("server"));
        Assert.StartsWith("tls://127.0.0.1:", server.Endpoint);
        using var client = IcpClient.Connect(server.Endpoint!, Tls("pc-a"));
        Assert.Equal(Utf8("hello over TLS"), client.CallRaw("Echo", Utf8("hello over TLS")));
    }

    [Fact]
    public void RefusedCertificates()
    {
        if (!HavePki) return;
        using var server = Start(Tls("server") with { Peers = "pc-a", CrlFile = Path.Combine(Pki, "crl.pem") });
        using (var ok = IcpClient.Connect(server.Endpoint!, Tls("pc-a")))
            Assert.Equal(Utf8("ok"), ok.CallRaw("Echo", Utf8("ok")));
        var notListed = Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("pc-b")));
        Assert.Equal(IcpStatus.Auth, notListed.Status);
        Assert.Contains("'pc-b' is not allowed", notListed.Message);
        Assert.Equal(IcpStatus.Auth,
                     Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("rogue/pc-x", "rogue/ca.pem"))).Status);
        Assert.Equal(IcpStatus.Auth,
                     Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("pc-lost"))).Status);
        Assert.Equal(IcpStatus.Auth,
                     Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("pc-a") with { Peers = "motion-pc" })).Status);
    }

    [Fact]
    public void ConfigurationErrors()
    {
        if (!HavePki) return;
        using (var tcp = new IcpServer("tcp://127.0.0.1:0"))
            Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => tcp.SetTls(Tls("server"))).Status);
        using var server = Start(Tls("server"));
        Assert.Equal(IcpStatus.State, Assert.Throws<IcpException>(() => server.SetTls(Tls("server"))).Status);
        Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!)).Status);
        var missing = Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("nobody")));
        Assert.Equal(IcpStatus.InvalidArgument, missing.Status);
        Assert.Contains("nobody.pem", missing.Message);
    }

    [Fact]
    public void TokenStillRequired()
    {
        if (!HavePki) return;
        using var server = Start(Tls("server"), "s3cret");
        Assert.Equal(IcpStatus.Auth, Assert.Throws<IcpException>(() => IcpClient.Connect(server.Endpoint!, Tls("pc-a"))).Status);
        using var client = IcpClient.Connect(server.Endpoint!, Tls("pc-a"), "s3cret");
        Assert.Equal(Utf8("both"), client.CallRaw("Echo", Utf8("both")));
    }

    [Fact]
    public void OneLineCalls()
    {
        if (!HavePki) return;
        using var server = Start(Tls("server"));
        Icp.SetTls(Tls("pc-a"));
        try
        {
            Assert.Equal(Utf8("pooled"), Icp.CallRaw(server.Endpoint!, "Echo", Utf8("pooled")));
        }
        finally
        {
            Icp.SetTls(null);
        }
    }
}
