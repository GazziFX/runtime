// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Diagnostics.CodeAnalysis;
using System.Runtime;

namespace Internal.Runtime.Augments
{
    public partial class RuntimeAugments
    {
        [FeatureSwitchDefinition("Internal.Runtime.PreciseVirtualUnwind")]
        public static bool PreciseVirtualUnwind => false;

#if SYSTEM_PRIVATE_CORELIB
        // Test.CoreLib only needs the switch for its exception dispatcher.
        [CLSCompliant(false)]
        public static unsafe int ParsePreciseVirtualUnwindInfo(byte* pUnwindInfo, void** pFunctionPointer = null, void*** ppCallSiteTable = null)
        {
            return PreciseVirtualUnwindInfo.Parse(pUnwindInfo, pFunctionPointer: pFunctionPointer, ppCallSiteTable: ppCallSiteTable);
        }
#endif
    }
}
