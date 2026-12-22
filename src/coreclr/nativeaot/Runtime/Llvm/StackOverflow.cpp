// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "daccess.h"
#include "CommonTypes.h"
#include "CommonMacros.h"
#include "CommonMacros.inl"
#include "Pal.h"
#include "rhassert.h"
#include "thread.h"

#ifndef LLVM_NATIVE_FRAMES
// Each thread has two stacks: the native (LLVM) stack, which grows down and holds native frames, the data of
// "localloc" and locals that are not GC references, and the shadow stack, which grows up and holds the GC
// references, so that the GC can scan it. Code generated for managed methods checks both against these limits
// and calls "RhpFailFastForStackOverflow" when one would overflow, see "emitShadowStackOverflowCheck" and
// "emitNativeStackOverflowCheck" in the LLVM JIT. On native targets, small shadow frames rely on the no-access
// region at the end of the shadow stack instead, see "isShadowFrameProbedByGuardPage". Code that runs before a
// thread is attached does not use the shadow stack, so the limits are always set when generated code reads them.
//
extern "C" thread_local void* RhpShadowStackLimit = nullptr;
extern "C" thread_local void* RhpNativeStackLimit = nullptr;

// Above the shadow stack limit: room for what is stored before a frame is checked, the transition frames of the
// reverse P/Invoke helpers and the alignment padding before them.
static const size_t SHADOW_STACK_GUARD_SIZE = 16 * 1024;

// Below the native stack limit: room for the native code that runs on top of a "localloc", such as the GC or
// the fail fast itself. The same as the minimum that "RuntimeHelpers.EnsureSufficientExecutionStack" keeps
// free on 32 bit targets.
static const size_t NATIVE_STACK_RESERVE_SIZE = 64 * 1024;

// What "RuntimeHelpers.EnsureSufficientExecutionStack" keeps free on the shadow stack.
static const size_t SUFFICIENT_SHADOW_STACK_SIZE = 64 * 1024;

#ifndef HOST_WASM
void InitializeLlvmExceptionStack();
void DestroyLlvmExceptionStack();

// A no-access region beyond the shadow stack. A method whose frame is small does not compare against the
// limit: it stores to the end of its frame (see "emitShadowStackOverflowCheck" in the JIT), which faults in
// this region once the frame no longer fits. The region is larger than the biggest frame that relies on it,
// and "IsStackFault" in "HardwareExceptions.cpp" reports a fault in it as a stack overflow.
#if defined(TARGET_EMBEDDED) && !defined(TARGET_SWITCH)
// The consoles compile managed code for a target without guard pages, which checks every frame against the limit
// (see "ShadowStackGuardPage" in the JIT), and most of them cannot protect a page of their flat memory window. The
// region would only take 64 KiB of the window per thread.
static const size_t SHADOW_STACK_PROBE_GUARD_SIZE = 0;
#else
static const size_t SHADOW_STACK_PROBE_GUARD_SIZE = 64 * 1024;
#endif

// Leave the no-access region beyond the space reserved for writes that may precede the
// JIT's overflow check. The stack of a thread created by native code need not be
// page sized, so round up before placing the guard region.
static size_t GetShadowStackMappingSize(size_t stackSize)
{
    size_t pageSize = OS_PAGE_SIZE;
    if (stackSize > SIZE_MAX - 2 * SHADOW_STACK_PROBE_GUARD_SIZE)
    {
        RhFailFast();
    }
    return ALIGN_UP(stackSize, pageSize) + SHADOW_STACK_PROBE_GUARD_SIZE;
}
#endif

static size_t GetShadowStackSize(size_t nativeSize)
{
#ifdef NAOT_EMBEDDED_SHADOW_STACK_SIZE_KB
    constexpr size_t cap = NAOT_EMBEDDED_SHADOW_STACK_SIZE_KB * 1024;
    return nativeSize < cap ? nativeSize : cap;
#else
    return nativeSize;
#endif
}

// By default match the shadow stack to the native stack size. Native targets also
// reserve a guard page. Both m_pStackLow and m_pStackHigh must already be set.
//
void Thread::InitializeShadowStack()
{
    size_t nativeSize = (uint8_t*)m_pStackHigh - (uint8_t*)m_pStackLow;
    size_t stackSize = GetShadowStackSize(nativeSize);

#ifdef HOST_WASM
    m_pShadowStackBottom = new (nothrow) uint8_t[stackSize];
    if (m_pShadowStackBottom == nullptr)
#else
    InitializeLlvmExceptionStack();
    size_t mappingSize = GetShadowStackMappingSize(stackSize);
    m_pShadowStackBottom = (uint8_t*)PalVirtualAlloc(mappingSize, PAGE_READWRITE);
    if (m_pShadowStackBottom == nullptr ||
        (SHADOW_STACK_PROBE_GUARD_SIZE != 0 &&
         !PalVirtualProtect(m_pShadowStackBottom + mappingSize - SHADOW_STACK_PROBE_GUARD_SIZE,
                            SHADOW_STACK_PROBE_GUARD_SIZE, PAGE_NOACCESS)))
#endif
    {
        RhFailFast();
    }

    // Keep most of a small stack usable, even if that makes the guard and reserve too small to be fully safe.
    size_t maxReservedSize = stackSize / 4;
    size_t shadowStackGuardSize = SHADOW_STACK_GUARD_SIZE < maxReservedSize ? SHADOW_STACK_GUARD_SIZE : maxReservedSize;
    size_t nativeStackReserveSize = NATIVE_STACK_RESERVE_SIZE < nativeSize / 4 ? NATIVE_STACK_RESERVE_SIZE : nativeSize / 4;
    RhpShadowStackLimit = m_pShadowStackBottom + stackSize - shadowStackGuardSize;
    RhpNativeStackLimit = (uint8_t*)m_pStackLow + nativeStackReserveSize;
}

#ifndef HOST_WASM
// WASM frees its shadow stack in "Thread::Destroy".
void Thread::DestroyShadowStack()
{
    DestroyLlvmExceptionStack();
    size_t nativeSize = (uint8_t*)m_pStackHigh - (uint8_t*)m_pStackLow;
    size_t stackSize = GetShadowStackSize(nativeSize);
    PalVirtualFree(m_pShadowStackBottom, GetShadowStackMappingSize(stackSize));
    m_pShadowStackBottom = nullptr;
}
#endif // !HOST_WASM
#endif // !LLVM_NATIVE_FRAMES

extern "C" NOINLINE void F_CALL_CONV RhpFailFastForStackOverflow()
{
    PalPrintFatalError("\nProcess is terminating due to StackOverflowException.\n");
    RhFailFast();
}

#ifdef HOST_WASM
// Called in the prolog of managed methods with native frames, see "emitNativeFrameOverflowCheck" in the LLVM JIT.
// The caller has already moved the native stack pointer to the end of its frame, and this function has no frame
// of its own, so its frame address is the caller's stack pointer. A single call keeps the code of each caller
// small. Before a thread is attached, the limit is null and the check passes.
extern "C" NOINLINE void RhpCheckNativeStack()
{
    if ((uint8_t*)__builtin_frame_address(0) < (uint8_t*)RhpNativeStackLimit)
    {
        RhpFailFastForStackOverflow();
    }
}
#endif // HOST_WASM

#ifndef LLVM_NATIVE_FRAMES
// Whether the shadow stack has enough room left for "RuntimeHelpers.EnsureSufficientExecutionStack". The
// native stack is checked by the managed code.
FCIMPL0(FC_BOOL_RET, RhpHasSufficientShadowStack)
{
    // "pShadowStack" is the shadow stack of the managed caller's callees. On native targets, frames that rely on
    // the guard page instead of a check may leave it in the guard zone above the limit.
    if ((uint8_t*)pShadowStack > (uint8_t*)RhpShadowStackLimit)
    {
        FC_RETURN_BOOL(false);
    }
    size_t remaining = (uint8_t*)RhpShadowStackLimit - (uint8_t*)pShadowStack;
    FC_RETURN_BOOL(remaining >= SUFFICIENT_SHADOW_STACK_SIZE);
}
FCIMPLEND
#endif
