// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "ShadowStack.inl"
#if defined(TARGET_WINDOWS) && defined(HOST_AMD64)
#include "LocalRootTable.h"
#endif

static void EnumLlvmShadowStack(Thread* thread, PTR_OBJECTREF bottom, PTR_OBJECTREF top, ScanFunc* callback, ScanContext* context)
{
    if (!context->promotion || bottom == top)
        return;

#if defined(TARGET_WINDOWS) && defined(HOST_AMD64)
    LocalRootTable locals;
#else
    (void)thread;
#endif
    LlvmShadowStackWalker stack(bottom, top);
    size_t slots;
    const uint8_t* gcMap;
    uintptr_t method;
    while (stack.Next(slots, gcMap, method))
    {
        top = (PTR_OBJECTREF)stack.Top();
        if (gcMap == nullptr)
            continue;

#if defined(TARGET_WINDOWS) && defined(HOST_AMD64)
        if (auto* entry = locals.FromToken(stack.Top(), slots, gcMap))
        {
            LocalRootTable::Pin(thread, entry, stack.Top(), callback, context);
            continue;
        }
#endif
        // LSSA spills live roots at safepoints but LLVM may keep a second copy
        // in a register or on the machine stack. Pin the mapped shadow slots
        // (including interior pointers) so those copies stay valid.
        for (size_t i = 0; i < slots; ++i)
        {
            if ((gcMap[i / 8] & (1u << (i % 8))) != 0)
                EnumGcRefsInRegionConservatively(top + i, top + i + 1, callback, context);
        }
    }

    EnumGcRefsInRegionConservatively(bottom, (PTR_OBJECTREF)stack.Top(), callback, context);
}
