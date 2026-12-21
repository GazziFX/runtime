// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "RuntimeInstance.h"
#include "TypeManager.h"

// GC and EventPipe walk suspended threads. Neither path can allocate or run managed code.
namespace
{
    struct UnwindSection
    {
        uintptr_t start;
        size_t length;

        void Init(TypeManager* manager, int blobId)
        {
            int size;
            auto section = static_cast<ReadyToRunSectionType>(
                static_cast<int>(ReadyToRunSectionType::ReadonlyBlobRegionStart) + blobId);
            start = reinterpret_cast<uintptr_t>(manager->GetModuleSection(section, &size));
            length = size > 0 ? static_cast<size_t>(size) : 0;
        }

        size_t Available(uintptr_t address) const
        {
            size_t offset = address - start;
            return offset < length ? length - offset : 0;
        }
    };

    // Keep in sync with ReflectionMapBlob ("MetadataBlob.cs").
    constexpr uint32_t BlobIdStackTraceMethodRvaToTokenMapping = 27;
    constexpr uint32_t BlobIdLlvmPreciseVirtualUnwindInfo = 37;

    // A frame either starts with (at its top) the address of its precise virtual unwind info, or, when
    // it has no EH or GC roots, its size in slots. The walker tells them apart by this limit: no image
    // is mapped below it.
#ifdef TARGET_WINDOWS
    constexpr size_t AbsoluteFrameSizeLimit = 64 * 1024;
#else
    constexpr size_t AbsoluteFrameSizeLimit = 4 * 1024;
#endif

    struct UnwindSections
    {
        UnwindSection inlineData;
        UnwindSection outlinedData;

        void Init(TypeManager* manager)
        {
            inlineData.Init(manager, BlobIdStackTraceMethodRvaToTokenMapping);
            outlinedData.Init(manager, BlobIdLlvmPreciseVirtualUnwindInfo);
            ASSERT(inlineData.start == 0 || inlineData.start >= AbsoluteFrameSizeLimit);
            ASSERT(outlinedData.start == 0 || outlinedData.start >= AbsoluteFrameSizeLimit);
        }

        size_t Available(uintptr_t info) const
        {
            // With stack traces disabled the sparse model has no precise records.
            if (outlinedData.start == 0)
                return 0;
            size_t available = inlineData.Available(info);
            return available != 0 ? available : outlinedData.Available(info);
        }
    };

    // Matches PreciseVirtualUnwindInfo.Parse and LlvmMethodPreciseVirtualUnwindInfoNode.EmitData.
    bool ReadFrame(uintptr_t info, size_t available, size_t& slots, const uint8_t*& gcMap, uintptr_t& method)
    {
        constexpr uint8_t sizeMask = 0x3f;
        constexpr uint8_t hasFunctionPointer = 0x40;
        if (available == 0)
            return false;

        auto cursor = reinterpret_cast<const uint8_t*>(info);
        uint8_t header = *cursor++;
        available--;
        slots = header & sizeMask;
        if (slots == sizeMask)
        {
            uint32_t largeSize;
            if (available < sizeof(largeSize))
                return false;
            memcpy(&largeSize, cursor, sizeof(largeSize));
            slots = largeSize;
            cursor += sizeof(largeSize);
            available -= sizeof(largeSize);
        }
#ifdef TARGET_HORIZON
        // NAOT-LLVM: match the aligned inline format in PreciseVirtualUnwindInfo.Parse.
        bool padded = (slots & 0x80000000u) != 0;
        slots &= 0x7fffffffu;
#endif
        if (slots == 0 || slots > SIZE_MAX / sizeof(uintptr_t))
            return false;
        size_t mapSize = (slots + 7) / 8;
        if (available < mapSize)
            return false;
        gcMap = cursor;
        cursor += mapSize;
        available -= mapSize;
        if ((header & hasFunctionPointer) != 0)
        {
#ifdef TARGET_HORIZON
            if (padded)
            {
                size_t padding = -reinterpret_cast<uintptr_t>(cursor) & 3;
                if (available < padding)
                    return false;
                cursor += padding;
                available -= padding;
            }
#endif
            if (available < sizeof(method))
                return false;
            memcpy(&method, cursor, sizeof(method));
        }
        return true;
    }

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
