using System;
using System.Runtime.InteropServices;
using ImpulseGraph.Native;

namespace ImpulseGraph.Vm;

/// <summary>
/// Reusable 128-byte-aligned off-heap scratch workspace for executing v0.11 .impb bytecode.
/// </summary>
public sealed unsafe class VmWorkspace : IDisposable
{
    private void* _rawBuf;
    private nuint _capacity;
    private nint _ws;

    public VmWorkspace(ulong scratchBytes = 4UL * 1024UL * 1024UL)
    {
        ulong size = Math.Max(scratchBytes, 65536UL);
        _capacity = (nuint)((size + 127UL) & ~127UL);
        _rawBuf = NativeMemory.AlignedAlloc(_capacity, 128);
        NativeMemory.Clear(_rawBuf, _capacity);
        uint rc = NativeMethods.impulse_workspace_init(_rawBuf, _capacity, out _ws);
        if (rc != 0 || _ws == nint.Zero)
        {
            NativeMemory.AlignedFree(_rawBuf);
            _rawBuf = null;
            throw new InvalidOperationException($"impulse_workspace_init failed: status={rc}");
        }
    }

    private nint EnsureOpen()
    {
        if (_ws == nint.Zero) throw new ObjectDisposedException(nameof(VmWorkspace));
        return _ws;
    }

    public uint Execute(ReadOnlySpan<byte> impb, Snapshot snapshot, ulong gasLimit = ulong.MaxValue)
    {
        ArgumentNullException.ThrowIfNull(snapshot);
        var ws = EnsureOpen();
        if (impb.IsEmpty) throw new ArgumentException("impb must not be empty", nameof(impb));

        var vmParams = new ImpulseVmParams
        {
            GasLimit = gasLimit,
            GeometryOverride = null,
            Bindings = null,
            BindingCount = 0
        };
        fixed (byte* impbPtr = impb)
        {
            uint rc = NativeMethods.impulse_vm_execute(
                impbPtr,
                (nuint)impb.Length,
                snapshot.Handle,
                &vmParams,
                ws,
                null,
                0,
                out _);
            GC.KeepAlive(this);
            GC.KeepAlive(snapshot);
            return rc;
        }
    }

    public uint OutputCount => NativeMethods.impulse_vm_get_output_count(EnsureOpen());

    public ulong[] OutputU64Array(uint slot = 0)
    {
        if (NativeMethods.impulse_vm_get_output(EnsureOpen(), slot, out var view) == 0)
        {
            throw new InvalidOperationException($"Output slot {slot} unavailable");
        }
        var arr = new ulong[view.Length];
        if (view.Length > 0 && view.I64Data != null)
        {
            new ReadOnlySpan<ulong>(view.I64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    }

    public long[] OutputI64Array(uint slot = 0)
    {
        if (NativeMethods.impulse_vm_get_output(EnsureOpen(), slot, out var view) == 0)
        {
            throw new InvalidOperationException($"Output slot {slot} unavailable");
        }
        var arr = new long[view.Length];
        if (view.Length > 0 && view.I64Data != null)
        {
            new ReadOnlySpan<long>(view.I64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    }

    public double[] OutputF64Array(uint slot = 0)
    {
        if (NativeMethods.impulse_vm_get_output(EnsureOpen(), slot, out var view) == 0)
        {
            throw new InvalidOperationException($"Output slot {slot} unavailable");
        }
        var arr = new double[view.Length];
        if (view.Length > 0 && view.F64Data != null)
        {
            new ReadOnlySpan<double>(view.F64Data, (int)view.Length).CopyTo(arr);
        }
        return arr;
    }

    public bool[] OutputBoolArray(uint slot = 0)
    {
        if (NativeMethods.impulse_vm_get_output(EnsureOpen(), slot, out var view) == 0)
        {
            throw new InvalidOperationException($"Output slot {slot} unavailable");
        }
        var arr = new bool[view.Length];
        if (view.Length > 0 && view.BoolDataBits != null)
        {
            for (int i = 0; i < (int)view.Length; i++)
            {
                arr[i] = ((view.BoolDataBits[i >> 6] >> (i & 63)) & 1UL) != 0UL;
            }
        }
        return arr;
    }

    private void Release()
    {
        _ws = nint.Zero;
        if (_rawBuf != null)
        {
            NativeMemory.AlignedFree(_rawBuf);
            _rawBuf = null;
        }
    }

    ~VmWorkspace() => Release();

    public void Dispose()
    {
        Release();
        GC.SuppressFinalize(this);
    }
}
