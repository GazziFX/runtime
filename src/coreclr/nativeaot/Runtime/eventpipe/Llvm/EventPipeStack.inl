// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "../../Llvm/ShadowStack.inl"

namespace
{
    bool WalkLlvmStack(Thread* thread, EventPipeStackContents* contents)
    {
        // An EventSource event on the current thread requests its own stack outside suspension. It is
        // written from a P/Invoke; in cooperative mode, no frame marks the top of the shadow stack.
        auto frame = thread == ThreadStore::RawGetCurrentThread()
            ? thread->GetCurrentTransitionFrame_Llvm()
            : thread->GetTransitionFrameForSampling();
        if (frame == nullptr || frame == TOP_OF_STACK_MARKER)
            return false;

        void* bottom = thread->GetShadowStackBottom();
        void* low;
        void* high;
        thread->GetStackBounds(&low, &high);
        size_t stackSize = reinterpret_cast<uintptr_t>(high) - reinterpret_cast<uintptr_t>(low);
        size_t used = reinterpret_cast<uintptr_t>(frame) - reinterpret_cast<uintptr_t>(bottom);
        if (used > stackSize || used % sizeof(uintptr_t) != 0)
            return false;

        LlvmShadowStackWalker stack(bottom, frame);
        size_t slots;
        const uint8_t* gcMap;
        uintptr_t method;
        while (ep_stack_contents_get_next_available_frame(contents) < EP_MAX_STACK_DEPTH && stack.Next(slots, gcMap, method))
        {
            if (method != 0)
                ep_stack_contents_append(contents, method, nullptr);
        }
        return !ep_stack_contents_is_empty(contents);
    }
}
