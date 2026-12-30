// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The link guard prevents physical-local code from being run with an old
// runtime that would silently ignore the address in a compatibility frame.
#ifdef LLVM_COMPACT_LOCALS
extern "C" { uint8_t RhpLlvmPhysicalLocalsV2 = 2; }
#else
extern "C" { uint8_t RhpLlvmPhysicalLocalsV1 = 1; }
#endif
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
#ifdef LLVM_COMPACT_LOCALS
        struct Rva
        {
            uint32_t offset;
            operator uintptr_t() const { return uintptr_t(&__ImageBase) + offset; }
        };
        struct Entry
        {
            Rva method, token;
            uint32_t count;
        };
        static_assert(sizeof(Entry) == 12);
#else
        struct Entry
        {
            uintptr_t method, token, count;
            const uint8_t* version;
        };
#endif
        MapBytes table;

        LocalRootTable()
        {
            table.Find(".llvmpf");
#ifdef LLVM_COMPACT_LOCALS
            if (!table.Contains(0, sizeof(uintptr_t)) ||
                table.Read<uintptr_t>(0) != uintptr_t(&RhpLlvmPhysicalLocalsV2) ||
                RhpLlvmPhysicalLocalsV2 != 2)
                RhFailFast();
            table.data += sizeof(uintptr_t);
            table.size -= sizeof(uintptr_t);
#endif
            if (table.size % sizeof(Entry))
                RhFailFast();
        }

#ifdef LLVM_REGISTER_ROOTS
        uintptr_t DeferredToken(uintptr_t method) const
        {
            // The post-link verifier requires ordered entries in images
            // with deferred tokens. Older tables may still be unordered.
            auto* p = reinterpret_cast<const Entry*>(table.data);
            size_t lo = 0, hi = table.size / sizeof(Entry);
            while (lo < hi)
            {
                size_t mid = lo + (hi - lo) / 2;
                if (p[mid].method < method)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if (lo == table.size / sizeof(Entry) || p[lo].method != method || p[lo].count)
                RhFailFast();
            return p[lo].token;
        }
#endif

        const Entry* Find(uintptr_t value, bool byMethod) const
        {
            auto* p = reinterpret_cast<const Entry*>(table.data);
            for (size_t i = 0; i < table.size / sizeof(Entry); ++i)
            {
                if ((byMethod ? p[i].method : p[i].token) == value)
                {
#ifdef LLVM_COMPACT_LOCALS
                    auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
                    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + __ImageBase.e_lfanew);
                    size_t limit = nt->OptionalHeader.SizeOfImage;
                    if (p[i].count > 32 || !p[i].method.offset || p[i].method.offset >= limit ||
                        !p[i].token.offset || p[i].token.offset >= limit ||
                        1 + (p[i].count + 8) / 8 > limit - p[i].token.offset)
#else
                    if (p[i].version != &RhpLlvmPhysicalLocalsV1 || p[i].count > 32)
#endif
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
