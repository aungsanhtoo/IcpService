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
        Assert.Equal("", Icp.LastError);
    }
}
