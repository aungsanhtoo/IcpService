namespace IcpService.Tests;

/// <summary>Callers and permissions (Phase 5, task 2): <see cref="IcpChain.Caller"/> and
/// <see cref="IcpChain.Origin"/>, <see cref="IcpServer.Allow"/>, <see cref="Icp.SetRequireTls"/>.
/// Certificates: ICP_TEST_PKI (tools/icpcert.py test-pki, the ctest fixture); the TLS tests return
/// at once without them. In the DefaultServer collection: the logger and require-TLS are
/// process-wide, so these tests must not run beside the others that set them.</summary>
[Collection("DefaultServer")]
public class PermissionsTests
{
    private static readonly string Pki = Environment.GetEnvironmentVariable("ICP_TEST_PKI") ?? "";
    private static bool HavePki => File.Exists(Path.Combine(Pki, "ca.pem"));

    private static IcpTls Tls(string name) =>
        new(Path.Combine(Pki, "ca.pem"), Path.Combine(Pki, name + ".pem"), Path.Combine(Pki, name + ".key"));

    private static string Text(byte[] b) => System.Text.Encoding.UTF8.GetString(b);

    private static byte[] Whoami(ReadOnlySpan<byte> _)
    {
        var chain = IcpChain.Current!;
        return System.Text.Encoding.UTF8.GetBytes(chain.Caller + "|" + chain.Origin);
    }

    private static IcpServer Make(string endpoint, params string[] methods)
    {
        var server = new IcpServer(endpoint);
        server.RegisterRaw("Whoami", Whoami);
        foreach (var m in methods) server.RegisterRaw(m, Whoami);
        return server;
    }

    [Fact]
    public void CallerOverTls()
    {
        if (!HavePki) return;
        using var server = Make("tls://127.0.0.1:0");
        server.SetTls(Tls("server"));
        server.Start();
        using var a = IcpClient.Connect(server.Endpoint!, Tls("pc-a"));
        Assert.Equal("pc-a|pc-a", Text(a.CallRaw("Whoami", [])));
    }

    [Fact]
    public void NoCallerOverTcp()
    {
        using var server = Make("tcp://127.0.0.1:0");
        server.Start();
        using var c = IcpClient.Connect(server.Endpoint!);
        Assert.Equal("|", Text(c.CallRaw("Whoami", [])));
    }

    [Fact]
    public void CallerOverPipeIsTheWindowsAccount()
    {
        if (!OperatingSystem.IsWindows()) return;
        using var server = Make($"pipe://icp-cs-caller-{Environment.ProcessId}");
        server.Start();
        using var c = IcpClient.Connect(server.Endpoint!);
        var caller = Text(c.CallRaw("Whoami", [])).Split('|')[0];
        Assert.EndsWith("\\" + Environment.UserName, caller, StringComparison.OrdinalIgnoreCase);
    }

    [Fact]
    public void Permissions()
    {
        if (!HavePki) return;
        using var server = Make("tls://127.0.0.1:0", "Move", "Motion.Home");
        server.SetTls(Tls("server"));
        server.Allow("Move", "pc-a");
        server.Allow("Motion.*", "*");
        server.Start();
        using var a = IcpClient.Connect(server.Endpoint!, Tls("pc-a"));
        using var b = IcpClient.Connect(server.Endpoint!, Tls("pc-b"));
        Assert.Equal("pc-a|pc-a", Text(a.CallRaw("Move", [])));
        var denied = Assert.Throws<IcpException>(() => b.CallRaw("Move", []));
        Assert.Equal(IcpStatus.Auth, denied.Status);
        Assert.Contains("caller 'pc-b' may not call 'Move'", denied.Message);
        Assert.Equal("pc-b|pc-b", Text(b.CallRaw("Motion.Home", [])));
        server.Allow("Move", null);
        Assert.Equal("pc-b|pc-b", Text(b.CallRaw("Move", [])));
        Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => server.Allow("Mo*ve", "pc-a")).Status);
    }

    [Fact]
    public void DeniedCallsAreAudited()
    {
        if (!HavePki) return;
        var lines = new System.Collections.Concurrent.ConcurrentQueue<string>();
        Icp.SetLogger((level, message) => lines.Enqueue($"{level} {message}"), IcpLogLevel.Info);
        try
        {
            using var server = Make("tls://127.0.0.1:0", "Move");
            server.SetTls(Tls("server"));
            server.Allow("Move", "pc-a");
            server.Start();
            using var b = IcpClient.Connect(server.Endpoint!, Tls("pc-b"));
            Assert.Throws<IcpException>(() => b.CallRaw("Move", []));
            Assert.True(SpinWait.SpinUntil(() => lines.Any(l => l.Contains("audit: denied") && l.Contains("caller=pc-b method=Move")),
                                           TimeSpan.FromSeconds(2)), string.Join("\n", lines));
            Assert.Contains(lines, l => l.StartsWith("Warn") && l.Contains("audit: denied"));
        }
        finally
        {
            Icp.SetLogger(null);
        }
    }

    [Fact]
    public void RequireTls()
    {
        Icp.SetRequireTls(true);
        try
        {
            using var network = new IcpServer("tcp://0.0.0.0:0");
            Assert.Equal(IcpStatus.InvalidArgument, Assert.Throws<IcpException>(() => network.Start()).Status);
            Assert.Equal(IcpStatus.InvalidArgument,
                         Assert.Throws<IcpException>(() => IcpClient.Connect("tcp://192.0.2.1:9")).Status);
            using var local = new IcpServer("tcp://127.0.0.1:0");
            local.Start();
        }
        finally
        {
            Icp.SetRequireTls(false);
        }
    }
}
