using System.Buffers;
using System.Linq.Expressions;
using System.Reflection;
using MessagePack;

namespace IcpService;

/// <summary>Shape of a delegate: parameter types, directions and return type.</summary>
internal sealed class DelegateShape
{
    public DelegateShape(Type delegateType)
        : this(delegateType.GetMethod("Invoke") ?? throw new ArgumentException($"{delegateType.Name} is not a delegate type")) { }

    /// <summary>The shape of any method: a delegate's Invoke or an interface method. With
    /// <paramref name="allowAsync"/>, a method returning <see cref="Task"/> or <see cref="Task{T}"/>
    /// has the shape of the synchronous method (Return is T or void), so its signature matches.</summary>
    public DelegateShape(MethodInfo method, bool allowAsync = false)
    {
        Invoke = method;
        var ps = Invoke.GetParameters();
        Names = ps.Select((p, i) => string.IsNullOrEmpty(p.Name) ? $"p{i + 1}" : p.Name).ToArray();
        Types = ps.Select(p => p.ParameterType.IsByRef ? p.ParameterType.GetElementType()! : p.ParameterType).ToArray();
        Directions = ps.Select(p => !p.ParameterType.IsByRef || p.IsIn ? IcpDirection.In
                                    : p.IsOut ? IcpDirection.Out : IcpDirection.InOut).ToArray();
        Return = Invoke.ReturnType;
        if (allowAsync && (Return == typeof(Task) ||
                           (Return.IsGenericType && Return.GetGenericTypeDefinition() == typeof(Task<>))))
        {
            IsAsync = true;
            Return = Return == typeof(Task) ? typeof(void) : Return.GetGenericArguments()[0];
            if (Directions.Any(d => d != IcpDirection.In))
                throw new ArgumentException($"{method.Name}: a method returning Task cannot have ref or out parameters; " +
                                            "return a tuple or a struct instead");
        }
        else if (typeof(Task).IsAssignableFrom(Return) || Return.Name.StartsWith("ValueTask", StringComparison.Ordinal))
        {
            throw new ArgumentException(allowAsync
                ? $"{method.Name}: use Task or Task<T> for asynchronous methods"
                : "typed delegates (IcpMethod<TDelegate>) are synchronous: for Task methods use a service interface " +
                  "(Register<TService>, Icp.Proxy) or a plain function (Register(name, delegate), Icp.CallAsync)");
        }
    }

    /// <summary>The method returns Task or Task&lt;T&gt; (callers only, see the constructor).</summary>
    public bool IsAsync { get; }

    public MethodInfo Invoke { get; }
    public string[] Names { get; }
    public Type[] Types { get; }
    public IcpDirection[] Directions { get; }
    public Type Return { get; }
    public int Count => Types.Length;
    public bool HasByRef => Directions.Any(d => d != IcpDirection.In) ||
                            Invoke.GetParameters().Any(p => p.ParameterType.IsByRef);
}

/// <summary>Compiled calls between delegates and boxed values (no reflection per call).</summary>
internal static class Invoker
{
    private static readonly MethodInfo CastMethod = typeof(Invoker).GetMethod(nameof(Cast), BindingFlags.NonPublic | BindingFlags.Static)!;

    internal static T Cast<T>(object? value) => value is null ? default! : (T)value;

    private static Expression CastTo(Expression value, Type type) =>
        Expression.Call(CastMethod.MakeGenericMethod(type), value);

    /// <summary>Server side: runs the shape's method on <paramref name="target"/> (a delegate,
    /// or an object implementing an interface) with values[i] as argument i. Values of
    /// ref and out parameters are written back into the array. Returns the boxed result, or
    /// null for void.</summary>
    public static Func<object?[], object?> ForHandler(object target, DelegateShape shape)
    {
        var values = Expression.Parameter(typeof(object[]), "values");
        var locals = shape.Types.Select((t, i) => Expression.Variable(t, shape.Names[i])).ToArray();
        var body = new List<Expression>();
        for (int i = 0; i < locals.Length; i++)
            body.Add(Expression.Assign(locals[i], CastTo(Expression.ArrayIndex(values, Expression.Constant(i)), shape.Types[i])));

        var instance = Expression.Convert(Expression.Constant(target), shape.Invoke.DeclaringType!);
        Expression call = Expression.Call(instance, shape.Invoke, locals);
        var result = Expression.Variable(typeof(object), "result");
        body.Add(shape.Invoke.ReturnType == typeof(void)   // a Task method returns its task
            ? call
            : Expression.Assign(result, Expression.Convert(call, typeof(object))));
        for (int i = 0; i < locals.Length; i++)
            if (shape.Directions[i] != IcpDirection.In)
                body.Add(Expression.Assign(Expression.ArrayAccess(values, Expression.Constant(i)),
                                           Expression.Convert(locals[i], typeof(object))));
        body.Add(result);
        return Expression.Lambda<Func<object?[], object?>>(
            Expression.Block([.. locals, result], body), values).Compile();
    }

    /// <summary>Caller side: a <typeparamref name="TDelegate"/> that collects the in and in/out
    /// arguments, passes them to <paramref name="core"/> and writes back what it returns:
    /// [result, out and in/out values in parameter order].</summary>
    public static TDelegate ForCaller<TDelegate>(DelegateShape shape, Func<object?[], object?[]> core)
        where TDelegate : Delegate
    {
        var ps = shape.Invoke.GetParameters()
            .Select((p, i) => Expression.Parameter(p.ParameterType, shape.Names[i])).ToArray();
        var sent = Expression.NewArrayInit(typeof(object),
            ps.Where((_, i) => shape.Directions[i] != IcpDirection.Out)
              .Select(p => (Expression)Expression.Convert(p, typeof(object))));
        var reply = Expression.Variable(typeof(object[]), "reply");
        var body = new List<Expression>
        {
            Expression.Assign(reply, Expression.Invoke(Expression.Constant(core), sent)),
        };
        int k = 1;
        for (int i = 0; i < ps.Length; i++)
            if (shape.Directions[i] != IcpDirection.In)
                body.Add(Expression.Assign(ps[i], CastTo(Expression.ArrayIndex(reply, Expression.Constant(k++)), shape.Types[i])));
        if (shape.Return != typeof(void))
            body.Add(CastTo(Expression.ArrayIndex(reply, Expression.Constant(0)), shape.Return));
        else
            body.Add(Expression.Empty());
        return Expression.Lambda<TDelegate>(Expression.Block(shape.Return, [reply], body), ps).Compile();
    }

    /// <summary>A plain function as a byte-level handler: arguments from a MessagePack array,
    /// the result as one value (empty reply for void), as icp.hpp does.</summary>
    public static IcpHandler Dynamic(string method, Delegate fn)
    {
        var shape = new DelegateShape(fn.GetType());
        if (shape.HasByRef)
            throw new ArgumentException($"'{method}': ref and out parameters need a typed method (IcpMethod<TDelegate>)");
        var run = ForHandler(fn, shape);
        return request => EncodeResult(shape, run(ReadArgs(method, shape, request)));
    }

    /// <summary>A plain function returning Task or Task&lt;T&gt; as an asynchronous handler;
    /// null for a synchronous function.</summary>
    public static IcpAsyncHandler? DynamicAsync(string method, Delegate fn)
    {
        var shape = new DelegateShape(fn.GetType().GetMethod("Invoke")!, allowAsync: true);
        if (!shape.IsAsync) return null;
        var run = ForHandler(fn, shape);
        var resultOf = TaskResult(shape.Return);
        return async request =>
        {
            var task = (Task?)run(ReadArgs(method, shape, request.Span))
                       ?? throw new InvalidOperationException($"'{method}' returned a null task");
            await task.ConfigureAwait(false);
            return EncodeResult(shape, resultOf(task));
        };
    }

    /// <summary>The result of a completed Task&lt;T&gt; as an object (null for Task).</summary>
    public static Func<Task, object?> TaskResult(Type resultType)
    {
        if (resultType == typeof(void)) return _ => null;
        var task = Expression.Parameter(typeof(Task), "task");
        var taskType = typeof(Task<>).MakeGenericType(resultType);
        var body = Expression.Convert(Expression.Property(Expression.Convert(task, taskType), "Result"), typeof(object));
        return Expression.Lambda<Func<Task, object?>>(body, task).Compile();
    }

    /// <summary>A CancellationToken parameter of a plain function is not sent: it gets the
    /// token of the handler's chain (<see cref="IcpChain.CancellationToken"/>).</summary>
    private static object?[] ReadArgs(string method, DelegateShape shape, ReadOnlySpan<byte> request)
    {
        var args = new object?[shape.Count];
        int sent = shape.Types.Count(t => t != typeof(CancellationToken));
        if (sent != shape.Count)
        {
            var token = IcpChain.Current?.CancellationToken ?? CancellationToken.None;
            for (int i = 0; i < shape.Count; i++)
                if (shape.Types[i] == typeof(CancellationToken)) args[i] = token;
        }
        if (sent == 0) return args;
        var reader = new MessagePackReader(request.ToArray());
        int count;
        try { count = reader.ReadArrayHeader(); }
        catch (MessagePackSerializationException) { count = -1; }
        catch (EndOfStreamException) { count = -1; }
        if (count != sent)
            throw new IcpException(IcpStatus.InvalidArgument,
                $"'{method}' expects {sent} argument(s) in a MessagePack array");
        for (int i = 0, n = 0; i < shape.Count; i++)
            if (shape.Types[i] != typeof(CancellationToken))
                args[i] = Codec.Read(ref reader, shape.Types[i], $"'{method}' argument {++n}", IcpStatus.InvalidArgument);
        return args;
    }

    private static byte[]? EncodeResult(DelegateShape shape, object? result)
    {
        if (shape.Return == typeof(void)) return null;
        using var exporting = new ObjectExport.ResultScope();   // objects in the result are exported
        var buffer = new ArrayBufferWriter<byte>(64);
        var writer = new MessagePackWriter(buffer);
        Codec.Write(ref writer, shape.Return, result);
        writer.Flush();
        return buffer.WrittenSpan.ToArray();
    }
}
