// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "FrameLayout.inl"

namespace
{
    class LlvmShadowStackWalker
    {
        const uintptr_t* m_bottom;
        const uintptr_t* m_top;
        RuntimeInstance::TypeManagerEntry* m_modules;
        UnwindSections m_sections = {};

    public:
        LlvmShadowStackWalker(void* bottom, void* top)
            : m_bottom(static_cast<uintptr_t*>(bottom)), m_top(static_cast<uintptr_t*>(top))
        {
            RuntimeInstance* runtime = GetRuntimeInstance();
            m_modules = runtime == nullptr ? nullptr : runtime->GetTypeManagerList().GetHead();
            if (m_modules != nullptr)
                m_sections.Init(m_modules->m_pTypeManager);
        }

        const uintptr_t* Top() const { return m_top; }

        // Leave Top at the first unread frame on failure. The collector must
        // conservatively scan everything below it, e.g. in the sparse model.
        bool Next(size_t& slots, const uint8_t*& gcMap, uintptr_t& method)
        {
            if (m_sections.outlinedData.start == 0)
                return false;
            while (m_top > m_bottom && m_top[-1] == 0)
                --m_top; // Padding before an over-aligned frame.
            if (m_top <= m_bottom)
                return false;

            // Hidden frames without EH or GC roots can encode just their size.
            uintptr_t info = m_top[-1];
            slots = info;
            method = 0;
            gcMap = nullptr;
            if (info >= AbsoluteFrameSizeLimit)
            {
                // Cache the last module's bounds across adjacent frames.
                size_t available = m_sections.Available(info);
                for (auto entry = m_modules; available == 0 && entry != nullptr; entry = entry->m_pNext)
                {
                    m_sections.Init(entry->m_pTypeManager);
                    available = m_sections.Available(info);
                }
                if (!ReadFrame(info, available, slots, gcMap, method))
                    return false;
            }
            if (slots > static_cast<size_t>(m_top - m_bottom))
                return false;
            m_top -= slots;
            return true;
        }
    };
}
