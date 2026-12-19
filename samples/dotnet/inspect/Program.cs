// InspectSample - processes A and B of the Inspect demo (samples/inspect.md):
//
//   A  C# UI        InspectSample ui <B> <C> <D> [--bench N]
//   B  C# service   InspectSample service [endpoint]     (default tcp://127.0.0.1:0)
//   C  Python AI    samples/python/inspect/ai.py
//   D  C++ motion   inspect_motion
//
// Inspect(image) on B calls Detect(image) on C, which calls MarkDefects(defects) on D. The UI runs
// one scenario per feature of call chaining (trace, error origin, a call back into the
// caller, deadline, cancel, loops) and a remote object, prints a table, and exits 0 when all
// pass. With --bench N it then times N Inspect calls (4 processes, 3 hops) and N one-hop
// calls, and prints the median and the 99th percentile.

using System.Diagnostics;
using IcpService;
using MessagePack;

Console.OutputEncoding = System.Text.Encoding.UTF8;
return args.FirstOrDefault() switch
{
    "service" => Service.Run(args.Length > 1 ? args[1] : "tcp://127.0.0.1:0"),
    "ui" when args.Length >= 4 => Ui.Run(args[1], args[2], args[3], BenchCount(args)),
    _ => Usage(),
};

static int BenchCount(string[] args)
{
    int i = Array.IndexOf(args, "--bench");
    return i >= 0 && i + 1 < args.Length ? int.Parse(args[i + 1]) : 0;
}

static int Usage()
{
    Console.Error.WriteLine("usage: InspectSample service [endpoint] | InspectSample ui <B> <C> <D> [--bench N]");
    return 2;
}

/// <summary>One defect found by the AI: a map on the wire, the same in every language.</summary>
[MessagePackObject]
public sealed class Defect
{
    [Key("x")] public double X { get; set; }
    [Key("y")] public double Y { get; set; }
    [Key("kind")] public string Kind { get; set; } = "";
    [Key("score")] public double Score { get; set; }
}

/// <summary>The result of Detect (C): the defects, and what D's MarkDefects returned.</summary>
[MessagePackObject]
public sealed class Detection
{
    [Key("defects")] public List<Defect> Defects { get; set; } = [];
    [Key("code")] public int Code { get; set; }
}

/// <summary>The result of Inspect.</summary>
[MessagePackObject]
public sealed class InspectResult
{
    [Key("passed")] public bool Passed { get; set; }
    [Key("defects")] public List<Defect> Defects { get; set; } = [];
    [Key("code")] public int Code { get; set; }   // what D returned: the number of marked defects
    [Key("trace")] public string Trace { get; set; } = "";
}

/// <summary>What a service saw of its last call chain (LastChain in B, C and D).</summary>
[MessagePackObject]
public sealed class ChainSeen
{
    [Key("what")] public string What { get; set; } = "";
    [Key("trace")] public string Trace { get; set; } = "";
    [Key("hop")] public int Hop { get; set; } = -1;
    [Key("cancelled")] public bool Cancelled { get; set; }
}

/// <summary>B: the C# service. One worker: Inspect is asynchronous, so the worker is free
/// while it waits for C (and C for D), and C can call back into B (Threshold).</summary>
static class Service
{
    private static string? s_ai;
    private static ChainSeen s_last = new();

    public static int Run(string endpoint)
    {
        using var server = new IcpServer(endpoint);
        server.Register("Configure", (string ai) => { s_ai = ai; });
        server.Register("Threshold", () => 0.5);
        server.Register("LastChain", () => s_last);
        server.Register("Inspect", async (string image) =>
        {
            var chain = IcpChain.Current!;
            s_last = new ChainSeen { What = image, Trace = chain.TraceId, Hop = chain.Hop };
            // The call continues this handler's chain: same trace, one hop deeper, the time
            // that is left, and it is cancelled with it.
            var found = await Icp.CallAsync<Detection>(s_ai!, "Detect", image);
            return new InspectResult
            {
                Passed = found.Defects.Count == 0, Defects = found.Defects, Code = found.Code, Trace = chain.TraceId,
            };
        });
        server.Start(workerThreads: 1);
        Console.WriteLine($"listening on {server.Endpoint}");
        Console.In.ReadLine();   // Enter or end of input stops the server
        return 0;
    }
}

/// <summary>A: the C# UI, as a console program that checks every scenario.</summary>
static class Ui
{
    private static readonly List<(string Name, bool Ok, string Detail)> s_results = [];

    public static int Run(string service, string ai, string motion, int bench)
    {
        Icp.Call(service, "Configure", ai);
        Icp.Call(ai, "Configure", service, motion);

        Check("chain A → B → C → D", () =>
        {
            var r = Icp.Call<InspectResult>(service, "Inspect", "board-scratch");
            Expect(!r.Passed && r.Defects.Count == 2 && r.Code == 2, $"passed {r.Passed}, {r.Defects.Count} defects, code {r.Code}");
            var seen = new[] { service, ai, motion }.Select(p => Icp.Call<ChainSeen>(p, "LastChain")).ToArray();
            Expect(seen.All(s => s.Trace == r.Trace) && r.Trace.Length > 0, "the trace IDs differ: " +
                   string.Join(", ", seen.Select(s => s.Trace)));
            Expect(seen.Select(s => s.Hop).SequenceEqual([0, 1, 2]), "hops " + string.Join(", ", seen.Select(s => s.Hop)));
            return $"2 defects marked; trace {r.Trace[..8]}… in B, C and D at hops 0, 1, 2";
        });

        Check("clean board: D is not called", () =>
        {
            var r = Icp.Call<InspectResult>(service, "Inspect", "board-ok");
            Expect(r.Passed && r.Code == 0, $"passed {r.Passed}, code {r.Code}");
            return "passed";
        });

        Check("error origin", () =>
        {
            var ex = Throws<IcpRemoteException>(() => Icp.Call<InspectResult>(service, "Inspect", "no-model"));
            Expect(ex.Message == "Inspect ← Detect: model not loaded", $"message \"{ex.Message}\"");
            return $"\"{ex.Message}\"";
        });

        Check("call back into the caller", () =>
        {
            var r = Icp.Call<InspectResult>(service, "Inspect", "callback");   // C calls B's Threshold
            Expect(r.Defects.Count == 1, $"{r.Defects.Count} defects");
            return "C asked B for its threshold while B's Inspect waited (B has one worker)";
        });

        Check("deadline", () =>
        {
            var watch = Stopwatch.StartNew();
            var ex = Throws<IcpException>(() => new IcpPeer(service, 500).Call<InspectResult>("Inspect", "slow-motion"));
            long took = watch.ElapsedMilliseconds;
            // Every hop has the same deadline. Whoever notices first ends the chain: A's own
            // timer (Timeout), a deeper call timing out ("... within N ms") or a deeper handler
            // cancelled by the deadline ("... cancelled"), whose error may reach A first.
            Expect(ex.Status == IcpStatus.Timeout ||
                   (ex.Status == IcpStatus.Remote && (ex.Message.Contains(" within ") || ex.Message.Contains("cancelled"))),
                   $"status {ex.Status}: {ex.Message}");
            Expect(took < 2500, $"took {took} ms");   // not the 5 s of the move
            var d = Eventually(() => Icp.Call<ChainSeen>(motion, "LastChain"), s => s.What == "slow" && s.Cancelled);
            Expect(d is not null, "D's move did not see the deadline");
            string how = ex.Status == IcpStatus.Timeout ? "timeout" : "timeout further down";
            return $"500 ms call: {how} after {took} ms; D's 5 s move stopped at hop {d!.Hop}";
        });

        Check("cancel", () =>
        {
            using var cts = new CancellationTokenSource();
            var call = new IcpPeer(service, 10_000).CallAsync<InspectResult>("Inspect", cts.Token, "slow-ai");
            Expect(Eventually(() => Icp.Call<ChainSeen>(ai, "LastChain"), s => s.What == "slow-ai") is not null,
                   "C did not start detecting");
            cts.Cancel();
            Expect(call.ContinueWith(t => t.IsCanceled || t.Exception?.InnerException is OperationCanceledException)
                       .Wait(TimeSpan.FromSeconds(2)) && !call.IsCompletedSuccessfully, "the call did not end");
            var c = Eventually(() => Icp.Call<ChainSeen>(ai, "LastChain"), s => s.What == "slow-ai" && s.Cancelled);
            Expect(c is not null, "C's asyncio task was not cancelled");
            return "the caller's token ended the call; C's asyncio task was cancelled two hops down";
        });

        Check("loop stopped by the hop limit", () =>
        {
            var ex = Throws<IcpRemoteException>(() => Icp.Call<InspectResult>(service, "Inspect", "loop"));
            Expect(ex.Message.Contains("deeper than 8 hops"), $"message \"{ex.Message}\"");
            int hops = ex.Message.Split(" ← ").Length - 1;
            return $"B → C → B → … stopped after {hops} hops: \"…{ex.Message[ex.Message.IndexOf(':')..]}\"";
        });

        Check("remote object in C++, called from C#", () =>
        {
            using (var axis = Icp.Call<IcpRef>(motion, "OpenAxis"))
            {
                Expect(axis.Call<double>("MoveTo", 120.5) == 120.5 && axis.Call<double>("Position") == 120.5, "position");
                var ex = Throws<IcpRemoteException>(() => axis.Call<double>("MoveTo", 400.0));
                Expect(ex.Message.Contains("outside 0-300"), $"message \"{ex.Message}\"");
            }
            Expect(WaitFor(() => Icp.Call<int>(motion, "Objects") == 0), "D still holds the axis");
            return "Axis.MoveTo / Position / an error; released on Dispose";
        });

        Console.WriteLine();
        foreach (var (name, ok, detail) in s_results)
            Console.WriteLine($"  {(ok ? "ok  " : "FAIL")}  {name,-36} {detail}");
        int failed = s_results.Count(r => !r.Ok);
        Console.WriteLine();
        Console.WriteLine(failed == 0 ? $"all {s_results.Count} scenarios passed" : $"{failed} of {s_results.Count} scenarios failed");
        if (failed == 0 && bench > 0) Bench(service, ai, motion, bench);
        return failed == 0 ? 0 : 1;
    }

    private static void Bench(string service, string ai, string motion, int n)
    {
        Console.WriteLine();
        Console.WriteLine($"latency, {n} calls after 50 warm-up calls (µs):          p50      p99");
        Time("A → D     C++ handler", n, () => Icp.Call<int>(motion, "Ping"));
        Time("A → B     C# handler", n, () => Icp.Call<double>(service, "Threshold"));
        Time("A → C     Python handler", n, () => Icp.Call<ChainSeen>(ai, "LastChain"));
        Time("A → C     Python async def handler", n, () => Icp.Call<Detection>(ai, "Detect", "board-ok"));
        Time("A → B → C           Inspect, clean board", n, () => Icp.Call<InspectResult>(service, "Inspect", "board-ok"));
        Time("A → B → C → D       Inspect, 2 defects", n, () => Icp.Call<InspectResult>(service, "Inspect", "board-scratch"));
    }

    private static void Time(string name, int n, Action call)
    {
        for (int i = 0; i < 50; i++) call();
        var us = new double[n];
        for (int i = 0; i < n; i++)
        {
            long start = Stopwatch.GetTimestamp();
            call();
            us[i] = Stopwatch.GetElapsedTime(start).TotalMicroseconds;
        }
        Array.Sort(us);
        Console.WriteLine($"  {name,-45} {us[n / 2],8:F0} {us[Math.Min(n - 1, (int)Math.Ceiling(n * 0.99) - 1)],8:F0}");
    }

    private static void Check(string name, Func<string> scenario)
    {
        try
        {
            s_results.Add((name, true, scenario()));
        }
        catch (Exception ex)
        {
            s_results.Add((name, false, $"{ex.GetType().Name}: {ex.Message}"));
        }
    }

    private static void Expect(bool condition, string what)
    {
        if (!condition) throw new InvalidOperationException(what);
    }

    private static T Throws<T>(Action call) where T : Exception
    {
        try
        {
            call();
        }
        catch (T ex)
        {
            return ex;
        }
        throw new InvalidOperationException($"expected {typeof(T).Name}, the call succeeded");
    }

    /// <summary>Polls for up to 3 s; true once <paramref name="condition"/> holds.</summary>
    private static bool WaitFor(Func<bool> condition) => Eventually(condition, ok => ok);

    /// <summary>Polls for up to 3 s; the value once <paramref name="done"/> holds, else default.</summary>
    private static T? Eventually<T>(Func<T> read, Func<T, bool> done)
    {
        var until = Environment.TickCount64 + 3000;
        while (true)
        {
            var value = read();
            if (done(value)) return value;
            if (Environment.TickCount64 > until) return default;
            Thread.Sleep(20);
        }
    }
}
