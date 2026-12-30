// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Only these FCALL bodies run behind the Win64 register-save entries.
#ifdef LLVM_REGISTER_ROOTS
#define RhpNewFast LgcrBody_RhpNewFast
#define RhpNewFinalizable LgcrBody_RhpNewFinalizable
#define RhpNewArrayFast LgcrBody_RhpNewArrayFast
#define RhpNewPtrArrayFast LgcrBody_RhpNewPtrArrayFast
#define RhNewString LgcrBody_RhNewString
#endif

#include "common.h"
#include "CommonTypes.h"
#include "CommonMacros.h"
#include "daccess.h"
#include "CommonMacros.inl"
#include "Pal.h"
#include "rhassert.h"

#include "slist.h"
#include "rhbinder.h"
#include "regdisplay.h"
#include "StackFrameIterator.h"
#include "thread.h"
#include "RegisterRoots.h"
#include "threadstore.h"
#include "threadstore.inl"
#include "thread.inl"

#include "MethodTable.h"
#include "TypeManager.h"
#include "MethodTable.inl"
#include "ObjectLayout.h"

#ifdef LLVM_REGISTER_ROOTS
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
#error RegisterRoots.s requires standard Win64 object headers
#endif
static_assert(offsetof(RuntimeThreadLocals, m_eeAllocContext) == 0);
static_assert(offsetof(ee_alloc_context, m_rgbAllocContextBuffer) == 8);
extern "C" const uint8_t RhpLlvmRegisterRootsV2 = 1;
#endif

//
// LLVM allocators take a shadow stack argument to avoid saving it on the fast path.
//
// ILC retains a reference to the matching layout in the data module.
#ifdef TARGET_EMBEDDED
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
extern "C" const uint8_t RhpCompactObjectHeaders = 1;
#else
extern "C" const uint8_t RhpStandardObjectHeaders = 1;
#endif
#endif

extern "C" void* RhpGcAlloc(MethodTable* pEEType, uint32_t uFlags, uintptr_t numElements, void* pTransitionFrame);

// Note that the emulated exception handling model requires us to call all managed methods that may/will throw
// only in the tail-like position so that control can immediately return to the caller in case of an exception.
#ifdef LLVM_NATIVE_FRAMES
extern "C" void F_CALL_CONV RhExceptionHandling_FailedAllocation(MethodTable* pEEType, bool isOverflow);
#else
extern "C" void F_CALL_CONV RhExceptionHandling_FailedAllocation(void* pShadowStack, MethodTable* pEEType, bool isOverflow);
#endif

// Automatic finalization.
extern "C" void F_CALL_CONV RhpPInvoke(PInvokeTransitionFrame* pFrame);
extern "C" void F_CALL_CONV RhpPInvokeReturn(PInvokeTransitionFrame* pFrame);
extern bool g_FinalizationRequestPending;
void FinalizeFinalizableObjects();

// Capture the return slot in the outer FCALL, never in the GC slow path.
#ifdef LLVM_WIN64_GC_ANCHORS
#define ALLOCATION_CALLER LLVM_ENTRY_RETURN_SLOT()
#else
#define ALLOCATION_CALLER nullptr
#endif
#ifdef LLVM_NATIVE_FRAMES
#define ALLOCATION_TRANSITION (LLVM_ENTRY_RETURN_SLOT() + 1)
#else
#define ALLOCATION_TRANSITION pShadowStack
#endif
static Object* AllocateObject(void* pShadowStack, MethodTable* pEEType, uint32_t uFlags, uintptr_t numElements,
                              void* caller = nullptr)
{
    // Save the current shadow stack before calling into GC; we may need to scan it for live references.
    PInvokeTransitionFrame* pFrame = (PInvokeTransitionFrame*)pShadowStack;
#ifdef LLVM_WIN64_GC_ANCHORS
    auto* thread = ThreadStore::RawGetCurrentThread();
    if (caller)
        thread->PublishLlvmAnchor(pShadowStack, caller, LlvmGcAnchor::Allocation);
#endif
    Object* obj = (Object*)RhpGcAlloc(pEEType, uFlags, numElements, pFrame);
#ifdef LLVM_WIN64_GC_ANCHORS
    thread->ClearLlvmAnchor();
#endif

#if defined(TARGET_LLVM) && !defined(FEATURE_LLVM_MANAGED_THREADS)
    if (g_FinalizationRequestPending)
    {
        Thread* pThread = ThreadStore::GetCurrentThread();
        GCFrameRegistration gc; // GC-protect our exposed object.
        if (obj != nullptr)
        {
            gc.m_pThread = pThread;
            gc.m_pObjRefs = (void**)&obj;
            gc.m_numObjRefs = 1;
            gc.m_MaybeInterior = 0;
            pThread->PushGCFrameRegistration(&gc);
        }

        // "FinalizeFinalizableObjects" runs in preemptive mode.
        RhpPInvoke(pFrame);
        FinalizeFinalizableObjects();
        RhpPInvokeReturn(pFrame);

        if (obj != nullptr)
        {
            pThread->PopGCFrameRegistration(&gc);
        }
    }
#endif // TARGET_LLVM && !FEATURE_LLVM_MANAGED_THREADS

    if (obj == nullptr)
    {
#ifdef LLVM_NATIVE_FRAMES
        RhExceptionHandling_FailedAllocation(pEEType, false);
#else
        RhExceptionHandling_FailedAllocation(pShadowStack, pEEType, /* isOverflow */ false);
#endif
    }

    return obj;
}

static void ThrowOverflowException(void* pShadowStack, MethodTable* pEEType)
{
#ifdef LLVM_NATIVE_FRAMES
    RhExceptionHandling_FailedAllocation(pEEType, true);
#else
    RhExceptionHandling_FailedAllocation(pShadowStack, pEEType, /* isOverflow */ true);
#endif
}

struct gc_alloc_context
{
    uint8_t* alloc_ptr;
    uint8_t* alloc_limit;
};

// Keep the allocation flags in sync with gc.h.
#define GC_ALLOC_FINALIZE    0x1
#define GC_ALLOC_ALIGN8_BIAS 0x4
#define GC_ALLOC_ALIGN8      0x8

//
// Allocations
//
// NAOT-LLVM: Account for the omitted preheader in the managed heap.
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
#include "../../../gc/embedded/compactheaders.h"
#endif

#ifdef FEATURE_LLVM_OUTLINE_NEWFAST
FCIMPL1(NOINLINE Object*, RhpNewFast, MethodTable* pEEType)
#else
FCIMPL1(Object*, RhpNewFast, MethodTable* pEEType)
#endif
{
    ASSERT(!pEEType->HasFinalizer());

    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();
    size_t size = pEEType->GetBaseSize();
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
    size -= CompactHeaderSaving(pEEType);
#endif

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    ASSERT(alloc_ptr <= acontext->alloc_limit);
    if ((size_t)(acontext->alloc_limit - alloc_ptr) >= size)
    {
        acontext->alloc_ptr = alloc_ptr + size;
        Object* pObject = (Object*)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(ALLOCATION_TRANSITION, pEEType, 0, 0, ALLOCATION_CALLER);
}
FCIMPLEND

FCIMPL1(Object*, RhpNewFinalizable, MethodTable* pEEType)
{
    ASSERT(pEEType->HasFinalizer());
    return AllocateObject(ALLOCATION_TRANSITION, pEEType, GC_ALLOC_FINALIZE, 0, ALLOCATION_CALLER);
}
FCIMPLEND

static Array* NewArray(void* pShadowStack, MethodTable* pArrayEEType, intptr_t numElements, void* caller)
{
    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    if ((numElements < 0) || (numElements > INT32_MAX))
    {
        ThrowOverflowException(pShadowStack, pArrayEEType);
        return nullptr;
    }

#ifndef HOST_64BIT
    // if the element count is <= 0x10000, no overflow is possible because the component size is
    // <= 0xffff, and thus the product is <= 0xffff0000, and the base size is only ~12 bytes
    if (numElements > 0x10000)
    {
        // Overflow here should result in an OOM. Let the slow path take care of it.
        return (Array*)AllocateObject(pShadowStack, pArrayEEType, 0, numElements, caller);
    }
#endif // !HOST_64BIT

    size_t size = (size_t)pArrayEEType->GetBaseSize() + ((size_t)numElements * (size_t)pArrayEEType->RawGetComponentSize());
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
    size -= CompactHeaderSaving(pArrayEEType);
#endif
    size = ALIGN_UP(size, sizeof(uintptr_t));

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    ASSERT(alloc_ptr <= acontext->alloc_limit);
    if ((size_t)(acontext->alloc_limit - alloc_ptr) >= size)
    {
        acontext->alloc_ptr = alloc_ptr + size;
        Array* pObject = (Array *)alloc_ptr;
        pObject->SetMethodTable(pArrayEEType);
        pObject->SetNumComponents((uint32_t)numElements);
        return pObject;
    }

    return (Array*)AllocateObject(pShadowStack, pArrayEEType, 0, numElements, caller);
}

FCIMPL2(Array*, RhpNewArrayFast, MethodTable* pArrayEEType, intptr_t numElements)
{
    return NewArray(ALLOCATION_TRANSITION, pArrayEEType, numElements, ALLOCATION_CALLER);
}
FCIMPLEND

FCIMPL2(Array*, RhpNewPtrArrayFast, MethodTable* pArrayEEType, intptr_t numElements)
{
    // RhpNewArrayFast reads the component size from the array type.
    return NewArray(ALLOCATION_TRANSITION, pArrayEEType, numElements, ALLOCATION_CALLER);
}
FCIMPLEND

FCIMPL2(String*, RhNewString, MethodTable* pArrayEEType, intptr_t numElements)
{
    // The string base size includes space for the terminating character.
    return (String*)NewArray(ALLOCATION_TRANSITION, pArrayEEType, numElements, ALLOCATION_CALLER);
}
FCIMPLEND

#if defined(FEATURE_64BIT_ALIGNMENT)
GPTR_DECL(MethodTable, g_pFreeObjectEEType);

FCIMPL1(Object*, RhpNewFinalizableAlign8, MethodTable* pEEType)
{
    return AllocateObject(pShadowStack, pEEType, GC_ALLOC_FINALIZE | GC_ALLOC_ALIGN8, 0);
}
FCIMPLEND

FCIMPL1(Object*, RhpNewFastAlign8, MethodTable* pEEType)
{
    ASSERT(!pEEType->HasFinalizer());

    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    size_t size = pEEType->GetBaseSize();
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
    size -= CompactHeaderSaving(pEEType);
#endif
    size = ALIGN_UP(size, sizeof(uintptr_t));

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresPadding = ((uint32_t)alloc_ptr) & 7;
    size_t paddedSize = size;
    if (requiresPadding)
    {
        paddedSize += 12;
    }

    ASSERT(alloc_ptr <= acontext->alloc_limit);
    if ((size_t)(acontext->alloc_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresPadding)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
            // A 12-byte alignment filler has four bytes beyond the length.
            ((Array*)dummy)->SetNumComponents(4);
#endif
            alloc_ptr += 12;
        }
        Object* pObject = (Object*)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(pShadowStack, pEEType, GC_ALLOC_ALIGN8, 0);
}
FCIMPLEND

FCIMPL1(Object*, RhpNewFastMisalign, MethodTable* pEEType)
{
    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    size_t size = pEEType->GetBaseSize();
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
    size -= CompactHeaderSaving(pEEType);
#endif

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresPadding = (((uint32_t)alloc_ptr) & 7) != 4;
    size_t paddedSize = size;
    if (requiresPadding)
    {
        paddedSize += 12;
    }

    ASSERT(alloc_ptr <= acontext->alloc_limit);
    if ((size_t)(acontext->alloc_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresPadding)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
            // A 12-byte alignment filler has four bytes beyond the length.
            ((Array*)dummy)->SetNumComponents(4);
#endif
            alloc_ptr += 12;
        }
        Object* pObject = (Object *)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(pShadowStack, pEEType, GC_ALLOC_ALIGN8 | GC_ALLOC_ALIGN8_BIAS, 0);
}
FCIMPLEND

FCIMPL2(Array*, RhpNewArrayFastAlign8, MethodTable* pArrayEEType, intptr_t numElements)
{
    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    if ((numElements < 0) || (numElements > INT32_MAX))
    {
        ThrowOverflowException(pShadowStack, pArrayEEType);
        return nullptr;
    }

    // if the element count is <= 0x10000, no overflow is possible because the component size is
    // <= 0xffff, and thus the product is <= 0xffff0000, and the base size is only ~12 bytes
    if (numElements > 0x10000)
    {
        // Overflow here should result in an OOM. Let the slow path take care of it.
        return (Array*)AllocateObject(pShadowStack, pArrayEEType, GC_ALLOC_ALIGN8, numElements);
    }

    uint32_t baseSize = pArrayEEType->GetBaseSize();
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
    baseSize -= CompactHeaderSaving(pArrayEEType);
#endif
    size_t size = (size_t)baseSize + ((size_t)numElements * (size_t)pArrayEEType->RawGetComponentSize());
    size = ALIGN_UP(size, sizeof(uintptr_t));

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresAlignObject = ((uint32_t)alloc_ptr) & 7;
    size_t paddedSize = size;
    if (requiresAlignObject)
    {
        paddedSize += 12;
    }

    ASSERT(alloc_ptr <= acontext->alloc_limit);
    if ((size_t)(acontext->alloc_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresAlignObject)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
#ifdef FEATURE_COMPACT_OBJECT_HEADERS
            // A 12-byte alignment filler has four bytes beyond the length.
            ((Array*)dummy)->SetNumComponents(4);
#endif
            alloc_ptr += 12;
        }
        Array* pObject = (Array*)alloc_ptr;
        pObject->SetMethodTable(pArrayEEType);
        pObject->SetNumComponents((uint32_t)numElements);
        return pObject;
    }

    return (Array*)AllocateObject(pShadowStack, pArrayEEType, GC_ALLOC_ALIGN8, numElements);
}
FCIMPLEND
#endif // FEATURE_64BIT_ALIGNMENT
