using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// Raw imports from icpservice.dll (source-generated P/Invoke): the functions of
/// icpservice.h. Only the binding uses these; applications use <see cref="Icp"/>,
/// <see cref="IcpServer"/> and <see cref="IcpClient"/>.
/// </summary>
internal static unsafe partial class Native
{
    internal const string Lib = "icpservice";

    // Basics
    [LibraryImport(Lib)] internal static partial nint icp_version();
    [LibraryImport(Lib)] internal static partial nint icp_last_error();
    [LibraryImport(Lib)]
    internal static partial void icp_set_logger(delegate* unmanaged<int, byte*, nint, void> cb,
                                                int minLevel, nint userData);
    [LibraryImport(Lib)] internal static partial void icp_buffer_free(byte* buf);

    // Server
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_server_create(string endpoint, string? authToken, out ServerHandle server);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_server_register(ServerHandle server, string method,
        delegate* unmanaged<byte*, nuint, nint, nint, int> fn, nint userData);
    [LibraryImport(Lib)] internal static partial int icp_server_start(ServerHandle server, int workerThreads);
    [LibraryImport(Lib)] internal static partial nint icp_server_endpoint(ServerHandle server);
    [LibraryImport(Lib)] internal static partial int icp_server_stop(ServerHandle server);
    [LibraryImport(Lib)] internal static partial void icp_server_destroy(nint server);
    [LibraryImport(Lib)] internal static partial int icp_reply_set(nint reply, byte* data, nuint len);
    [LibraryImport(Lib)] internal static partial int icp_reply_defer(nint reply, nint* deferred);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_reply_error(nint reply, string message);

    // Client
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_connect(string endpoint, string? authToken, int timeoutMs,
                                                   out ClientHandle client);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_call(ClientHandle client, string method, byte* req, nuint reqLen,
                                                byte** resp, nuint* respLen, int timeoutMs);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_notify(ClientHandle client, string method, byte* req, nuint reqLen);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_call_async(ClientHandle client, string method, byte* req, nuint reqLen,
        int timeoutMs, delegate* unmanaged<int, byte*, nuint, nint, void> onResult, nint userData);
    [LibraryImport(Lib)] internal static partial void icp_client_destroy(nint client);

    // One-line calls
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_call(string peer, string method, byte* req, nuint reqLen, int timeoutMs,
        delegate* unmanaged<int, byte*, nuint, nint, void> onResult, nint userData);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_call_async(string peer, string method, byte* req, nuint reqLen, int timeoutMs,
        delegate* unmanaged<int, byte*, nuint, nint, void> onResult, nint userData);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_serve(string method, delegate* unmanaged<byte*, nuint, nint, nint, int> fn,
                                          nint userData);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_listen(string endpoint, int workerThreads);
    [LibraryImport(Lib)] internal static partial nint icp_listen_endpoint();
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_configure(string configPath);
    [LibraryImport(Lib)] internal static partial void icp_shutdown();
    [LibraryImport(Lib)] internal static partial int icp_set_heartbeat(int intervalMs, int timeoutMs);

    // Call chaining
    [LibraryImport(Lib)] internal static partial nint icp_context_get();
    [LibraryImport(Lib)] internal static partial void icp_context_set(nint context);
    [LibraryImport(Lib)] internal static partial void icp_context_free(nint context);
    [LibraryImport(Lib)]
    internal static partial int icp_context_info(nint context, byte* trace, nuint traceSize, int* remainingMs, int* hop);
    [LibraryImport(Lib)] internal static partial nint icp_context_create(int timeoutMs);
    [LibraryImport(Lib)] internal static partial int icp_context_cancel(nint context);
    [LibraryImport(Lib)] internal static partial int icp_context_cancelled(nint context);
    [LibraryImport(Lib)]
    internal static partial int icp_context_on_cancel(nint context, delegate* unmanaged<int, nint, void> onCancel,
                                                      nint userData);
    [LibraryImport(Lib)]
    internal static partial int icp_object_export(nint reply, nint obj,
                                                  delegate* unmanaged<nint, byte*, byte*, nuint, nint, int> handler,
                                                  delegate* unmanaged<nint, void> onFree, ulong* id);
    [LibraryImport(Lib)] internal static partial int icp_server_revoke(ServerHandle server, ulong id);
    [LibraryImport(Lib)] internal static partial int icp_server_set_object_grace(ServerHandle server, int graceMs);
    [LibraryImport(Lib)] internal static partial int icp_server_object_count(ServerHandle server);

    // events (Phase 4)
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_server_publish(ServerHandle server, string topic, byte* data, nuint len);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_subscribe(ClientHandle client, string topic,
        delegate* unmanaged<byte*, byte*, nuint, ulong, nint, void> callback, nint userData);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_unsubscribe(ClientHandle client, string topic);

    // pipe access (Phase 4)
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_server_set_pipe_access(ServerHandle server, string? accounts);

    // TLS (Phase 5)
    [LibraryImport(Lib)] internal static partial int icp_server_set_tls(ServerHandle server, nint config);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_client_connect_tls(string endpoint, nint config, string? authToken, int timeoutMs,
                                                       out ClientHandle client);
    [LibraryImport(Lib)] internal static partial int icp_set_tls(nint config);

    // Callers and permissions (Phase 5)
    [LibraryImport(Lib)]
    internal static partial int icp_context_caller(nint context, byte* caller, nuint callerSize, byte* origin,
                                                   nuint originSize);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_server_allow(ServerHandle server, string method, string? names);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int icp_allow(string method, string? names);
    [LibraryImport(Lib)] internal static partial int icp_set_require_tls(int on);

    // Typed methods
    [LibraryImport(Lib)] internal static partial int icp_method_signature(MethodDescNative* desc, ulong* hash);
    [LibraryImport(Lib)]
    internal static partial int icp_server_register_typed(ServerHandle server, MethodDescNative* desc,
        delegate* unmanaged<byte*, nuint, nint, nint, int> fn, nint userData);
    [LibraryImport(Lib)]
    internal static partial int icp_serve_typed(MethodDescNative* desc,
        delegate* unmanaged<byte*, nuint, nint, nint, int> fn, nint userData);

    // Layouts of icp_param_desc and icp_method_desc (enums are 32-bit ints in C).
    [StructLayout(LayoutKind.Sequential)]
    internal struct ParamDescNative
    {
        public byte* Name; public int Type; public byte* TypeName; public byte* TypeText;
        public int Dir; public int Pass; public int Optional;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct MethodDescNative
    {
        public uint StructSize; public byte* Method; public uint Version;
        public ParamDescNative* Params; public nuint ParamCount; public ParamDescNative Result;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct TlsConfigNative
    {
        public uint StructSize; public byte* CaFile; public byte* CertFile; public byte* KeyFile;
        public byte* KeyPassword; public byte* CrlFile; public byte* Peers;
    }

    internal static string LastError() => Marshal.PtrToStringUTF8(icp_last_error()) ?? "";

    // Lets tests and tools point at a specific build with ICPSERVICE_DLL; otherwise the
    // normal search applies (the NuGet package ships the DLL under runtimes/<rid>/native).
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
