// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime;

using Internal.Runtime.CompilerHelpers;

namespace Internal.Runtime
{
    // NAOT-LLVM: the helper behind the thread static accesses of the LLVM flavor. This is a reduced version of the one
    // in System.Private.CoreLib: the storage of a type is always allocated here, none of it is inlined into the thread.
    internal static class ThreadStatics
    {
        internal static unsafe object GetThreadStaticBaseForType(TypeManagerSlot* pModuleData, int typeTlsIndex)
        {
            int moduleIndex = pModuleData->ModuleIndex;

            // The array holds the thread statics of every module of the thread.
            ref object[][] threadStorage = ref RuntimeImports.RhGetThreadStaticStorage();
            if (threadStorage == null)
            {
                threadStorage = new object[moduleIndex + 1][];
            }
            else if (moduleIndex >= threadStorage.Length)
            {
                object[][] newStorage = new object[moduleIndex + 1][];
                for (int i = 0; i < threadStorage.Length; i++)
                    newStorage[i] = threadStorage[i];
                threadStorage = newStorage;
            }

            // The array holds the block of the thread static fields of each type of the module.
            ref object[] moduleStorage = ref threadStorage[moduleIndex];
            if (moduleStorage == null)
            {
                moduleStorage = new object[typeTlsIndex + 1];
            }
            else if (typeTlsIndex >= moduleStorage.Length)
            {
                int newSize = moduleStorage.Length * 2;
                if (newSize < typeTlsIndex + 1)
                    newSize = typeTlsIndex + 1;
                object[] newStorage = new object[newSize];
                for (int i = 0; i < moduleStorage.Length; i++)
                    newStorage[i] = moduleStorage[i];
                moduleStorage = newStorage;
            }

            object threadStaticBase = moduleStorage[typeTlsIndex];
            if (threadStaticBase == null)
            {
                int length;
                IntPtr* threadStaticRegion = (IntPtr*)RuntimeImports.RhGetModuleSection(pModuleData->TypeManager, ReadyToRunSectionType.ThreadStaticRegion, out length);
                if (typeTlsIndex >= length / sizeof(IntPtr))
                    RuntimeExceptionHelpers.FailFast("Unknown thread static region");

                threadStaticBase = RuntimeImports.RhNewObject((MethodTable*)threadStaticRegion[typeTlsIndex]);
                moduleStorage[typeTlsIndex] = threadStaticBase;
            }

            return threadStaticBase;
        }
    }
}
