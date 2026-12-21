// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Each LLVM callbr in jit/llvmfaults.inl emits a pair of self-relative
// displacements into the read-only section for its operation. An exact IP
// match is required before resuming execution at the declared error edge.
struct LlvmFaultSite
{
    int32_t instruction;
    int32_t recovery;
};

#ifdef HOST_WINDOWS
// COFF orders contributions by the suffix following '$'.
#pragma section("llvmnull$A", read)
#pragma section("llvmnull$Z", read)
#pragma section("llvmdiv$A", read)
#pragma section("llvmdiv$Z", read)
__declspec(allocate("llvmnull$A")) static const LlvmFaultSite nullBegin = {};
__declspec(allocate("llvmnull$Z")) static const LlvmFaultSite nullEnd = {};
__declspec(allocate("llvmdiv$A")) static const LlvmFaultSite divideBegin = {};
__declspec(allocate("llvmdiv$Z")) static const LlvmFaultSite divideEnd = {};
#else
#include <ucontext.h>

// A module with only explicit checks may have no contribution to either
// section. Weak boundaries let the linker resolve missing sections to zero.
extern "C"
{
    extern const LlvmFaultSite __start_llvmnull[] __attribute__((weak, visibility("hidden")));
    extern const LlvmFaultSite __stop_llvmnull[] __attribute__((weak, visibility("hidden")));
    extern const LlvmFaultSite __start_llvmdiv[] __attribute__((weak, visibility("hidden")));
    extern const LlvmFaultSite __stop_llvmdiv[] __attribute__((weak, visibility("hidden")));
}
#endif

static uintptr_t GetLlvmFaultRecovery(uintptr_t ip, bool divide)
{
#ifdef HOST_WINDOWS
    const LlvmFaultSite* first = (divide ? &divideBegin : &nullBegin) + 1;
    const LlvmFaultSite* last = divide ? &divideEnd : &nullEnd;
#else
    const LlvmFaultSite* first = divide ? __start_llvmdiv : __start_llvmnull;
    const LlvmFaultSite* last = divide ? __stop_llvmdiv : __stop_llvmnull;
#endif
    // Signal-safe. Never read instructions at a potentially unmapped IP.
    for (uintptr_t entry = reinterpret_cast<uintptr_t>(first); entry < reinterpret_cast<uintptr_t>(last);
         entry += sizeof(LlvmFaultSite))
    {
        auto site = reinterpret_cast<const LlvmFaultSite*>(entry);
        if (reinterpret_cast<uintptr_t>(&site->instruction) + site->instruction == ip)
            return reinterpret_cast<uintptr_t>(&site->recovery) + site->recovery;
    }
    return 0;
}
