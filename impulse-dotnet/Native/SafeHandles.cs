using Microsoft.Win32.SafeHandles;

namespace ImpulseGraph.Native;

/// <summary>
/// Critical-finalizer SafeHandle owning a native <c>impulse_snapshot_t*</c>.
/// Guarantees <c>impulse_snapshot_close</c> is invoked even if <c>Dispose()</c> is skipped.
/// </summary>
internal sealed class SnapshotSafeHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    private SnapshotSafeHandle() : base(ownsHandle: true) { }

    internal SnapshotSafeHandle(nint existingHandle) : base(ownsHandle: true)
    {
        SetHandle(existingHandle);
    }

    protected override bool ReleaseHandle()
    {
        if (handle != nint.Zero)
        {
            NativeMethods.impulse_snapshot_close(handle);
            handle = nint.Zero;
        }
        return true;
    }
}

/// <summary>
/// Critical-finalizer SafeHandle owning a native <c>impulse_writer_t*</c>.
/// </summary>
internal sealed class WriterSafeHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    private WriterSafeHandle() : base(ownsHandle: true) { }

    internal WriterSafeHandle(nint existingHandle) : base(ownsHandle: true)
    {
        SetHandle(existingHandle);
    }

    protected override bool ReleaseHandle()
    {
        if (handle != nint.Zero)
        {
            NativeMethods.impulse_writer_destroy(handle);
            handle = nint.Zero;
        }
        return true;
    }
}
