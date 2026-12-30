// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include <cstdio>

// Only these FCALL bodies run behind the Win64 register-save entries.
#ifdef LLVM_REGISTER_ROOTS
#define RhpGcStressOnce LgcrBody_RhpGcStressOnce
#define RhpGcStressFrame LgcrBody_RhpGcStressFrame
#endif

#include "common.h"
#include "gcenv.h"
#include "gcenv.ee.h"
#include "gcheaputilities.h"
#include "gchandleutilities.h"

#include "thread.h"
#include "RegisterRoots.h"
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

#ifdef LLVM_NATIVE_FRAMES
// Capture the return slot in the entry itself. The common path need not be
// inlined and cannot mistake its own return address for a managed PC.
static void* StressAt(void* obj, uint8_t* pFlag, void* caller, uintptr_t* token)
#else
FCIMPL2(void*, RhpGcStressOnce, void* obj, uint8_t* pFlag)
#endif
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
#ifdef LLVM_NATIVE_FRAMES
        auto saved = pThread->GetLlvmAnchor();
        auto* transition = pThread->GetCurrentTransitionFrame_Llvm();
#endif
        if (isCooperative)
        {
#ifdef LLVM_NATIVE_FRAMES
            void* pShadowStack = static_cast<uintptr_t*>(caller) + 1;
            pThread->PublishLlvmStressAnchor(pShadowStack, caller, LlvmGcAnchor::Stress, token);
#elif defined(LLVM_WIN64_GC_ANCHORS)
            pThread->PublishLlvmAnchor(pShadowStack, _AddressOfReturnAddress(), LlvmGcAnchor::Stress);
#endif
            pThread->SetDeferredTransitionFrame((PInvokeTransitionFrame*)pShadowStack);
        }
        else // We can be called in preemptive mode - on an exit from a PInvoke.
        {
            ASSERT(!hasObjRefs);
            pThread->DeferTransitionFrame();
            pThread->DisablePreemptiveMode();
#ifdef LLVM_NATIVE_FRAMES
            // A stress call inserted between the native call and its
            // P/Invoke epilogue owns a different PC and live set. Publish
            // it only while cooperative, then restore the native snapshot.
            auto* top = static_cast<uintptr_t*>(caller) + 1;
            pThread->PublishLlvmStressAnchor(top, caller, LlvmGcAnchor::Stress, token);
            pThread->SetDeferredTransitionFrame(reinterpret_cast<PInvokeTransitionFrame*>(top));
#endif
        }
        GCHeapUtilities::GetGCHeap()->GarbageCollect();
#ifdef LLVM_WIN64_GC_ANCHORS
        if (isCooperative)
            pThread->ClearLlvmAnchor();
#endif
        if (!isCooperative)
        {
#ifdef LLVM_NATIVE_FRAMES
            pThread->SetDeferredTransitionFrame(transition);
            pThread->RestoreLlvmAnchor(saved);
#endif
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
#ifdef LLVM_NATIVE_FRAMES
FCIMPL2(void*, RhpGcStressOnce, void* obj, uint8_t* pFlag)
{
    // A tail jump would remove the PE unwind entry used by the verifier.
    void* volatile result = StressAt(obj, pFlag, LLVM_ENTRY_RETURN_SLOT(), nullptr);
    return result;
}
FCIMPLEND

FCIMPL4(void*, RhpGcStressFrame, void* obj, uint8_t* pFlag, uintptr_t* token, void* expected)
{
    // expected is a relocation emitted by the compiler, never a stack value.
    // A missing/uninitialized layout must take the original safe path.
    void* volatile result = StressAt(obj, pFlag, LLVM_ENTRY_RETURN_SLOT(),
                                     token && *token == uintptr_t(expected) ? token : nullptr);
    return result;
}
#endif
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
