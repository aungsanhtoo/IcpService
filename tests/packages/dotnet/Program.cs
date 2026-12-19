// Package check: a server, a call and an event through the installed NuGet package.
using IcpService;

try
{
    using var server = new IcpServer("tcp://127.0.0.1:0");
    server.Register("Add", (int a, int b) => a + b);
    server.Start();

    using var client = IcpClient.Connect(server.Endpoint!);
    if (client.Call<int>("Add", 2, 3) != 5)
    {
        Console.WriteLine("package check: wrong sum");
        return 1;
    }

    using var got = new ManualResetEventSlim();
    using (client.Subscribe<double>("temp", t => { if (t == 21.5) got.Set(); }))
    {
        server.Publish("temp", 21.5);
        if (!got.Wait(5000))
        {
            Console.WriteLine("package check: no event");
            return 1;
        }
    }
    Console.WriteLine($"package check: ok ({Icp.Version})");
    return 0;
}
catch (Exception e)
{
    Console.WriteLine($"package check: {e.Message}");
    return 1;
}
