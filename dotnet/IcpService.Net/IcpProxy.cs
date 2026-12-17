using System.Collections.Concurrent;
using System.Reflection;

namespace IcpService;

/// <summary>
/// Name and version of an interface method on the wire. Without it the method's own name and
/// version 1 are used.
/// <code>
/// public interface IDevice
/// {
///     int Measure(int channel, ref double gain, out string unit);
///     [IcpMethod("MoveTo", Version = 2)] MoveResult Move(double target, double speed);
/// }
/// </code>
/// </summary>
[AttributeUsage(AttributeTargets.Method, Inherited = false)]
public sealed class IcpMethodAttribute(string? name = null) : Attribute
{
    public string? Name { get; } = name;
    public uint Version { get; init; } = 1;
}

/// <summary>One interface method as a typed method.</summary>
internal sealed class ServiceMethod
{
    public ServiceMethod(MethodInfo info)
    {
        if (info.IsGenericMethodDefinition)
            throw new ArgumentException($"{info.DeclaringType!.Name}.{info.Name}: generic methods cannot be called remotely");
        var attribute = info.GetCustomAttribute<IcpMethodAttribute>();
        Shape = new DelegateShape(info, allowAsync: true);
        string name = attribute?.Name ?? info.Name;
        var (result, ps) = TypedCodec.Describe(Shape);
        Description = new IcpMethod(name, attribute?.Version ?? 1, result, ps);
        Codec = new TypedCodec(name, Shape);
        if (Shape.IsAsync)
        {
            var convert = Shape.Return == typeof(void)
                ? typeof(ServiceMethod).GetMethod(nameof(AsVoidTask), BindingFlags.NonPublic | BindingFlags.Static)!
                : typeof(ServiceMethod).GetMethod(nameof(AsTask), BindingFlags.NonPublic | BindingFlags.Static)!
                    .MakeGenericMethod(Shape.Return);
            ToTask = convert.CreateDelegate<Func<Task<object?[]>, object>>();
        }
    }

    /// <summary>For methods returning Task: turns the decoded reply into the method's task type.</summary>
    public Func<Task<object?[]>, object>? ToTask { get; }

    private static object AsTask<T>(Task<object?[]> reply) => Unwrap<T>(reply);
    private static object AsVoidTask(Task<object?[]> reply) => (Task)reply;

    private static async Task<T> Unwrap<T>(Task<object?[]> reply) => (T)(await reply.ConfigureAwait(false))[0]!;

    public DelegateShape Shape { get; }
    public IcpMethod Description { get; }
    public TypedCodec Codec { get; }
    public string Name => Description.Name;
}

/// <summary>The methods of a service interface, checked and described once per type.</summary>
internal sealed class ServiceContract
{
    private static readonly ConcurrentDictionary<Type, ServiceContract> s_cache = new();

    private ServiceContract(Type type)
    {
        if (!type.IsInterface)
            throw new ArgumentException($"{type.Name} is not an interface: proxies and services are defined by an interface");
        var interfaces = new[] { type }.Concat(type.GetInterfaces()).ToArray();
        if (interfaces.SelectMany(i => i.GetProperties()).FirstOrDefault() is { } property)
            throw new ArgumentException($"{type.Name}.{property.Name}: properties cannot be called remotely; use methods");
        if (interfaces.SelectMany(i => i.GetEvents()).FirstOrDefault() is { } ev)
            throw new ArgumentException($"{type.Name}.{ev.Name}: events cannot be called remotely");

        Methods = interfaces.SelectMany(i => i.GetMethods())
            .Where(m => m.IsAbstract && !m.IsStatic)
            .Select(m => new ServiceMethod(m))
            .ToArray();
        if (Methods.GroupBy(m => m.Name).FirstOrDefault(g => g.Count() > 1) is { } duplicate)
            throw new ArgumentException($"{type.Name}: more than one method is named '{duplicate.Key}'; " +
                                        "overloads need distinct names, e.g. [IcpMethod(\"MeasureAll\")]");
        foreach (var m in Methods) _ = m.Description.Signature;   // an invalid description fails now
        ByInfo = Methods.ToDictionary(m => m.Shape.Invoke);
    }

    public ServiceMethod[] Methods { get; }
    public IReadOnlyDictionary<MethodInfo, ServiceMethod> ByInfo { get; }

    public static ServiceContract For(Type type) => s_cache.TryGetValue(type, out var contract)
        ? contract
        : s_cache.GetOrAdd(type, new ServiceContract(type));   // a failure is not cached

    /// <summary>Registers every method of <paramref name="implementation"/>.</summary>
    public void Register(object implementation, Action<IcpMethod, IcpHandler> registerRaw)
    {
        ArgumentNullException.ThrowIfNull(implementation);
        if (Methods.FirstOrDefault(m => m.Shape.IsAsync) is { } asyncMethod)
            throw new ArgumentException($"{asyncMethod.Shape.Invoke.DeclaringType!.Name}.{asyncMethod.Shape.Invoke.Name}: " +
                                        "serving methods that return Task comes with Phase 3, task 2; " +
                                        "serve a synchronous interface (a Task method may still call it)");
        foreach (var m in Methods)
            registerRaw(m.Description, m.Codec.Handler(Invoker.ForHandler(implementation, m.Shape)));
    }
}

/// <summary>The object behind <see cref="Icp.Proxy{TService}(string, int)"/>: every interface
/// call becomes a typed call; out and ref arguments are written back after a successful reply.</summary>
public class IcpProxy : DispatchProxy
{
    private ServiceContract? _contract;
    private Func<string, byte[], byte[]>? _send;
    private Func<string, byte[], Task<byte[]>>? _sendAsync;

    internal static TService Create<TService>(Func<string, byte[], byte[]> send,
                                              Func<string, byte[], Task<byte[]>> sendAsync) where TService : class
    {
        var contract = ServiceContract.For(typeof(TService));
        var proxy = DispatchProxy.Create<TService, IcpProxy>();
        var self = (IcpProxy)(object)proxy;
        self._contract = contract;
        self._send = send;
        self._sendAsync = sendAsync;
        return proxy;
    }

    /// <inheritdoc/>
    protected override object? Invoke(MethodInfo? targetMethod, object?[]? args)
    {
        ArgumentNullException.ThrowIfNull(targetMethod);
        if (!_contract!.ByInfo.TryGetValue(targetMethod, out var m))
            throw new NotSupportedException($"{targetMethod.Name} is not a remote method");
        args ??= [];
        var shape = m.Shape;
        var sent = new object?[shape.Directions.Count(d => d != IcpDirection.Out)];
        for (int i = 0, k = 0; i < shape.Count; i++)
            if (shape.Directions[i] != IcpDirection.Out) sent[k++] = args[i];

        if (m.ToTask is { } toTask)
            return toTask(CallAsync(m, sent));   // only in parameters: nothing to write back

        object?[] reply = m.Codec.ReadReply(_send!(m.Name, m.Codec.MakeRequest(m.Description.Signature, sent)));

        for (int i = 0, k = 1; i < shape.Count; i++)
            if (shape.Directions[i] != IcpDirection.In) args[i] = reply[k++];
        return shape.Return == typeof(void) ? null : reply[0];
    }

    private async Task<object?[]> CallAsync(ServiceMethod m, object?[] sent)
    {
        // An async method: an error in packing the request comes from the task, too.
        return m.Codec.ReadReply(await _sendAsync!(m.Name, m.Codec.MakeRequest(m.Description.Signature, sent))
                                     .ConfigureAwait(false));
    }
}
