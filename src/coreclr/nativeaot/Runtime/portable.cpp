// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
// Only these FCALL bodies run behind the Win64 register-save entries.
#ifdef LLVM_REGISTER_ROOTS
#define RhpGcPoll LgcrBody_RhpGcPoll
#define RhpGcPollFrame LgcrBody_RhpGcPollFrame
#endif

#include "common.h"

#include "CommonTypes.h"
#include "CommonMacros.h"
#include "daccess.h"
#include "PalLimitedContext.h"
#include "CommonMacros.inl"
#include "volatile.h"
#include "Pal.h"
#include "rhassert.h"

#include "slist.h"
#include "shash.h"
#include "holder.h"
#include "rhbinder.h"
#include "Crst.h"
#include "RuntimeInstance.h"
#include "event.h"
#include "regdisplay.h"
#include "StackFrameIterator.h"
#include "thread.h"
#include "Llvm/RegisterRoots.h"
#include "threadstore.h"
#include "threadstore.inl"
#include "thread.inl"

#include "MethodTable.h"
#include "TypeManager.h"
#include "MethodTable.inl"
#include "ObjectLayout.h"

#include "GCMemoryHelpers.inl"

#if defined(FEATURE_PORTABLE_HELPERS) && !defined(TARGET_LLVM)
EXTERN_C void* RhpGcAlloc(MethodTable *pEEType, uint32_t uFlags, intptr_t numElements, void * pTransitionFrame);

static Object* AllocateObject(MethodTable* pEEType, uint32_t uFlags, intptr_t numElements)
{
    Object* pObject = (Object*)RhpGcAlloc(pEEType, uFlags, numElements, nullptr);
    if (pObject == nullptr)
    {
        ASSERT_UNCONDITIONALLY("NYI");  // TODO: Throw OOM
    }

    return pObject;
}

struct gc_alloc_context
{
    uint8_t* alloc_ptr;
    uint8_t* alloc_limit;
};

//
// Allocations
//
FCIMPL1(Object *, RhpNewFast, MethodTable* pEEType)
{
    ASSERT(!pEEType->HasFinalizer());

    Thread * pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context * acontext = pCurThread->GetAllocContext();
    size_t size = pEEType->GetBaseSize();

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    uint8_t* combined_limit = pCurThread->GetEEAllocContext()->GetCombinedLimit();
    ASSERT(alloc_ptr <= combined_limit);
    if ((size_t)(combined_limit - alloc_ptr) >= size)
    {
        acontext->alloc_ptr = alloc_ptr + size;
        Object* pObject = (Object *)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(pEEType, 0, 0);
}
FCIMPLEND

#define GC_ALLOC_FINALIZE    0x1 // TODO: Defined in gc.h
#define GC_ALLOC_ALIGN8_BIAS 0x4 // TODO: Defined in gc.h
#define GC_ALLOC_ALIGN8      0x8 // TODO: Defined in gc.h

FCIMPL1(Object *, RhpNewFinalizable, MethodTable* pEEType)
{
    ASSERT(pEEType->HasFinalizer());
    return AllocateObject(pEEType, GC_ALLOC_FINALIZE, 0);
}
FCIMPLEND

FCIMPL2(Array *, RhpNewArrayFast, MethodTable * pArrayEEType, intptr_t numElements)
{
    Thread * pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context * acontext = pCurThread->GetAllocContext();

    if (numElements < 0)
    {
        ASSERT_UNCONDITIONALLY("NYI");  // TODO: Throw overflow
    }

#ifndef HOST_64BIT
    // if the element count is <= 0x10000, no overflow is possible because the component size is
    // <= 0xffff, and thus the product is <= 0xffff0000, and the base size is only ~12 bytes
    if (numElements > 0x10000)
    {
        // Overflow here should result in an OOM. Let the slow path take care of it.
        return (Array*)AllocateObject(pArrayEEType, 0, numElements);
    }
#endif // !HOST_64BIT

    size_t size = (size_t)pArrayEEType->GetBaseSize() + ((size_t)numElements * (size_t)pArrayEEType->RawGetComponentSize());
    size = ALIGN_UP(size, sizeof(uintptr_t));

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    uint8_t* combined_limit = pCurThread->GetEEAllocContext()->GetCombinedLimit();
    ASSERT(alloc_ptr <= combined_limit);
    if ((size_t)(combined_limit - alloc_ptr) >= size)
    {
        acontext->alloc_ptr = alloc_ptr + size;
        Array* pObject = (Array*)alloc_ptr;
        pObject->SetMethodTable(pArrayEEType);
        pObject->SetNumComponents((uint32_t)numElements);
        return pObject;
    }

    return (Array*)AllocateObject(pArrayEEType, 0, numElements);
}
FCIMPLEND

FCIMPL2(String *, RhNewString, MethodTable * pArrayEEType, intptr_t numElements)
{
    // TODO: Implement. We tail call to RhpNewArrayFast for now since there's a bunch of TODOs in the places
    // that matter anyway.
    return (String*)RhpNewArrayFast(pArrayEEType, numElements);
}
FCIMPLEND

#if defined(FEATURE_64BIT_ALIGNMENT)
GPTR_DECL(MethodTable, g_pFreeObjectEEType);

FCIMPL1(Object *, RhpNewFinalizableAlign8, MethodTable* pEEType)
{
    return AllocateObject(pEEType, GC_ALLOC_FINALIZE | GC_ALLOC_ALIGN8, 0);
}
FCIMPLEND

#ifndef HOST_64BIT
FCIMPL1(Object*, RhpNewFastAlign8, MethodTable* pEEType)
{
    ASSERT(!pEEType->HasFinalizer());

    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    size_t size = pEEType->GetBaseSize();
    size = (size + (sizeof(uintptr_t) - 1)) & ~(sizeof(uintptr_t) - 1);

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresPadding = ((uint32_t)alloc_ptr) & 7;
    size_t paddedSize = size;
    if (requiresPadding)
    {
        paddedSize += 12;
    }

    uint8_t* combined_limit = pCurThread->GetEEAllocContext()->GetCombinedLimit();
    ASSERT(alloc_ptr <= combined_limit);
    if ((size_t)(combined_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresPadding)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
            alloc_ptr += 12;
        }
        Object* pObject = (Object *)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(pEEType, GC_ALLOC_ALIGN8, 0);
}
FCIMPLEND

FCIMPL1(Object*, RhpNewFastMisalign, MethodTable* pEEType)
{
    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    size_t size = pEEType->GetBaseSize();

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresPadding = (((uint32_t)alloc_ptr) & 7) != 4;
    size_t paddedSize = size;
    if (requiresPadding)
    {
        paddedSize += 12;
    }

    uint8_t* combined_limit = pCurThread->GetEEAllocContext()->GetCombinedLimit();
    ASSERT(alloc_ptr <= combined_limit);
    if ((size_t)(combined_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresPadding)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
            alloc_ptr += 12;
        }
        Object* pObject = (Object *)alloc_ptr;
        pObject->SetMethodTable(pEEType);
        return pObject;
    }

    return AllocateObject(pEEType, GC_ALLOC_ALIGN8 | GC_ALLOC_ALIGN8_BIAS, 0);
}
FCIMPLEND

FCIMPL2(Array*, RhpNewArrayFastAlign8, MethodTable* pArrayEEType, intptr_t numElements)
{
    Thread* pCurThread = ThreadStore::GetCurrentThread();
    gc_alloc_context* acontext = pCurThread->GetAllocContext();

    if (numElements < 0)
    {
        ASSERT_UNCONDITIONALLY("NYI");  // TODO: Throw overflow
    }

    // if the element count is <= 0x10000, no overflow is possible because the component size is
    // <= 0xffff, and thus the product is <= 0xffff0000, and the base size is only ~12 bytes
    if (numElements > 0x10000)
    {
        // Overflow here should result in an OOM. Let the slow path take care of it.
        return (Array*)AllocateObject(pArrayEEType, GC_ALLOC_ALIGN8, numElements);
    }

    uint32_t baseSize = pArrayEEType->GetBaseSize();
    size_t size = (size_t)baseSize + ((size_t)numElements * (size_t)pArrayEEType->RawGetComponentSize());
    size = ALIGN_UP(size, sizeof(uintptr_t));

    uint8_t* alloc_ptr = acontext->alloc_ptr;
    int requiresAlignObject = ((uint32_t)alloc_ptr) & 7;
    size_t paddedSize = size;
    if (requiresAlignObject)
    {
        paddedSize += 12;
    }

    uint8_t* combined_limit = pCurThread->GetEEAllocContext()->GetCombinedLimit();
    ASSERT(alloc_ptr <= combined_limit);
    if ((size_t)(combined_limit - alloc_ptr) >= paddedSize)
    {
        acontext->alloc_ptr = alloc_ptr + paddedSize;
        if (requiresAlignObject)
        {
            Object* dummy = (Object*)alloc_ptr;
            dummy->SetMethodTable(g_pFreeObjectEEType);
            alloc_ptr += 12;
        }
        Array* pObject = (Array*)alloc_ptr;
        pObject->SetMethodTable(pArrayEEType);
        pObject->SetNumComponents((uint32_t)numElements);
        return pObject;
    }

    return (Array*)AllocateObject(pArrayEEType, GC_ALLOC_ALIGN8, numElements);
}
FCIMPLEND
#endif // !HOST_64BIT
#endif // FEATURE_64BIT_ALIGNMENT

// @TODO Implement UniversalTransitionTailCall
EXTERN_C void * ReturnFromUniversalTransitionTailCall;
void * ReturnFromUniversalTransitionTailCall;

#endif // defined(FEATURE_PORTABLE_HELPERS) && !defined(TARGET_LLVM)

#if defined(FEATURE_PORTABLE_HELPERS)

#ifndef TARGET_LLVM
#if !defined (HOST_ARM64)
FCIMPL2(void, RhpAssignRef, Object ** dst, Object * ref)
{
    // @TODO: FEATURE_PORTABLE_HELPERS - Null check
    *dst = ref;
    InlineWriteBarrier(dst, ref);
}
FCIMPLEND

FCIMPL2_RAW(void, RhpCheckedAssignRef, Object ** dst, Object * ref)
{
    // @TODO: FEATURE_PORTABLE_HELPERS - Null check
    *dst = ref;
    InlineCheckedWriteBarrier(dst, ref);
}
FCIMPLEND
#endif
#endif // !TARGET_LLVM

FCIMPL3(Object *, RhpCheckedLockCmpXchg, Object ** location, Object * value, Object * comparand)
{
    Object * ret = (Object *)PalInterlockedCompareExchangePointer((void * volatile *)location, value, comparand);
    InlineCheckedWriteBarrier(location, value);
    return ret;
}
FCIMPLEND

FCIMPL2(Object *, RhpCheckedXchg, Object ** location, Object * value)
{
    // @TODO: FEATURE_PORTABLE_HELPERS - Null check
    Object * ret = (Object *)PalInterlockedExchangePointer((void * volatile *)location, value);
    InlineCheckedWriteBarrier(location, value);
    return ret;
}
FCIMPLEND

// TODO-LLVM: no delegate thunks, a writable GS cookie and position dependent images, since the embedded platforms
//   cannot map executable or protect pages; remove once ILC pregenerates delegate thunks. See issue #431.
#if defined(TARGET_HORIZON) && defined(TARGET_LLVM)
// NAOT-LLVM: fixed ARM11 entry points require no executable mappings.
#include "embedded/horizon/ThunkPool.h"
#elif !defined(TARGET_LLVM) || defined(TARGET_WASM) || defined(TARGET_EMBEDDED)
// NAOT-LLVM: Native targets use the platform allocator and common stub from ThunksMapping. The embedded platforms
// cannot map executable data pages, so their allocation fails, which makes the managed thunk pool unsupported.
EXTERN_C HRESULT QCALLTYPE ThunkBlocks_AllocateThunksMapping(void** ppThunksSection)
{
    return E_FAIL;
}

FCIMPL0(void *, RhpGetThunksBase)
{
    return NULL;
}
FCIMPLEND

FCIMPL0(int, RhpGetNumThunkBlocksPerMapping)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return 0;
}
FCIMPLEND

FCIMPL0(int, RhpGetNumThunksPerBlock)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return 0;
}
FCIMPLEND

FCIMPL0(int, RhpGetThunkSize)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return 0;
}
FCIMPLEND

FCIMPL1(void*, RhpGetThunkDataBlockAddress, void* pThunkStubAddress)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return NULL;
}
FCIMPLEND

FCIMPL1(void*, RhpGetThunkStubsBlockAddress, void* pThunkDataAddress)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return NULL;
}
FCIMPLEND

FCIMPL0(int, RhpGetThunkBlockSize)
{
    ASSERT_UNCONDITIONALLY("NYI");
    return 0;
}
FCIMPLEND

FCIMPL0(void *, RhGetCommonStubAddress)
{
    // WebAssembly thunks are compiled ahead of time and call their targets directly.
    return NULL;
}
FCIMPLEND

#endif

EXTERN_C void FASTCALL RhpGcPoll2(PInvokeTransitionFrame* pFrame);

#ifdef LLVM_NATIVE_FRAMES
FCIMPL2(NOINLINE void, RhpGcPollFrame, uintptr_t* token, void* expected)
{
    if (ThreadStore::IsTrapThreadsRequested())
    {
        auto* slot = LLVM_ENTRY_RETURN_SLOT();
        auto* thread = ThreadStore::RawGetCurrentThread();
        thread->PublishLlvmStressAnchor(slot + 1, slot, LlvmGcAnchor::Poll,
                                       token && *token == uintptr_t(expected) ? token : nullptr);
        RhpGcPoll2(reinterpret_cast<PInvokeTransitionFrame*>(slot + 1));
        thread->ClearLlvmAnchor();
    }
}
FCIMPLEND
#endif

#ifdef FEATURE_LLVM_OUTLINE_GCPOLL
FCIMPL0(NOINLINE void, RhpGcPoll)
#else
FCIMPL0(void, RhpGcPoll)
#endif
{
#ifdef FEATURE_LLVM_MANAGED_THREADS
    // NAOT-LLVM: threads cannot be hijacked, so the compiler inserts polls into loops. The shadow stack
    // top is the transition frame used by the GC.
#ifdef FEATURE_WASM_MANAGED_THREADS
    // NAOT-LLVM: a process-wide barrier waits for this thread to fence here.
    if ((RhpTrapThreads & (uint32_t)TrapThreadsFlags::ProcessWideBarrier) != 0)
    {
        ThreadStore::GetCurrentThread()->AcknowledgeProcessWideBarrier();
    }
#endif // FEATURE_WASM_MANAGED_THREADS
    if (ThreadStore::IsTrapThreadsRequested())
    {
#ifdef LLVM_WIN64_GC_ANCHORS
        auto* thread = ThreadStore::RawGetCurrentThread();
#ifdef LLVM_NATIVE_FRAMES
        void* pShadowStack = LLVM_ENTRY_RETURN_SLOT() + 1;
#endif
        thread->PublishLlvmAnchor(pShadowStack, LLVM_ENTRY_RETURN_SLOT(), LlvmGcAnchor::Poll);
#endif
        RhpGcPoll2((PInvokeTransitionFrame*)pShadowStack);
#ifdef LLVM_WIN64_GC_ANCHORS
        thread->ClearLlvmAnchor();
#endif
    }
#endif
}
FCIMPLEND

#ifdef TARGET_WASM
// Defined in PalUnix.cpp and read by "RhGetCurrentThunkContext".
extern PLATFORM_THREAD_LOCAL intptr_t tls_thunkData;

// Called by the ahead-of-time compiled thunks (see "LlvmThunkPoolNode" in the compiler) before they call their
// target. This is the equivalent of what "RhCommonStub" does on other targets.
EXTERN_C void RhpSetThunkContext(intptr_t context)
{
    tls_thunkData = context;
}
#endif // TARGET_WASM

#endif
