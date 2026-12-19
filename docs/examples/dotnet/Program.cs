// The C# examples of the user guide (docs/guide). ctest runs this program; every region
// between [example:name] and [/example] is shown in the guide (tools/doc_examples.py checks
// that the guide shows exactly this code). Each part checks its own result.

using IcpService;

int failures = 0;
void Expect(bool ok, string what)
{
    if (ok) return;
    Console.WriteLine($"FAILED: {what}");
    failures++;
}

// ---- getting started ----
// [example:getting-started]
Icp.Serve("Add", (int a, int b) => a + b);          // a plain function

Icp.Listen("tcp://127.0.0.1:0");                     // port 0: any free port
string endpoint = Icp.ListenEndpoint!;               // e.g. tcp://127.0.0.1:50123
Console.WriteLine(Icp.Call<int>(endpoint, "Add", 2, 3));   // 5
// [/example]
Expect(Icp.Call<int>(endpoint, "Add", 2, 3) == 5, "Add");

// ---- typed methods ----
// [example:typed]
Icp.Serve<IDevice>(new Device());                    // every method of the interface

IDevice device = Icp.Proxy<IDevice>(endpoint);       // calls go to the server
double gain = 1.5;
int value = device.Measure(1, ref gain, out string unit);   // 100, gain 3.0, unit "mV"
// [/example]
Expect(value == 100 && gain == 3.0 && unit == "mV", "Measure");

// ---- errors ----
// [example:errors]
Icp.Serve("Divide", (int a, int b) => a / b);

try
{
    Icp.Call<int>(endpoint, "Divide", 1, 0);
}
catch (IcpRemoteException e)        // the handler threw: its text arrives
{
    Console.WriteLine($"remote: {e.Message}");   // remote: Attempted to divide by zero.
}
catch (IcpException e)              // anything else: e.Status says what
{
    Console.WriteLine(e.Status);
}
// [/example]
Expect(Assert(() => Icp.Call<int>(endpoint, "NoSuchMethod")) == IcpStatus.NotFound, "NotFound");

// ---- asynchronous calls and handlers ----
// [example:async]
int sum = await Icp.CallAsync<int>(endpoint, "Add", 2, 3);   // 5

Icp.Serve("AddLater", async (int a, int b) =>      // the worker is free while it awaits
{
    await Task.Delay(10);
    return await Icp.CallAsync<int>(endpoint, "Add", a, b);
});
Console.WriteLine(await Icp.CallAsync<int>(endpoint, "AddLater", 4, 5));   // 9

Icp.Serve("Wait", async (CancellationToken token) =>   // the token: cancelled with the call
{
    await Task.Delay(Timeout.Infinite, token);
    return 0;
});
using var cts = new CancellationTokenSource(TimeSpan.FromMilliseconds(100));
try
{
    await Icp.CallAsync<int>(endpoint, "Wait", cts.Token);   // cancelling also tells the server
}
catch (OperationCanceledException)
{
    Console.WriteLine("cancelled");
}
// [/example]
Expect(sum == 5, "CallAsync");

// ---- events ----
{
    // [example:events]
    using var server = new IcpServer("tcp://127.0.0.1:0");
    server.Start();
    using var client = IcpClient.Connect(server.Endpoint!);

    using var got = new ManualResetEventSlim();
    using (client.Subscribe<double>("temp", (t, dropped) =>   // on the client's event thread
           {
               Console.WriteLine($"temp {t}");                 // dropped: events lost before this one
               got.Set();
           }))
    {
        server.Publish("temp", 21.5);                          // to every subscriber; never waits
        got.Wait(5000);
    }

    // Or as a stream; leaving the loop unsubscribes:
    // await foreach (double t in client.Events<double>("temp", token)) { ... }
    // [/example]
    Expect(got.IsSet, "event");
}

// ---- remote objects ----
// [example:objects]
Icp.Serve("OpenCamera", (int index) => new IcpObject(new Camera(index)));   // stays in the server

using (IcpRef cam = Icp.Call<IcpRef>(endpoint, "OpenCamera", 2))
{
    Console.WriteLine(cam.Call<int>("Grab", 20));    // 2021
    Console.WriteLine(cam.Call<int>("Grab", 20));    // 2022
}   // Dispose releases the camera in the server
// [/example]

// ---- call chains ----
// [example:chains]
Icp.Serve("Hop", () => IcpChain.Current!.Hop);                       // 0, 1, 2 ...
Icp.Serve("Outer", () => Icp.Call<int>(endpoint, "Hop"));             // same trace, one hop deeper
Console.WriteLine(Icp.Call<int>(endpoint, "Outer"));                  // 1

Icp.Serve("Slow", async (CancellationToken token) =>   // cancelled by the deadline, the caller or a lost connection
{
    await Task.Delay(Timeout.Infinite, token);
    return 0;
});
try
{
    new IcpPeer(endpoint, 200).Call<int>("Slow");   // a 200 ms timeout: the deadline travels along
}
catch (IcpException e) when (e.Status == IcpStatus.Timeout)
{
    Console.WriteLine("timeout");
}
// [/example]
Expect(Icp.Call<int>(endpoint, "Outer") == 1, "Outer");

// ---- security ----
{
    // [example:token]
    using var server = new IcpServer("tcp://127.0.0.1:0", "s3cret");   // every client must present it
    server.Register("Add", (int a, int b) => a + b);
    server.Start();
    using var client = IcpClient.Connect(server.Endpoint!, "s3cret");
    Console.WriteLine(client.Call<int>("Add", 1, 2));   // 3
    // [/example]
    Expect(Assert(() => IcpClient.Connect(server.Endpoint!, "wrong")) == IcpStatus.Auth, "Auth");
}

Icp.Shutdown();
if (failures > 0) return 1;
Console.WriteLine("guide examples: ok");
return 0;

static IcpStatus? Assert(Action action)
{
    try { action(); return null; }
    catch (IcpException e) { return e.Status; }
}

// [example:typed-interface]
public interface IDevice
{
    int Measure(int channel, ref double gain, out string unit);
}

public sealed class Device : IDevice
{
    public int Measure(int channel, ref double gain, out string unit)
    {
        gain *= 2;      // ref: the caller sees the new value
        unit = "mV";    // out
        return 100 * channel;
    }
}
// [/example]

public sealed class Camera(int index)
{
    private int _frames;
    public int Grab(int exposureMs) => index * 1000 + exposureMs + ++_frames;
}
