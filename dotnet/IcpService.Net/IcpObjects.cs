using System.Collections.Concurrent;
using System.Linq.Expressions;
using System.Reflection;
using System.Runtime.InteropServices;
using MessagePack;
using MessagePack.Formatters;

namespace IcpService;

/// <summary>
/// An object to return from a handler (remote objects, Phase 3): it stays in the server and
/// the caller gets an <see cref="IcpRef"/> to call its public methods.
/// <code>
/// server.Register("OpenCamera", (int index) => new IcpObject(new Camera(index)));
/// using var cam = Icp.Call&lt;IcpRef&gt;(peer, "OpenCamera", 0);
/// int frame = cam.Call&lt;int&gt;("Grab", 20);
/// </code>
/// The object is leased to the calling client: it lives while that client is connected
/// (and for a grace period after), and is freed when released, revoked or the server stops;
/// an <see cref="IDisposable"/> object is then disposed. Its public instance methods are
/// called by name with the arguments of a plain function, except Dispose and DisposeAsync
/// (Task methods are asynchronous;
/// a CancellationToken parameter gets the call chain's token). Calls may run at the same
/// time: the object must be thread-safe. Returned from a plain-function handler (or from a
/// method of another remote object), as the result or part of it.
/// </summary>
public sealed class IcpObject(object target)
{
    public object Target { get; } = target ?? throw new ArgumentNullException(nameof(target));
}

/// <summary>
/// A reference to an object in a server (see <see cref="IcpObject"/>). Read from a reply,
/// it calls the peer or client the reply came through. <see cref="Dispose"/> releases the
/// object; a reference the garbage collector frees releases it too. A reference received
/// as an argument is not bound to a peer (use <see cref="On"/>) and never releases the
/// object, which belongs to another client.
/// </summary>
public sealed class IcpRef : IDisposable
{
    private readonly RefSource? _source;
    private int _owner;

    internal IcpRef(ulong id, RefSource? source, bool owner)
    {
        Id = id;
        _source = source;
        _owner = owner && source is not null ? 1 : 0;
        if (_owner == 0) GC.SuppressFinalize(this);
    }

    /// <summary>The object's ID in its server.</summary>
    public ulong Id { get; }

    /// <summary>True if calls know where to go.</summary>
    public bool IsBound => _source is not null;

    /// <summary>The same object through <paramref name="peer"/> (for a reference passed on
    /// to this process). The new reference does not hold the lease.</summary>
    public IcpRef On(string peer, int timeoutMs = IcpClient.DefaultTimeoutMs) =>
        new(Id, new RefSource(peer ?? throw new ArgumentNullException(nameof(peer)), null, timeoutMs), owner: false);

    internal string MethodName(string method) => $"#{Id:x16}.{method ?? throw new ArgumentNullException(nameof(method))}";

    private RefSource Source => _source ??
        throw new IcpException(IcpStatus.State, "the reference is not bound to a peer: use On(peer)");

    public byte[] CallRaw(string method, ReadOnlySpan<byte> request)
    {
        var s = Source;
        return s.Client is { } client
            ? client.CallRaw(MethodName(method), request, s.TimeoutMs)
            : Icp.CallRaw(s.Peer!, MethodName(method), request, s.TimeoutMs);
    }

    public Task<byte[]> CallRawAsync(string method, ReadOnlySpan<byte> request, CancellationToken cancellationToken = default)
    {
        var s = Source;
        return s.Client is { } client
            ? client.CallRawAsync(MethodName(method), request, s.TimeoutMs, cancellationToken)
            : Icp.CallRawAsync(s.Peer!, MethodName(method), request, s.TimeoutMs, cancellationToken);
    }

    /// <summary>Calls a method of the object and returns its result.</summary>
    public T Call<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(CallRaw(method, Codec.PackArgs(args)), method, _source);

    /// <summary>Calls a method of the object and ignores its result.</summary>
    public void Call(string method, params object?[] args) => CallRaw(method, Codec.PackArgs(args));

    public async Task<T> CallAsync<T>(string method, params object?[] args) =>
        Codec.Unpack<T>(await CallRawAsync(method, Codec.PackArgs(args)).ConfigureAwait(false), method, _source);

    public async Task<T> CallAsync<T>(string method, CancellationToken cancellationToken, params object?[] args) =>
        Codec.Unpack<T>(await CallRawAsync(method, Codec.PackArgs(args), cancellationToken).ConfigureAwait(false),
                        method, _source);

    public Task CallAsync(string method, params object?[] args) => CallRawAsync(method, Codec.PackArgs(args));

    /// <summary>A typed view: every method of <typeparamref name="TService"/> calls the method
    /// of the same name (or <see cref="IcpMethodAttribute.Name"/>) with its arguments; Task
    /// methods are asynchronous; <see cref="IDisposable.Dispose"/> releases the object.</summary>
    public TService As<TService>() where TService : class => RefProxy.Create<TService>(this);

    internal object? CallAs(Type result, string method, object?[] args) =>
        Codec.Unpack(result, CallRaw(method, Codec.PackArgs(args)), method, _source);

    internal async Task<object?> CallAsAsync(Type result, string method, object?[] args)
    {
        byte[] reply = await CallRawAsync(method, Codec.PackArgs(args)).ConfigureAwait(false);
        return result == typeof(void) ? null : Codec.Unpack(result, reply, method, _source);
    }

    /// <summary>Releases the object (one-way: returns at once). Idempotent.</summary>
    public void Dispose()
    {
        Release();
        GC.SuppressFinalize(this);
    }

    ~IcpRef() => Release();

    private void Release()
    {
        if (Interlocked.Exchange(ref _owner, 0) == 0) return;
        try
        {
            var s = _source!;
            if (s.Client is { } client)
            {
                client.NotifyRaw(MethodName("~"), []);
            }
            else
            {
                // No one-line one-way call: an asynchronous call whose result is ignored.
                _ = Icp.CallRawAsync(s.Peer!, MethodName("~"), [], s.TimeoutMs)
                       .ContinueWith(static t => _ = t.Exception, TaskContinuationOptions.OnlyOnFaulted);
            }
        }
        catch
        {
            // e.g. the client is closed: its lease ends without us
        }
    }

    public override string ToString() => $"IcpRef {Id:x16}";
}

/// <summary>Where a reference calls: a peer through the pool, or a client handle.</summary>
internal sealed record RefSource(string? Peer, IcpClient? Client, int TimeoutMs)
{
    [ThreadStatic] internal static RefSource? t_current;
}

/// <summary>The view behind <see cref="IcpRef.As{TService}"/>.</summary>
public class RefProxy : DispatchProxy
{
    private IcpRef? _ref;
    private static readonly ConcurrentDictionary<MethodInfo, Func<IcpRef, object?[], object?>> s_calls = new();

    internal static TService Create<TService>(IcpRef target) where TService : class
    {
        if (!typeof(TService).IsInterface) throw new ArgumentException($"{typeof(TService).Name} is not an interface");
        var proxy = DispatchProxy.Create<TService, RefProxy>();
        ((RefProxy)(object)proxy)._ref = target;
        return proxy;
    }

    /// <inheritdoc/>
    protected override object? Invoke(MethodInfo? targetMethod, object?[]? args)
    {
        ArgumentNullException.ThrowIfNull(targetMethod);
        return s_calls.GetOrAdd(targetMethod, Build)(_ref!, args ?? []);
    }

    private static Func<IcpRef, object?[], object?> Build(MethodInfo m)
    {
        if (m.DeclaringType == typeof(IDisposable)) return (r, _) => { r.Dispose(); return null; };
        if (m.GetParameters().Any(p => p.ParameterType.IsByRef))
            throw new NotSupportedException($"{m.Name}: ref and out parameters cannot be used on a remote object");
        string name = m.GetCustomAttribute<IcpMethodAttribute>()?.Name ?? m.Name;
        var ret = m.ReturnType;
        if (ret == typeof(void)) return (r, a) => { r.CallAs(typeof(void), name, a); return null; };
        if (ret == typeof(Task)) return (r, a) => r.CallAsAsync(typeof(void), name, a);
        if (ret.IsGenericType && ret.GetGenericTypeDefinition() == typeof(Task<>))
        {
            var t = ret.GetGenericArguments()[0];
            var cast = typeof(RefProxy).GetMethod(nameof(Cast), BindingFlags.NonPublic | BindingFlags.Static)!
                .MakeGenericMethod(t).CreateDelegate<Func<Task<object?>, object>>();
            return (r, a) => cast(r.CallAsAsync(t, name, a));
        }
        return (r, a) => r.CallAs(ret, name, a);
    }

    private static async Task<T> Cast<T>(Task<object?> task) => (T)(await task.ConfigureAwait(false))!;
}

/// <summary>MessagePack: a reference is extension type 1 holding the ID (8 bytes, big-endian).</summary>
internal sealed class ObjectResolver : IFormatterResolver
{
    public static readonly ObjectResolver Instance = new();

    public IMessagePackFormatter<T>? GetFormatter<T>() =>
        typeof(T) == typeof(IcpRef) ? (IMessagePackFormatter<T>)(object)RefFormatter.Instance
        : typeof(T) == typeof(IcpObject) ? (IMessagePackFormatter<T>)(object)ObjectFormatter.Instance
        : null;

    internal const sbyte ExtType = 1;

    internal static void WriteId(ref MessagePackWriter writer, ulong id)
    {
        Span<byte> body = stackalloc byte[8];
        System.Buffers.Binary.BinaryPrimitives.WriteUInt64BigEndian(body, id);
        writer.WriteExtensionFormat(new ExtensionResult(ExtType, body.ToArray()));
    }
}

internal sealed class RefFormatter : IMessagePackFormatter<IcpRef?>
{
    public static readonly RefFormatter Instance = new();

    public void Serialize(ref MessagePackWriter writer, IcpRef? value, MessagePackSerializerOptions options)
    {
        if (value is null) writer.WriteNil();
        else ObjectResolver.WriteId(ref writer, value.Id);
    }

    public IcpRef? Deserialize(ref MessagePackReader reader, MessagePackSerializerOptions options)
    {
        if (reader.TryReadNil()) return null;
        var ext = reader.ReadExtensionFormat();
        if (ext.TypeCode != ObjectResolver.ExtType || ext.Data.Length != 8)
            throw new MessagePackSerializationException("not an object reference");
        Span<byte> body = stackalloc byte[8];
        System.Buffers.BuffersExtensions.CopyTo(ext.Data, body);
        var source = RefSource.t_current;
        return new IcpRef(System.Buffers.Binary.BinaryPrimitives.ReadUInt64BigEndian(body), source, owner: source is not null);
    }
}

internal sealed class ObjectFormatter : IMessagePackFormatter<IcpObject?>
{
    public static readonly ObjectFormatter Instance = new();

    public void Serialize(ref MessagePackWriter writer, IcpObject? value, MessagePackSerializerOptions options)
    {
        if (value is null) writer.WriteNil();
        else ObjectResolver.WriteId(ref writer, ObjectExport.Export(value));
    }

    public IcpObject? Deserialize(ref MessagePackReader reader, MessagePackSerializerOptions options) =>
        throw new MessagePackSerializationException("an IcpObject is received as an IcpRef");
}

/// <summary>The reply a handler's result goes into, while the result may still export
/// objects through it: open until the reply is sent.</summary>
internal sealed class ReplySlot(nint reply)
{
    public nint Reply { get; } = reply;
    public bool Open { get; set; } = true;   // under lock(this)

    public void Close()
    {
        lock (this) Open = false;
    }
}

/// <summary>Exports <see cref="IcpObject"/>s through the reply whose result is being
/// encoded, and runs calls on them.</summary>
internal static unsafe class ObjectExport
{
    /// <summary>The reply of the running handler (flows with its async code); set by Dispatch.</summary>
    internal static readonly AsyncLocal<ReplySlot?> s_slot = new();

    /// <summary>Set only while a handler's result is encoded: arguments of calls the handler
    /// makes never export objects.</summary>
    [ThreadStatic] internal static ReplySlot? t_encoding;

    internal readonly struct ResultScope : IDisposable
    {
        private readonly ReplySlot? _previous;
        public ResultScope() { _previous = t_encoding; t_encoding = s_slot.Value; }
        public void Dispose() => t_encoding = _previous;
    }

    internal static ulong Export(IcpObject value)
    {
        var slot = t_encoding ?? throw new IcpException(IcpStatus.State,
            "an IcpObject can only be returned as (part of) the result of a handler");
        var exported = new Exported(value.Target);
        var pin = GCHandle.Alloc(exported);
        ulong id = 0;
        int status;
        lock (slot)
        {
            status = slot.Open
                ? Native.icp_object_export(slot.Reply, GCHandle.ToIntPtr(pin), &OnCall, &OnFree, &id)
                : (int)IcpStatus.State;
        }
        if (status != 0)
        {
            pin.Free();
            throw status == (int)IcpStatus.State && !slot.Open
                ? new IcpException(IcpStatus.State, "the reply was already sent")
                : IcpException.From(status);
        }
        return id;
    }

    [UnmanagedCallersOnly]
    private static int OnCall(nint obj, byte* method, byte* req, nuint len, nint reply)
    {
        Dispatch.Registration registration;
        try
        {
            var exported = (Exported)GCHandle.FromIntPtr(obj).Target!;
            registration = exported.For(Marshal.PtrToStringUTF8((nint)method) ?? "");
        }
        catch (Exception ex)
        {
            try { Native.icp_reply_error(reply, ex.Message); } catch { /* nothing left to do */ }
            return 0;
        }
        return Dispatch.Run(registration, req, len, reply);
    }

    [UnmanagedCallersOnly]
    private static void OnFree(nint obj)
    {
        try
        {
            var pin = GCHandle.FromIntPtr(obj);
            var exported = (Exported)pin.Target!;
            pin.Free();
            (exported.Target as IDisposable)?.Dispose();
        }
        catch
        {
            // nothing may escape into native code
        }
    }

    /// <summary>One exported object and the handlers of the methods called so far.</summary>
    private sealed class Exported(object target)
    {
        // Object's own methods, and the methods that free the object (run by the server only).
        private static readonly HashSet<string> s_hidden =
            ["GetType", "GetHashCode", "Equals", "ToString", "Dispose", "DisposeAsync"];
        private readonly ConcurrentDictionary<string, Dispatch.Registration> _methods = new();

        public object Target { get; } = target;

        public Dispatch.Registration For(string method) =>
            _methods.TryGetValue(method, out var r) ? r : _methods.GetOrAdd(method, Make);

        private Dispatch.Registration Make(string method)
        {
            var candidates = Target.GetType().GetMethods(BindingFlags.Public | BindingFlags.Instance)
                .Where(m => m.Name == method && !m.IsGenericMethodDefinition && !m.IsSpecialName && !s_hidden.Contains(m.Name))
                .ToArray();
            if (candidates.Length == 0)
                throw new IcpException(IcpStatus.NotFound, $"the object has no method '{method}'");
            if (candidates.Length > 1)
                throw new IcpException(IcpStatus.InvalidArgument, $"the object has more than one method '{method}'");
            var m = candidates[0];
            var types = m.GetParameters().Select(p => p.ParameterType).Append(m.ReturnType).ToArray();
            var fn = Delegate.CreateDelegate(Expression.GetDelegateType(types), Target, m);
            return Invoker.DynamicAsync(method, fn) is { } async
                ? new Dispatch.Registration(null, async, 0)
                : new Dispatch.Registration(Invoker.Dynamic(method, fn), null, 0);
        }
    }
}
