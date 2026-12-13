using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>Raw imports from icpservice.dll (source-generated P/Invoke).</summary>
internal static partial class Native
{
    internal const string Lib = "icpservice";

    [LibraryImport(Lib)]
    internal static partial nint icp_version();

    [LibraryImport(Lib)]
    internal static partial nint icp_last_error();

    // Lets tests and tools point at a specific build with ICPSERVICE_DLL; otherwise the
    // normal search applies (the NuGet package ships the DLL under runtimes/win-x64/native).
#pragma warning disable CA2255 // module initializer in a library: needed before the first P/Invoke
    [ModuleInitializer]
#pragma warning restore CA2255
    internal static void RegisterResolver() =>
        NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, Resolve);

    private static nint Resolve(string name, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (name != Lib) return 0;
        var path = Environment.GetEnvironmentVariable("ICPSERVICE_DLL");
        return !string.IsNullOrEmpty(path) && NativeLibrary.TryLoad(path, out var handle) ? handle : 0;
    }
}
