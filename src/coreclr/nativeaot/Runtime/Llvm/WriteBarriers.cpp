// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include <string.h>

class Object;

#include "daccess.h"
#include "CommonTypes.h"
#include "CommonMacros.h"
#include "CommonMacros.inl"
#include "GCMemoryHelpers.inl"
#include "volatile.h"

#include "VirtualUnwind.h"

// Publish the object: on weakly ordered targets, its initialization must be visible to any thread
// that observes the reference. Keep in sync with "RuntimeHelpers::barrier" in "llvminline.cpp".
FORCEINLINE void StoreObjectReference(Object** dst, Object* ref)
{
#ifdef FEATURE_LLVM_WEAK_ORDERING
    VolatileStore(dst, ref);
#else
    *dst = ref;
#endif
}

FCIMPL_NO_SS(void, RhpAssignRef, Object** dst, Object* ref)
{
    // Note: the caller (codegen) is responsible for null checking.
    StoreObjectReference(dst, ref);
    InlineWriteBarrier(dst, ref);
}
FCIMPLEND

FCIMPL_NO_SS(void, RhpCheckedAssignRef, Object** dst, Object* ref)
{
    // Note: the caller (codegen) is responsible for null checking.
    StoreObjectReference(dst, ref);
    InlineCheckedWriteBarrier(dst, ref);
}
FCIMPLEND

FCIMPL2(void, RhpAssignRefWithShadowStack, Object** dst, Object* ref)
{
    // This "overload" is only used by the class library.
    ASSERT(dst != nullptr);
    return RhpAssignRef(dst, ref);
}
FCIMPLEND
