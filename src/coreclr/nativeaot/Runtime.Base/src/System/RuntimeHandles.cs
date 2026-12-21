// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//
// The following type is present only because the C# compiler assumes this type always exists
//

namespace System
{
    // NAOT-LLVM: public and pointer-sized for RuntimeHelpers.InitializeArray in Test.CoreLib, which the static
    // constructor interpreter models like the real handle.
    public struct RuntimeFieldHandle
    {
#pragma warning disable 169 // The field is never used
        private IntPtr _value;
#pragma warning restore 169
    }

    internal struct RuntimeMethodHandle
    {
    }
}
