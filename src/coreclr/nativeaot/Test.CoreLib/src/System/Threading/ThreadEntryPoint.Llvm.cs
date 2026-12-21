// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Runtime.InteropServices;

namespace System.Threading
{
    // NAOT-LLVM: the bootstrapper of the LLVM runtime registers the entry point of managed threads. Test.CoreLib has no
    // managed threads, so nothing ever starts one.
    internal static class ThreadEntryPoint
    {
#if TARGET_WINDOWS
        [UnmanagedCallersOnly(EntryPoint = "ThreadEntryPoint")]
        private static uint Run(IntPtr parameter) => 0;
#else
        [UnmanagedCallersOnly(EntryPoint = "ThreadEntryPoint")]
        private static IntPtr Run(IntPtr parameter) => IntPtr.Zero;
#endif
    }
}
