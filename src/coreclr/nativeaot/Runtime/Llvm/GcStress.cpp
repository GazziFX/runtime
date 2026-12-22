// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include <cstdio>

#include "common.h"
#include "gcenv.h"
#include "gcenv.ee.h"
#include "gcheaputilities.h"
#include "gchandleutilities.h"

#include "thread.h"
#include "threadstore.h"
#include "threadstore.inl"
#include "thread.inl"

#include "VirtualUnwind.h"

extern "C" thread_local void* RhpAsyncContinuation;

// Each safe point is stressed once. Threads can reach one safe point together, so the first of them to get
// here claims it; the others go on without a collection.
static bool TryClaimGcStressSite(uint8_t* pFlag)
{
#ifdef _MSC_VER
    // NAOT-LLVM: the Llvm runtime flavor for native targets is also built with MSVC on Windows.
    return _InterlockedCompareExchange8(reinterpret_cast<char*>(pFlag), 1, 0) == 0;
#else
    uint8_t unclaimed = 0;
    return __atomic_compare_exchange_n(pFlag, &unclaimed, 1, /* weak */ false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
#endif
}

static bool IsGcStressSiteClaimed(uint8_t* pFlag)
{
#ifdef _MSC_VER
    return *static_cast<volatile uint8_t*>(pFlag) != 0;
#else
    return __atomic_load_n(pFlag, __ATOMIC_RELAXED);
#endif
}

FCIMPL2(void*, RhpGcStressOnce, void* obj, uint8_t* pFlag)
{
    if (IsGcStressSiteClaimed(pFlag))
    {
        // This helper will only stress each safe point once.
        return obj;
    }

    // The GarbageCollect operation below may trash the last win32 error. We save the error here so that it can be
    // restored after the GC operation;
    int32_t lastErrorOnEntry = PalGetLastError();

    Thread* pThread = ThreadStore::GetCurrentThread();
    // A visit with stress suppressed leaves the site for a later one.
    if (!pThread->IsDoNotTriggerGcSet() && TryClaimGcStressSite(pFlag))
    {
        // GC-protect our exposed object, as well as the continuation of an async call that has just suspended:
        // it is still in its slot when the safe point after such a call is stressed, and the slot is not a root.
        void* objRefs[] = { obj, RhpAsyncContinuation };
        bool hasObjRefs = (objRefs[0] != nullptr) || (objRefs[1] != nullptr);
        GCFrameRegistration gc;
        if (hasObjRefs)
        {
            gc.m_pThread = pThread;
            gc.m_pObjRefs = objRefs;
            gc.m_numObjRefs = sizeof(objRefs) / sizeof(objRefs[0]);
            gc.m_MaybeInterior = 1;
            pThread->PushGCFrameRegistration(&gc);
        }

        bool isCooperative = pThread->IsCurrentThreadInCooperativeMode();
        if (isCooperative)
        {
#ifdef LLVM_NATIVE_FRAMES
            void* pShadowStack = reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress()) + 1;
#endif
#ifdef LLVM_WIN64_GC_ANCHORS
            pThread->PublishLlvmAnchor(pShadowStack, _AddressOfReturnAddress(), LlvmGcAnchor::Stress);
#endif
            pThread->SetDeferredTransitionFrame((PInvokeTransitionFrame*)pShadowStack);
        }
        else // We can be called in preemptive mode - on an exit from a PInvoke.
        {
            ASSERT(!hasObjRefs);
            pThread->DeferTransitionFrame();
            pThread->DisablePreemptiveMode();
        }
        GCHeapUtilities::GetGCHeap()->GarbageCollect();
#ifdef LLVM_WIN64_GC_ANCHORS
        if (isCooperative)
            pThread->ClearLlvmAnchor();
#endif
        if (!isCooperative)
        {
            pThread->EnablePreemptiveMode();
        }

        if (hasObjRefs)
        {
            pThread->PopGCFrameRegistration(&gc);
            obj = objRefs[0];
            RhpAsyncContinuation = objRefs[1];
        }
    }

    // Restore the saved error
    PalSetLastError(lastErrorOnEntry);
    return obj;
}
FCIMPLEND

FCIMPL_NO_SS(Object*, RhpCheckObj, Object* obj)
{
    if (obj != nullptr)
    {
        MethodTable* pMT = obj->GetMethodTable();
        if (!pMT->Validate())
        {
            printf("Corrupt object/pMT: [%p]/[%p]\n", obj, pMT);
            RhFailFast();
        }
    }

    return obj;
}
FCIMPLEND
