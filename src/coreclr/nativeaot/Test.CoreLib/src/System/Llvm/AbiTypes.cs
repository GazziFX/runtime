// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// NAOT-LLVM: the layouts of CoreLib's Int128 and vector types, so that the ABI tests in ILCompiler.Compiler.Tests
// classify them as the compiler classifies the real ones (which are recognized only in the system module).

using System.Runtime.CompilerServices;

namespace System
{
    [Intrinsic]
    public readonly struct Int128
    {
        public readonly ulong _lower;
        public readonly ulong _upper;
    }
}

namespace System.Runtime.Intrinsics
{
    [Intrinsic]
    public readonly struct Vector64<T>
    {
        public readonly ulong _00;
    }

    [Intrinsic]
    public readonly struct Vector128<T>
    {
        public readonly Vector64<T> _lower;
        public readonly Vector64<T> _upper;
    }
}
