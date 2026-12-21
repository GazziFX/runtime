// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Native LLVM uses the portable C++ write barrier (see "InlineWriteBarrier") in place of the
// architecture-specific assembly ones. These are the parts it needs beyond the single-threaded WASM barrier.
// Keep in sync with "RuntimeHelpers::barrier" in the LLVM Jit ("llvminline.cpp").

#ifdef FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP
extern "C" uint8_t* g_write_watch_table;
#endif
#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
extern "C" uint32_t* g_card_bundle_table;
#endif

#ifdef FEATURE_WASM_MANAGED_THREADS
// WebAssembly has no process-wide barrier, so the fence a background GC issues after it clears
// dirty pages concurrently does not order the stores of other threads. Each thread orders its
// reference stores before it reads or sets a page's dirty state instead. Together with the GC's
// fence between clearing a page and marking through it, either the GC sees the new reference or
// this thread sees the page clean and dirties it again. Only taken while write watch is on.
FORCEINLINE void LlvmWriteWatchFence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#endif

// Background GC must revisit dirty pages even when the new reference is null or not ephemeral.
FORCEINLINE void LlvmWriteWatchBarrier(void* dst)
{
#ifdef FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP
    uint8_t* writeWatch = VolatileLoadWithoutBarrier(&g_write_watch_table);
    if (writeWatch != nullptr)
    {
#ifdef FEATURE_WASM_MANAGED_THREADS
        LlvmWriteWatchFence();
#endif
        uint8_t* entry = writeWatch + ((size_t)dst >> 12); // SoftwareWriteWatchAddressToTableByteIndexShift
        if (*entry == 0)
            *entry = 0xFF;
    }
#endif
}

// Called after the card of "dst" has been marked.
FORCEINLINE void LlvmCardBundleBarrier(void* dst)
{
#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
    uint8_t* bundle = (uint8_t*)VolatileLoadWithoutBarrier(&g_card_bundle_table) + ((size_t)dst >> card_bundle_byte_shift);
    if (*bundle != 0xFF)
        *bundle = 0xFF;
#endif
}
