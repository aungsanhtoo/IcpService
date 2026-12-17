using System.Text.RegularExpressions;

namespace IcpService.Tests;

public class VersionTests
{
    [Fact]
    public void VersionMatchesBuild()
    {
        var expected = Environment.GetEnvironmentVariable("ICP_EXPECTED_VERSION");
        if (!string.IsNullOrEmpty(expected))
            Assert.Equal(expected, Icp.Version);
        else
            Assert.Matches(new Regex(@"^\d+\.\d+\.\d+"), Icp.Version);
    }

    [Fact]
    public void LastErrorIsEmptyInitially()
    {
        // Per thread: a new thread has no error, whatever other tests left on theirs.
        string? seen = null;
        var thread = new Thread(() => seen = Icp.LastError);
        thread.Start();
        thread.Join();
        Assert.Equal("", seen);
    }
}
