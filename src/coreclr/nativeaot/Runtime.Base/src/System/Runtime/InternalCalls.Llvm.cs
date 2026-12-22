// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//
// Internal calls specific to the LLVM backend.
//
using System.Runtime.CompilerServices;

namespace System.Runtime
{
    internal static partial class InternalCalls
    {
#if LLVM_NATIVE_FRAMES
        [RuntimeImport(EntryPoint = "RhpLlvmNextNativeFrame")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern unsafe void* RhpLlvmNextNativeFrame(void* frame);
#else
        [RuntimeImport(EntryPoint = "RhpGetCurrentThreadShadowStackBottom")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern unsafe void* RhpGetCurrentThreadShadowStackBottom();
#endif

        [RuntimeImport(EntryPoint = "RhpGetLastSparseVirtualUnwindFrameRef")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern unsafe void* RhpGetLastSparseVirtualUnwindFrameRef();

        [RuntimeImport(EntryPoint = "RhpGetLastPreciseVirtualUnwindFrame")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern unsafe void* RhpGetLastPreciseVirtualUnwindFrame();

        [RuntimeImport(EntryPoint = "RhpThrowNativeException")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern void RhpThrowNativeException();

        [RuntimeImport(EntryPoint = "RhpReleaseNativeException")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern void RhpReleaseNativeException();

        [RuntimeImport(EntryPoint = "RhpAssignRefWithShadowStack")]
        [MethodImpl(MethodImplOptions.InternalCall)]
        internal static extern void RhpAssignRef(ref object? address, object? obj);
    }
}
