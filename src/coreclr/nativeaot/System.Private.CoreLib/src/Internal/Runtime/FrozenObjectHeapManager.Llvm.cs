// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Runtime.InteropServices;

namespace Internal.Runtime
{
    internal unsafe partial class FrozenObjectHeapManager
    {
        // Wasm and embedded runtimes back the whole reservation with memory.
        // Start small and let the shared allocator grow segments on demand.
        private const nuint FOH_SEGMENT_DEFAULT_SIZE = 4 * 1024;
        private const nuint FOH_COMMIT_SIZE = 2 * 1024;

        private static void* ClrVirtualReserve(nuint size) => NativeMemory.AllocZeroed(size);

        private static void* ClrVirtualCommit(void* pBase, nuint _) => pBase;

        private static void ClrVirtualFree(void* pBase, nuint _) => NativeMemory.Free(pBase);
    }
}
