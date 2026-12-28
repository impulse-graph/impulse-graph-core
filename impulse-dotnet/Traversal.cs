using System;
using System.Globalization;
using System.Text;

namespace ImpulseGraph;

/// <summary>
/// Domain-bound entrypoint for v0.11 Kleisli fluent traversals (<c>snap.Domain("User").Traverse(...)</c>).
/// </summary>
public readonly struct DomainAnchor
{
    private readonly Snapshot _snapshot;
    private readonly string _domainName;

    internal DomainAnchor(Snapshot snapshot, string domainName)
    {
        _snapshot = snapshot ?? throw new ArgumentNullException(nameof(snapshot));
        ArgumentException.ThrowIfNullOrEmpty(domainName);
        _domainName = domainName;
    }

    /// <summary>Anchor traversal on one or more dense node IDs in this domain.</summary>
    public FluentTraversal Traverse(params ulong[] seedNodeIds)
    {
        ArgumentNullException.ThrowIfNull(seedNodeIds);
        var sb = new StringBuilder("(seed ");
        sb.Append(FluentTraversal.Quote(_domainName));
        for (int i = 0; i < seedNodeIds.Length; i++)
        {
            sb.Append(' ').Append(seedNodeIds[i].ToString(CultureInfo.InvariantCulture));
        }
        sb.Append(')');
        return new FluentTraversal(_snapshot, sb.ToString());
    }

    /// <summary>Anchor traversal on all nodes in this domain (<c>(domain-all "Dom")</c>).</summary>
    public FluentTraversal TraverseAll() =>
        new FluentTraversal(_snapshot, $"(domain-all {FluentTraversal.Quote(_domainName)})");
}

/// <summary>
/// Immutable, composable v0.11 Kleisli fluent traversal builder lowering directly to
/// ImpScheme IR -&gt; <c>impulse_compile_impscm</c> -&gt; <c>ImpulseVM</c> off-heap execution.
/// </summary>
public sealed class FluentTraversal
{
    private readonly Snapshot _snapshot;
    private readonly string _expr;

    internal FluentTraversal(Snapshot snapshot, string expr)
    {
        _snapshot = snapshot ?? throw new ArgumentNullException(nameof(snapshot));
        _expr = expr ?? throw new ArgumentNullException(nameof(expr));
    }

    internal static string Quote(string s)
    {
        ArgumentNullException.ThrowIfNull(s);
        return "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";
    }

    private static string ValidateCmpOp(string op) => op switch
    {
        "==" or "=" => "=",
        "!=" => "!=",
        "<" => "<",
        "<=" => "<=",
        ">" => ">",
        ">=" => ">=",
        _ => throw new ArgumentException($"Unsupported comparison operator '{op}'", nameof(op))
    };

    /// <summary>Single-hop forward walk (<c>(walk :fwd "rel" f)</c>).</summary>
    public FluentTraversal Out(string relation) =>
        new(_snapshot, $"(walk :fwd {Quote(relation)} {_expr})");

    /// <summary>Single-hop reverse walk (<c>(walk :rev "rel" f)</c>).</summary>
    public FluentTraversal In(string relation) =>
        new(_snapshot, $"(walk :rev {Quote(relation)} {_expr})");

    /// <summary>Single-hop bidirectional walk (<c>(walk :both "rel" f)</c>).</summary>
    public FluentTraversal Both(string relation) =>
        new(_snapshot, $"(walk :both {Quote(relation)} {_expr})");

    /// <summary>Transitive forward walk (<c>:transitive+</c> or <c>:transitive*</c>).</summary>
    public FluentTraversal OutTransitive(string relation, bool includeSeed = false) =>
        new(_snapshot, $"(walk :fwd {Quote(relation)} {_expr} {(includeSeed ? ":transitive*" : ":transitive+")})");

    /// <summary>Transitive reverse walk (<c>:transitive+</c> or <c>:transitive*</c>).</summary>
    public FluentTraversal InTransitive(string relation, bool includeSeed = false) =>
        new(_snapshot, $"(walk :rev {Quote(relation)} {_expr} {(includeSeed ? ":transitive*" : ":transitive+")})");

    /// <summary>In-domain node attribute filter against an integer literal.</summary>
    public FluentTraversal Filter(string attrName, string op, long value) =>
        new(_snapshot, $"(node-filter {_expr} (lambda (u) ({ValidateCmpOp(op)} (attr u {Quote(attrName)}) {value.ToString(CultureInfo.InvariantCulture)})))");

    /// <summary>In-domain node attribute filter against a floating-point literal.</summary>
    public FluentTraversal Filter(string attrName, string op, double value) =>
        new(_snapshot, $"(node-filter {_expr} (lambda (u) ({ValidateCmpOp(op)} (attr u {Quote(attrName)}) {value.ToString("G17", CultureInfo.InvariantCulture)})))");

    /// <summary>Frontier set union (<c>(set-union a b)</c>).</summary>
    public FluentTraversal Union(FluentTraversal other)
    {
        ArgumentNullException.ThrowIfNull(other);
        return new(_snapshot, $"(set-union {_expr} {other._expr})");
    }

    /// <summary>Frontier set intersection (<c>(set-intersect a b)</c>).</summary>
    public FluentTraversal Intersect(FluentTraversal other)
    {
        ArgumentNullException.ThrowIfNull(other);
        return new(_snapshot, $"(set-intersect {_expr} {other._expr})");
    }

    /// <summary>Frontier set difference (<c>(set-diff a b)</c>).</summary>
    public FluentTraversal Exclude(FluentTraversal other)
    {
        ArgumentNullException.ThrowIfNull(other);
        return new(_snapshot, $"(set-diff {_expr} {other._expr})");
    }

    /// <summary>Emit canonical ImpScheme S-expression query IR.</summary>
    public string ToImpScm(bool countOnly = false) => countOnly
        ? $"(query (collect :scalar \"count\" (cardinality {_expr})))"
        : $"(query (collect :frontier-ids \"out\" {_expr}))";

    /// <summary>Pre-compile to validated v0.11 .impb bytecode for zero-allocation repeated execution.</summary>
    public byte[] Compile(bool countOnly = false) =>
        _snapshot.CompileImpScm(ToImpScm(countOnly));

    /// <summary>Execute and materialize target domain node IDs.</summary>
    public ulong[] ToArray()
    {
        using var ws = _snapshot.ExecuteImpb(Compile(countOnly: false));
        return ws.OutputU64Array(0);
    }

    /// <summary>Execute and return target frontier cardinality without materializing IDs.</summary>
    public ulong Count()
    {
        using var ws = _snapshot.ExecuteImpb(Compile(countOnly: true));
        var arr = ws.OutputU64Array(0);
        return arr.Length > 0 ? arr[0] : 0UL;
    }
}
