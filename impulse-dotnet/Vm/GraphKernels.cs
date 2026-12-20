using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;
using ImpulseGraph.Native;

namespace ImpulseGraph.Vm;

/// <summary>
/// Typed facade over all 16 OP_GRAPH_KERNEL (0x3B) subops (0..15) backed by
/// C-ABI <c>impulse_compile_impk</c> and <c>impulse_vm_execute</c>.
/// </summary>
public sealed class GraphKernels
{
    private readonly Snapshot _snapshot;
    private readonly int _scratchBytes;

    public GraphKernels(Snapshot snapshot, int scratchBytes = 4 * 1024 * 1024)
    {
        _snapshot = snapshot ?? throw new ArgumentNullException(nameof(snapshot));
        _scratchBytes = Math.Max(scratchBytes, 65536);
    }

    private static string Q(string s)
    {
        ArgumentNullException.ThrowIfNull(s);
        return "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";
    }

    private static string FmtSeeds(ReadOnlySpan<ulong> seeds)
    {
        if (seeds.IsEmpty)
        {
            throw new ArgumentException("seeds must not be empty", nameof(seeds));
        }
        var sb = new StringBuilder("[");
        for (int i = 0; i < seeds.Length; i++)
        {
            if (i > 0) sb.Append(", ");
            sb.Append(seeds[i].ToString(CultureInfo.InvariantCulture));
        }
        sb.Append(']');
        return sb.ToString();
    }

    public unsafe byte[] CompileImpK(string script)
    {
        ArgumentNullException.ThrowIfNull(script);
        nint snapPtr = _snapshot.Handle;
        byte* errBuf = stackalloc byte[512];
        int rc = NativeMethods.impulse_compile_impk(
            script,
            snapPtr,
            1,
            out byte* outPtr,
            out nuint outLen,
            errBuf,
            512
        );
        if (rc != 0 || outPtr == null)
        {
            string msg = Marshal.PtrToStringUTF8((nint)errBuf) ?? $"impulse_compile_impk failed: rc={rc}";
            throw new InvalidOperationException(msg);
        }
        try
        {
            var bytes = new byte[(int)outLen];
            new ReadOnlySpan<byte>(outPtr, (int)outLen).CopyTo(bytes);
            return bytes;
        }
        finally
        {
            NativeMethods.impulse_vm_free_bytes(outPtr);
        }
    }

    private unsafe T ExecWithView<T>(string script, Func<ImpulseVmOutputView, T> extract)
    {
        byte[] impb = CompileImpK(script);
        nuint aligned = (nuint)((_scratchBytes + 127) & ~127);
        void* buf = NativeMemory.AlignedAlloc(aligned, 128);
        try
        {
            NativeMemory.Clear(buf, aligned);
            uint initRc = NativeMethods.impulse_workspace_init(buf, aligned, out nint ws);
            if (initRc != 0 || ws == nint.Zero)
            {
                throw new InvalidOperationException($"impulse_workspace_init failed: status={initRc}");
            }
            var vmParams = new ImpulseVmParams
            {
                GasLimit = ulong.MaxValue,
                GeometryOverride = null,
                Bindings = null,
                BindingCount = 0
            };
            fixed (byte* impbPtr = impb)
            {
                uint rc = NativeMethods.impulse_vm_execute(
                    impbPtr,
                    (nuint)impb.Length,
                    _snapshot.Handle,
                    &vmParams,
                    ws,
                    null,
                    0,
                    out _
                );
                if (rc != 0)
                {
                    throw new InvalidOperationException($"impulse_vm_execute failed: status={rc}");
                }
            }
            if (NativeMethods.impulse_vm_get_output(ws, 0, out ImpulseVmOutputView view) == 0)
            {
                throw new InvalidOperationException("Output slot 0 unavailable");
            }
            return extract(view);
        }
        finally
        {
            NativeMemory.AlignedFree(buf);
        }
    }

    private unsafe ulong[] ExecU64Vec(string script) => ExecWithView(script, view =>
    {
        var arr = new ulong[view.Length];
        if (view.Length > 0 && view.I64Data != null)
        {
            new ReadOnlySpan<ulong>(view.I64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    });

    private unsafe long[] ExecI64Vec(string script) => ExecWithView(script, view =>
    {
        var arr = new long[view.Length];
        if (view.Length > 0 && view.I64Data != null)
        {
            new ReadOnlySpan<long>(view.I64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    });

    private unsafe double[] ExecF64Vec(string script) => ExecWithView(script, view =>
    {
        var arr = new double[view.Length];
        if (view.Length > 0 && view.F64Data != null)
        {
            new ReadOnlySpan<double>(view.F64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    });

    /// <summary>Subop 0: Afforest Weakly Connected Components.</summary>
    public ulong[] CC(string relation) => ExecU64Vec($"r = cc({Q(relation)})");

    /// <summary>Subop 1: Exact k-core coreness numbers.</summary>
    public ulong[] KCore(string relation) => ExecU64Vec($"r = kcore({Q(relation)})");

    /// <summary>Subop 2: k-core frontier boolean mask (coreness >= k).</summary>
    public unsafe bool[] KCoreFrontier(string relation, ushort k) =>
        ExecWithView($"r = kcore_frontier({Q(relation)}, {k})", view =>
        {
            var arr = new bool[view.Length];
            if (view.Length > 0 && view.BoolDataBits != null)
            {
                for (int i = 0; i < (int)view.Length; i++)
                {
                    arr[i] = ((view.BoolDataBits[i >> 6] >> (i & 63)) & 1UL) != 0UL;
                }
            }
            return arr;
        });

    /// <summary>Subop 3: Exact global triangle count.</summary>
    public ulong Triangles(string relation) => ExecU64Vec($"r = triangles({Q(relation)})")[0];

    /// <summary>Subop 4: Per-vertex triangle counts.</summary>
    public ulong[] TrianglesVec(string relation) => ExecU64Vec($"r = triangles_vec({Q(relation)})");

    /// <summary>Subop 5: Direction-optimizing BFS hop distances (-1 = unreachable).</summary>
    public long[] BfsLevels(string relation, ReadOnlySpan<ulong> seeds, ushort maxDepth = 0)
    {
        string s = FmtSeeds(seeds);
        return ExecI64Vec(maxDepth > 0
            ? $"r = bfs_levels({Q(relation)}, {s}, {maxDepth})"
            : $"r = bfs_levels({Q(relation)}, {s})");
    }

    /// <summary>Subop 6: Direction-optimizing BFS predecessor tree.</summary>
    public long[] BfsParent(string relation, ReadOnlySpan<ulong> seeds, ushort maxDepth = 0)
    {
        string s = FmtSeeds(seeds);
        return ExecI64Vec(maxDepth > 0
            ? $"r = bfs_parent({Q(relation)}, {s}, {maxDepth})"
            : $"r = bfs_parent({Q(relation)}, {s})");
    }

    /// <summary>Subop 7: Delta-stepping SSSP shortest distances.</summary>
    public double[] SsspDelta(string relation, ReadOnlySpan<ulong> seeds, string? weightAttr = null)
    {
        string s = FmtSeeds(seeds);
        return ExecF64Vec(!string.IsNullOrEmpty(weightAttr)
            ? $"r = sssp_delta({Q(relation)}, {s}, {Q(weightAttr)})"
            : $"r = sssp_delta({Q(relation)}, {s})");
    }

    /// <summary>Subop 8: Pull-based PageRank.</summary>
    public double[] PageRankPull(string relation, double damping = 0.85, ushort iters = 20) =>
        ExecF64Vec($"r = pagerank_pull({Q(relation)}, {damping.ToString("G17", CultureInfo.InvariantCulture)}, {iters})");

    /// <summary>Subop 9: Forward-Backward + Coloring Strongly Connected Components.</summary>
    public ulong[] SCC(string relation) => ExecU64Vec($"r = scc({Q(relation)})");

    /// <summary>Subop 10: Kahn's topological sort.</summary>
    public ulong[] TopoSort(string relation) => ExecU64Vec($"r = topo_sort({Q(relation)})");

    /// <summary>Subop 11: Label Propagation community detection.</summary>
    public ulong[] LPA(string relation, ushort iters = 10) =>
        ExecU64Vec($"r = lpa({Q(relation)}, {iters})");

    /// <summary>Subop 12: Boruvka Minimum Spanning Forest total weight.</summary>
    public double MsfBoruvka(string relation, string? weightAttr = null) =>
        ExecF64Vec(!string.IsNullOrEmpty(weightAttr)
            ? $"r = msf_boruvka({Q(relation)}, {Q(weightAttr)})"
            : $"r = msf_boruvka({Q(relation)})")[0];

    /// <summary>Subop 13: Andersen-Chung-Lang Personalized PageRank.</summary>
    public double[] PprAcl(string relation, ReadOnlySpan<ulong> seeds, double alpha = 0.15, ushort epsExp = 4) =>
        ExecF64Vec($"r = ppr_acl({Q(relation)}, {FmtSeeds(seeds)}, {alpha.ToString("G17", CultureInfo.InvariantCulture)}, {epsExp})");

    /// <summary>Subop 14: Common Neighbors link prediction from srcNode.</summary>
    public ulong[] LinkPredCn(string relation, ulong srcNode) =>
        ExecU64Vec($"r = link_pred_cn({Q(relation)}, {srcNode})");

    /// <summary>Subop 15: Jaccard link prediction from srcNode.</summary>
    public double[] LinkPredJaccard(string relation, ulong srcNode) =>
        ExecF64Vec($"r = link_pred_jaccard({Q(relation)}, {srcNode})");
}
