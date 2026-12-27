using System;
using System.Runtime.InteropServices;
using ImpulseGraph.Native;

namespace ImpulseGraph;

/// <summary>
/// Managed SafeHandle-backed streaming writer for immutable Impulse Binary Snapshot (.imps) v0.11+ files.
/// </summary>
public sealed class SnapshotWriter : IDisposable
{
    private WriterSafeHandle? _handle;

    public SnapshotWriter(string outputPath, ulong globalFeatures = 1UL)
    {
        ArgumentNullException.ThrowIfNull(outputPath);
        nint ptr = NativeMethods.impulse_writer_create(outputPath, globalFeatures);
        if (ptr == nint.Zero)
        {
            var errPtr = NativeMethods.impulse_get_last_error();
            var err = errPtr != nint.Zero ? Marshal.PtrToStringUTF8(errPtr) : "I/O failure";
            throw new InvalidOperationException($"Failed to create snapshot writer '{outputPath}': {err}");
        }
        _handle = new WriterSafeHandle(ptr);
    }

    private nint EnsureOpen()
    {
        var h = _handle;
        if (h is null || h.IsClosed || h.IsInvalid)
        {
            throw new ObjectDisposedException(nameof(SnapshotWriter));
        }
        return h.DangerousGetHandle();
    }

    public void AddDomain(ushort domainId, byte keyType, string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        var st = NativeMethods.impulse_writer_add_domain(EnsureOpen(), domainId, keyType, name);
        if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"AddDomain failed: {st}");
    }

    public void SetDomainNodeCount(ushort domainIndex, ulong nodeCount)
    {
        var st = NativeMethods.impulse_writer_set_domain_node_count(EnsureOpen(), domainIndex, nodeCount);
        if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"SetDomainNodeCount failed: {st}");
    }

    public unsafe void AddRelation(
        ushort srcDomainId,
        ushort tgtDomainId,
        byte encodingId,
        ulong nodeCount,
        ulong edgeCount,
        ulong sectionFeatures,
        ReadOnlySpan<uint> rowOffsets,
        ReadOnlySpan<uint> colIndices)
    {
        fixed (uint* roPtr = rowOffsets)
        fixed (uint* ciPtr = colIndices)
        {
            var st = NativeMethods.impulse_writer_add_relation(
                EnsureOpen(),
                srcDomainId,
                tgtDomainId,
                encodingId,
                nodeCount,
                edgeCount,
                sectionFeatures,
                roPtr,
                (ulong)rowOffsets.Length * sizeof(uint),
                ciPtr,
                (ulong)colIndices.Length * sizeof(uint));
            if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"AddRelation failed: {st}");
        }
    }

    public void SetRelationName(ushort relationIndex, string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        var st = NativeMethods.impulse_writer_set_relation_name(EnsureOpen(), relationIndex, name);
        if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"SetRelationName failed: {st}");
    }

    public void SetMetadata(string key, string value)
    {
        ArgumentNullException.ThrowIfNull(key);
        ArgumentNullException.ThrowIfNull(value);
        var st = NativeMethods.impulse_writer_set_metadata(EnsureOpen(), key, value);
        if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"SetMetadata failed: {st}");
    }

    public unsafe void AddDomainAttributeInt32(ushort domainIndex, string name, ReadOnlySpan<int> values)
    {
        ArgumentNullException.ThrowIfNull(name);
        fixed (int* ptr = values)
        {
            var st = NativeMethods.impulse_writer_add_domain_attribute(
                EnsureOpen(), domainIndex, name, 0x03 /* INT32 */, 1,
                ptr, (ulong)values.Length * sizeof(int), null, 0);
            if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"AddDomainAttributeInt32 failed: {st}");
        }
    }

    public void FinalizeSnapshot()
    {
        var st = NativeMethods.impulse_writer_finalize(EnsureOpen());
        if (st != ImpulseStatus.Ok) throw new InvalidOperationException($"FinalizeSnapshot failed: {st}");
    }

    public void Dispose()
    {
        var h = System.Threading.Interlocked.Exchange(ref _handle, null);
        h?.Dispose();
    }
}
