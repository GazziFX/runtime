// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include <stdlib.h>

#include "common.h"
#include "daccess.h"
#include "CommonTypes.h"
#include "CommonMacros.h"
#include "CommonMacros.inl"
#include "Pal.h"
#include "thread.h"
#include "threadstore.h"
#include "thread.inl"
#include "threadstore.inl"

#include "VirtualUnwind.h"

#if defined(HOST_X86) && defined(_MSC_VER)
// The interop thunk helpers in i386/InteropThunksHelpers.asm are fastcall without arguments. Managed code calls
// them as runtime imports with the C convention; only the decorated names differ.
#pragma comment(linker, "/alternatename:_RhGetCommonStubAddress=@RhGetCommonStubAddress@0")
#pragma comment(linker, "/alternatename:_RhGetCurrentThunkContext=@RhGetCurrentThunkContext@0")

// Its include file also declares helpers of the RyuJIT runtime that the thunk helpers never call. Their names
// differ in the LLVM model, so resolve them to a failure instead.
extern "C" void __cdecl RhpLlvmUnusedAsmHelper()
{
    RhFailFast();
}
#pragma comment(linker, "/alternatename:@DivInt64Internal_FCall@16=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:@RhDebugBreak@0=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:@RhHandleGet@4=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:@RhpGcSafeZeroMemory@8=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:RhExceptionHandling_FailedAllocation=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:RhRethrow=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:RhThrowEx=_RhpLlvmUnusedAsmHelper")
#pragma comment(linker, "/alternatename:RhThrowHwEx=_RhpLlvmUnusedAsmHelper")
#endif

#ifdef LLVM_NATIVE_FRAMES
#include "FrameLayout.inl"
extern "C" { uint8_t RhpLlvmNativeFramesV4 = 4; }
#pragma detect_mismatch("NativeAotLeafABI", "v4")

// EH and tracing only. No mutable head, frame link, or GC roots. The marker
// lives next to the unwind token in this function's native alloca. A record
// names its own address and the actual Win64 return slot of this activation.
// Validate the token against the image before exposing it to managed EH.
uintptr_t* LlvmFindNativeFrame(Thread* thread, uintptr_t* start, uintptr_t* method)
{
    void *low, *high;
    thread->GetStackBounds(&low, &high);
    auto* end = static_cast<uintptr_t*>(high);
    if (uintptr_t(start) < uintptr_t(low) || start >= end || (uintptr_t(start) & 7))
        return nullptr;
    auto* runtime = GetRuntimeInstance();
    if (!runtime)
        return nullptr;
    for (auto* p = start; end - p >= 4; ++p)
    {
        if (p[3] != uintptr_t(&RhpLlvmNativeFramesV4) || p[1] != uintptr_t(p) ||
            (p[2] & 15) != 8 || p[2] < uintptr_t(p + 4) || p[2] >= uintptr_t(high) || !*p)
            continue;
        if (*p < AbsoluteFrameSizeLimit)
        {
            if (*p > size_t(p - start) + 1)
                continue;
            *method = 0;
            return p;
        }
        for (auto* e = runtime->GetTypeManagerList().GetHead(); e; e = e->m_pNext)
        {
            UnwindSections sections;
            sections.Init(e->m_pTypeManager);
            size_t slots;
            const uint8_t* map;
            *method = 0;
            if (ReadFrame(*p, sections.Available(*p), slots, map, *method) && slots <= size_t(p - start) + 1)
                return p;
        }
    }
    return nullptr;
}

FCIMPL0(NOINLINE void*, RhpGetLastPreciseVirtualUnwindFrame)
{
    uintptr_t method;
    return LlvmFindNativeFrame(ThreadStore::RawGetCurrentThread(),
        reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress()) + 1, &method);
}
FCIMPLEND

FCIMPL1(void*, RhpLlvmNextNativeFrame, uintptr_t* current)
{
    uintptr_t method;
    return LlvmFindNativeFrame(ThreadStore::RawGetCurrentThread(),
        reinterpret_cast<uintptr_t*>(current[2]) + 1, &method);
}
FCIMPLEND

// The reverse stub owns its transition in its Win64 activation. This works
// before thread attachment and preserves the previous transition on reentry.
FCIMPL_NO_SS(void, RhpLlvmEnterNativeFrame, ReversePInvokeFrame* frame)
{
    auto* thread = ThreadStore::RawGetCurrentThread();
    if (thread->IsDoNotTriggerGcSet())
    {
        frame->m_savedPInvokeTransitionFrame = thread->GetCurrentTransitionFrame_Llvm();
        return;
    }
    if (!thread->GetCurrentTransitionFrame_Llvm() || !thread->InlineTryFastReversePInvoke(frame))
        thread->ReversePInvokeAttachOrTrapThread(frame);
    thread->ClearLlvmAnchor();
}
FCIMPLEND

// A nested native callback can collect while the outer P/Invoke's return
// slot holds an unrelated native PC. Preserve the published snapshot in
// storage owned by this reverse stub, including its validated frame token.
FCIMPL_NO_SS(void, RhpLlvmEnterPreciseFrame, ReversePInvokeFrame* frame)
{
    auto* thread = ThreadStore::RawGetCurrentThread();
    reinterpret_cast<LlvmGcAnchor*>(frame)[-1] = thread->GetLlvmAnchor();
    RhpLlvmEnterNativeFrame(frame);
}
FCIMPLEND

FCIMPL_NO_SS(void, RhpLlvmLeavePreciseFrame, ReversePInvokeFrame* frame)
{
    auto* thread = ThreadStore::RawGetCurrentThread();
    thread->RestoreLlvmAnchor(reinterpret_cast<LlvmGcAnchor*>(frame)[-1]);
    thread->InlineReversePInvokeReturn(frame);
}
FCIMPLEND
#else
void* Thread::GetShadowStackBottom()
{
    ASSERT(m_pShadowStackBottom != nullptr);
    return m_pShadowStackBottom;
}

void* Thread::GetShadowStackTop(PInvokeTransitionFrame* pTransitionFrame)
{
    void* pShadowStack;
    if (pTransitionFrame == TOP_OF_STACK_MARKER) // TODO-LLVM: remove this check by replacing TOP_OF_STACK_MARKER with m_pShadowStackBottom.
    {
        pShadowStack = GetShadowStackBottom();
    }
    else
    {
        pShadowStack = pTransitionFrame;
    }
    ASSERT(pShadowStack != nullptr);
    return pShadowStack;
}

FORCEINLINE static void* GetAlignedShadowStackTop(Thread* pThread, PInvokeTransitionFrame* pTransitionFrame, size_t alignment)
{
    void* pShadowStack = pThread->GetShadowStackTop(pTransitionFrame);

    // Note how this aligning means that the transition frame on exit (saved back into current Thread) may differ
    // from its value on entry. This is ok since that value will only grow in a bounded manner, such that calling
    // an RPI method in a loop will never lead to runaway shadow stack usage.
    if (alignment != 0)
    {
        ASSERT(alignment == 8);
        ZeroMemory(pShadowStack, 4);
        pShadowStack = ALIGN_UP(pShadowStack, alignment);
    }
    return pShadowStack;
}

FORCEINLINE static ReversePInvokeFrame* GetReversePInvokeFrame(void* pShadowStack)
{
    return (ReversePInvokeFrame*)pShadowStack;
}

FORCEINLINE static SparseVirtualUnwindFrame* GetSparseVirtualUnwindFrame(ReversePInvokeFrame* pFrame)
{
    return (SparseVirtualUnwindFrame*)(pFrame + 1);
}

FORCEINLINE void* Thread::InlineTryFastReversePInvoke_Wasm(size_t alignment)
{
    PInvokeTransitionFrame* pTransitionFrame = m_pTransitionFrame;
    if (pTransitionFrame == nullptr)
        return nullptr; // Uninitialized thread or illegal transition. Use the slow path.

    ASSERT(!IsCurrentThreadInCooperativeMode());
    void* pShadowStack = GetAlignedShadowStackTop(this, pTransitionFrame, alignment);
    ReversePInvokeFrame* pFrame = GetReversePInvokeFrame(pShadowStack);
    if (!InlineTryFastReversePInvoke(pFrame))
        return nullptr; // Need to suspend the thread.

#ifdef LLVM_WIN64_GC_ANCHORS
    // Drop the outer native anchor only after the trap check succeeded.
    // On return to native code without a fresh anchor, pin conservatively.
    ClearLlvmAnchor();
#endif
    return pShadowStack;
}

NOINLINE void* Thread::ReversePInvokeAttachOrTrapThread_Wasm(size_t alignment)
{
    // This check is necessary to support GC callouts, see "InlineTryFastReversePInvoke".
    // We move it to the slow path since GC callouts should be very rare on WASM.
    if (IsDoNotTriggerGcSet())
    {
        // We expect this scenario only when EE is stopped.
        ASSERT(ThreadStore::IsTrapThreadsRequested());
        // NAOT-LLVM: the exit helper restores the saved transition frame unconditionally, so it must hold the actual current
        // one (the thread stays in cooperative mode), not stale shadow stack data. The deferred frame only locates the storage.
        void* pShadowStack = GetAlignedShadowStackTop(this, GetTransitionFrame(), alignment); // The suspender transition frame.
        GetReversePInvokeFrame(pShadowStack)->m_savedPInvokeTransitionFrame = m_pTransitionFrame;
        return pShadowStack;
    }

    // The shadow stack at this point may not have been allocated yet, so we need to use a local RPI frame.
    ReversePInvokeFrame localFrame;
    ReversePInvokeAttachOrTrapThread(&localFrame);
#ifdef LLVM_WIN64_GC_ANCHORS
    ClearLlvmAnchor();
#endif

    void* pShadowStack = GetAlignedShadowStackTop(this, localFrame.m_savedPInvokeTransitionFrame, alignment);
    *GetReversePInvokeFrame(pShadowStack) = localFrame;
    return pShadowStack;
}

FCIMPL_NO_SS(void*, RhpReversePInvoke, size_t alignment)
{
    Thread* pThread = ThreadStore::RawGetCurrentThread();
    void* pShadowStack = pThread->InlineTryFastReversePInvoke_Wasm(alignment);
    if (pShadowStack == nullptr)
        pShadowStack = pThread->ReversePInvokeAttachOrTrapThread_Wasm(alignment);

    return pShadowStack;
}
FCIMPLEND

FCIMPL_NO_SS(void*, RhpReversePInvokeAndPushSparseVirtualUnwindFrame, size_t alignment, void* pUnwindTable, size_t unwindIndex)
{
    Thread* pThread = ThreadStore::RawGetCurrentThread();
    void* pShadowStack = pThread->InlineTryFastReversePInvoke_Wasm(alignment);
    if (pShadowStack == nullptr)
        pShadowStack = pThread->ReversePInvokeAttachOrTrapThread_Wasm(alignment);

    SparseVirtualUnwindFrame* pSparseVirtualUnwindFrame = GetSparseVirtualUnwindFrame(GetReversePInvokeFrame(pShadowStack));
    InlinePushSparseVirtualUnwindFrame(pSparseVirtualUnwindFrame, pUnwindTable, unwindIndex);
    return pShadowStack;
}
FCIMPLEND

#endif
FCIMPL_NO_SS(void, RhpReversePInvokeReturn, ReversePInvokeFrame* pFrame)
{
    ThreadStore::RawGetCurrentThread()->InlineReversePInvokeReturn(pFrame);
}
FCIMPLEND

#ifndef LLVM_NATIVE_FRAMES
FCIMPL_NO_SS(void, RhpReversePInvokeReturnAndPopSparseVirtualUnwindFrame, ReversePInvokeFrame* pFrame)
{
    InlinePopSparseVirtualUnwindFrame(GetSparseVirtualUnwindFrame(pFrame));
    ThreadStore::RawGetCurrentThread()->InlineReversePInvokeReturn(pFrame);
}
FCIMPLEND

#endif
FCIMPL0(void, RhpPInvoke)
{
#ifdef LLVM_NATIVE_FRAMES
    void* pShadowStack = reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress()) + 1;
#endif
    PInvokeTransitionFrame* pFrame = (PInvokeTransitionFrame*)pShadowStack;
    auto* thread = ThreadStore::RawGetCurrentThread();
#ifdef LLVM_WIN64_GC_ANCHORS
    thread->PublishLlvmAnchor(pShadowStack, _AddressOfReturnAddress(), LlvmGcAnchor::Native);
#endif
    thread->InlinePInvoke(pFrame);
}
FCIMPLEND

#ifdef LLVM_NATIVE_FRAMES
// The return slot from this helper is reused by the native call. Publish
// the PC and the managed frame's marker before enabling preemption.
FCIMPL2(void, RhpPInvokeFrame, uintptr_t* token, void* expected)
{
    auto* slot = static_cast<uintptr_t*>(_AddressOfReturnAddress());
    auto* thread = ThreadStore::RawGetCurrentThread();
    thread->PublishLlvmStressAnchor(slot + 1, slot, LlvmGcAnchor::Native,
                                   token && *token == uintptr_t(expected) ? token : nullptr);
    thread->InlinePInvoke(reinterpret_cast<PInvokeTransitionFrame*>(slot + 1));
}
FCIMPLEND
#endif

FCIMPL0(void, RhpPInvokeReturn)
{
#ifdef LLVM_NATIVE_FRAMES
    void* pShadowStack = reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress()) + 1;
#endif
    // WASM TLS is cheap:
    // 1. Without threading, it is free.
    // 2. With threading, it costs a single additional load (of the TLS base global).
    // So not caching the current thread in the PI frame doesn't cost us anything.
    PInvokeTransitionFrame* pFrame = (PInvokeTransitionFrame*)pShadowStack;
    auto* thread = ThreadStore::RawGetCurrentThread();
    thread->InlinePInvokeReturn(pFrame);
#ifdef LLVM_WIN64_GC_ANCHORS
    thread->ClearLlvmAnchor();
#endif
}
FCIMPLEND

#ifndef LLVM_NATIVE_FRAMES
FCIMPL0(void*, RhpGetCurrentThreadShadowStackBottom)
{
    return ThreadStore::RawGetCurrentThread()->GetShadowStackBottom();
}
FCIMPLEND
#endif
