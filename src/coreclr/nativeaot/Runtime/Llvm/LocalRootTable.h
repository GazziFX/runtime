// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The link guard prevents physical-local code from being run with an old
// runtime that would silently ignore the address in a compatibility frame.
extern "C" { uint8_t RhpLlvmPhysicalLocalsV1 = 1; }
extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
    struct MapBytes
    {
        const uint8_t* data = nullptr;
        size_t size = 0;

        bool Contains(size_t at, size_t count) const
        {
            return at <= size && count <= size - at;
        }

        template<typename T> T Read(size_t at) const
        {
            T result;
            memcpy(&result, data + at, sizeof(T));
            return result;
        }

        void Find(const char* name)
        {
            auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
            auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + __ImageBase.e_lfanew);
            auto* section = IMAGE_FIRST_SECTION(nt);
            for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
            {
                if (strncmp(reinterpret_cast<const char*>(section->Name), name, sizeof(section->Name)) != 0)
                    continue;
                size_t limit = nt->OptionalHeader.SizeOfImage;
                if (section->VirtualAddress < limit && section->Misc.VirtualSize <= limit - section->VirtualAddress)
                {
                    data = base + section->VirtualAddress;
                    size = section->Misc.VirtualSize;
                }
                return;
            }
        }
    };

    struct LocalRootTable
    {
        struct Entry
        {
            uintptr_t method, token, count;
            const uint8_t* version;
        };
        MapBytes table;

        LocalRootTable()
        {
            table.Find(".llvmpf");
            if (table.size % sizeof(Entry))
                RhFailFast();
        }

        const Entry* Find(uintptr_t value, bool byMethod) const
        {
            auto* p = reinterpret_cast<const Entry*>(table.data);
            for (size_t i = 0; i < table.size / sizeof(Entry); ++i)
            {
                if ((byMethod ? p[i].method : p[i].token) == value)
                {
                    if (p[i].version != &RhpLlvmPhysicalLocalsV1 || p[i].count > 32)
                        RhFailFast();
                    return p + i;
                }
            }
            return nullptr;
        }

        const Entry* FromToken(const uintptr_t* top, size_t slots, const uint8_t* map) const
        {
            if (!map || !slots)
                return nullptr;
            auto* entry = Find(top[slots - 1], false);
            if (entry)
            {
                if (entry->count + 1 != slots)
                    RhFailFast();
                for (size_t i = 0; i < slots; ++i)
                    if (((map[i / 8] >> (i % 8)) & 1) != (i < entry->count))
                        RhFailFast();
            }
            return entry;
        }

        // Other threads, GC stress and truncated walks have no PC for this
        // activation. Only then consult the native address in the old frame.
        static void Pin(Thread* thread, const Entry* entry, const uintptr_t* top, ScanFunc* fn, ScanContext* sc)
        {
            if (!entry->count)
                return;
            auto first = reinterpret_cast<PTR_OBJECTREF>(*top);
            if ((*top & 7) || !thread->IsWithinStackBounds(first) ||
                !thread->IsWithinStackBounds(first + entry->count - 1))
                RhFailFast();
            EnumGcRefsInRegionConservatively(first, first + entry->count, fn, sc);
        }
    };
}
