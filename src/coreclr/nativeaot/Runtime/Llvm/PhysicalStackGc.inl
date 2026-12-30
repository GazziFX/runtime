// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Experimental Win64 workstation GC bridge for blocking collections.
// Included in thread.cpp after ShadowStackGc.inl. Never allocate, log, take a
// lock or call an OS unwinder in the root callback.
#include <cstdio>
#include <new>
#include "CompactGcInfo.h"

#ifdef LLVM_NATIVE_FRAMES
extern "C" uint8_t RhpLlvmNativeFramesV4;
extern "C" void F_CALL_CONV RhpResolveInterfaceDispatch();
extern "C" void F_CALL_CONV RhpPInvoke();
extern "C" void F_CALL_CONV RhpGcPoll();
extern "C" void* F_CALL_CONV RhpGcStressOnce(void*, uint8_t*);
extern "C" void* F_CALL_CONV RhpGcStressFrame(void*, uint8_t*, uintptr_t*, void*);
extern "C" void F_CALL_CONV RhpGcPollFrame(uintptr_t*, void*);
extern "C" void F_CALL_CONV RhpPInvokeFrame(uintptr_t*, void*);
#endif

namespace
{
    // The test image must explicitly opt in each audited method by address.
    // Unknown methods, including frames with a fixed local, keep their pins.
    struct PhysicalMaps
    {
        MapBytes maps, approved;
        bool indexed = false;
        LlvmGcInfo::ModuleIndex modules;

        bool IsApproved(uintptr_t method) const
        {
            if (approved.size < 16 || (approved.size & 7) || memcmp(approved.data, "LLVMMV01", 8) != 0)
                return false;
            for (size_t i = 8; approved.Contains(i, 8); i += 8)
                if (approved.Read<uintptr_t>(i) == method)
                    return true;
            return false;
        }

        struct Site
        {
            uintptr_t method;
            size_t frameSize;
            size_t locations;
            unsigned count;
            LlvmGcInfo::Record record;
        };

        // Consecutive v3 tables emitted by ilc-statepoints, in link order.
        // Frame sizes exclude the saved RIP. Only direct RSP spills are
        // supported. Stop at a gap to avoid guessing the caller PC.
        bool Lookup(uintptr_t pc, Site& site)
        {
            if (indexed)
            {
                uintptr_t base = reinterpret_cast<uintptr_t>(&__ImageBase);
                if (pc - base > UINT32_MAX ||
                    !modules.Find(static_cast<uint32_t>(pc - base), site.record))
                    return false;
                site.method = base + site.record.method;
                site.frameSize = site.record.frameSize;
                site.count = site.record.pairs * 2;
                return true;
            }
            size_t cursor = 0;
            while (maps.Contains(cursor, 16))
            {
                if (maps.Read<uint32_t>(cursor) != 3 || maps.Read<uint32_t>(cursor + 8) != 0)
                    return false;
                size_t functions = maps.Read<uint32_t>(cursor + 4);
                size_t records = maps.Read<uint32_t>(cursor + 12);
                cursor += 16;
                if (functions > records || !maps.Contains(cursor, functions * 24))
                    return false;
                size_t pos = cursor + functions * 24;
                for (size_t i = 0; i < functions; ++i, cursor += 24)
                {
                    uintptr_t start = maps.Read<uintptr_t>(cursor);
                    size_t size = maps.Read<uint64_t>(cursor + 8);
                    size_t count = maps.Read<uint64_t>(cursor + 16);
                    if (!count || count > records || size < 40 || (size & 15) != 8)
                        return false;
                    records -= count;
                    for (size_t j = 0; j < count; ++j)
                    {
                        if (!maps.Contains(pos, 16))
                            return false;
                        uint32_t offset = maps.Read<uint32_t>(pos + 8);
                        unsigned n = maps.Read<uint16_t>(pos + 14);
                        pos += 16;
                        if (n < 3 || (n & 1) == 0 || !maps.Contains(pos, 12 * n))
                            return false;
                        size_t next = (pos + 12*n + 7) & ~size_t(7);
                        if (!maps.Contains(next, 8) || maps.Read<uint32_t>(next) != 0)
                            return false;
                        if (pc - start == offset)
                        {
                            if (maps.Read<uint32_t>(pos + 32) != 0)
                                return false;
                            site = {start, size, pos + 36, n - 3, {}};
                            return true;
                        }
                        pos = next + 8;
                    }
                }
                if (records != 0)
                    return false;
                cursor = pos;
            }
            return false;
        }
    };

    // Growth is confined to Walk before installing a scan, outside root
    // callbacks. Only indices and machine stack addresses survive growth.
    template <class T, unsigned InlineCount>
    class WalkStorage
    {
        T inlineStorage[InlineCount];
        T* data = inlineStorage;
        unsigned capacity = InlineCount;
    public:
        WalkStorage() = default;
        WalkStorage(const WalkStorage&) = delete;
        WalkStorage& operator=(const WalkStorage&) = delete;
        ~WalkStorage()
        {
            if (data != inlineStorage)
                VirtualFree(data, 0, MEM_RELEASE);
        }
        T& operator[](unsigned index)
        {
            ASSERT(index < capacity);
            return data[index];
        }
        unsigned Capacity() const { return capacity; }

        bool Ensure(size_t needed, unsigned used)
        {
            if (needed <= capacity)
                return true;
            if (needed > UINT32_MAX || needed > SIZE_MAX / sizeof(T))
                return false;
            size_t next = 2 * static_cast<size_t>(capacity);
            if (next < needed || next > UINT32_MAX || next > SIZE_MAX / sizeof(T))
                next = needed;
            auto* p = static_cast<T*>(VirtualAlloc(nullptr, next * sizeof(T), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!p)
                return false;
            if (used)
                memcpy(p, data, used * sizeof(T));
            if (data != inlineStorage)
                VirtualFree(data, 0, MEM_RELEASE);
            data = p;
            capacity = static_cast<unsigned>(next);
            return true;
        }
    };

    struct PhysicalScan
    {
        struct Frame
        {
            uintptr_t method;
            unsigned first, end;
            bool approved, independent;
            unsigned locals, updated;
#ifdef LLVM_NATIVE_FRAMES
            PTR_OBJECTREF begin, limit;
#endif
        };
        struct Root
        {
            PTR_OBJECTREF slot;
            bool matched, seen, live;
            char kind;
        };
#ifndef LLVM_NATIVE_FRAMES
        struct Mirror
        {
            PTR_OBJECTREF shadow;
            PTR_OBJECTREF physical;
        };
#endif

        WalkStorage<Frame, 16> frames;
        WalkStorage<Root, 64> roots;
#ifndef LLVM_NATIVE_FRAMES
        WalkStorage<Mirror, 64> mirrors;
#endif
        unsigned frameCount = 0, rootCount = 0, mirrorCount = 0;
        unsigned physical = 0, shadow = 0, matched = 0, paired = 0, shadowOnly = 0;
        unsigned seen = 0, distinct = 0, fallback = 0;
        unsigned registrations = 0, registeredSlots = 0;
        uint32_t firstMiss = 0;
        unsigned promotions = 0, relocations = 0, reported = 0, moved = 0, copied = 0;
        LocalRootTable locals;
        unsigned localFrames = 0, localLive = 0, localReported = 0, localMoved = 0, homeMoved = 0, localPins = 0;
        unsigned anchorMiss = 0, firstPinned = 0, sharedPins = 0, spillPins = 0;
        bool suspended = false;
        bool enableMoves = false;
        PTR_OBJECTREF anchor = nullptr;

        Thread* target = nullptr;
        // Only a verified allocation return PC may enter an opaque frame.
        // Pin that fixed native range as well as its compatibility roots.
        PTR_OBJECTREF pinnedBegin = nullptr, pinnedEnd = nullptr;
        bool allocating = false;
#ifdef LLVM_NATIVE_FRAMES
        struct LocalLayout
        {
            PTR_OBJECTREF begin;
            size_t words;
            const uint8_t* bitmap;
        };
        LocalLayout transitionLayout{};
        unsigned transitionRoots = 0;
        bool frameStress = false;
        bool variableFrame = false;
        unsigned nativeSpills = 0;
        unsigned regSeen = 0, regLive = 0, regMoved = 0, derivedMoves = 0;
        // A stopped chain owns the actual restore locations in its younger
        // physical frames. Never point into an unwinder's temporary copy.
        PTR_OBJECTREF context[16]{};
        uintptr_t restoresBegin = 0;
        unsigned entryMoves = 0;
        // entries.s guarantees that this range survives until the helper
        // returns. P/Invoke and QCalls deliberately use the managed frame.
        bool BeginRegisters(uintptr_t* ret, const LlvmGcAnchor* outer, uintptr_t& bp)
        {
            memset(context, 0, sizeof(context));
            restoresBegin = uintptr_t(anchor);
#ifndef LLVM_REGISTER_ROOTS
            return true;
#else
            if (!outer || outer->kind == LlvmGcAnchor::Native || outer->qcall)
                return true;
            if ((outer->kind != LlvmGcAnchor::Poll && outer->kind != LlvmGcAnchor::Stress &&
                 outer->kind != LlvmGcAnchor::Allocation) || ret + 1 != outer->top ||
                !target->IsWithinStackBounds(ret - 9) || ret[-9] != uintptr_t(ret))
                return false;
            static constexpr unsigned win[] = {3, 5, 6, 7, 12, 13, 14, 15};
            for (unsigned i = 0; i < 8; ++i)
                context[win[i]] = reinterpret_cast<PTR_OBJECTREF>(ret - 1 - i);
            restoresBegin = uintptr_t(ret - 8);
            bp = ret[-2];
            return true;
#endif
        }
        static unsigned WinReg(unsigned dwarf)
        {
            return dwarf == 4 ? 6 : dwarf == 5 ? 7 : dwarf == 6 ? 5 : dwarf;
        }
        struct Saves
        {
            size_t offsets[16]{};
            unsigned mask = 0;
            bool Add(unsigned reg, size_t offset)
            {
#ifndef LLVM_REGISTER_ROOTS
                return true;
#else
                if (reg > 15 || !(0xf0e8u & (1u << reg)) || (offset & 7) || (mask & (1u << reg)))
                    return false;
                offsets[reg] = offset;
                mask |= 1u << reg;
                return true;
#endif
            }
        };
        bool Advance(const Saves& saves, uintptr_t base, size_t bytes, uintptr_t high)
        {
            for (unsigned r = 0; r < 16; ++r)
                if (saves.mask & (1u << r))
                {
                    // MSVC can save a CSR to the 32-byte caller home area.
                    // Exclude the return word and all ordinary caller slots.
                    const size_t offset = saves.offsets[r];
                    if (offset == bytes || offset > bytes + 32 || high - base < offset + 8)
                        return false;
                    context[r] = reinterpret_cast<PTR_OBJECTREF>(base + saves.offsets[r]);
                }
            return true;
        }
        struct RootLayout
        {
            uintptr_t method;
            uint32_t words, flags;
            enum : unsigned { Reverse = 1, Variable = 2, Mapped = 4, Homes = 8 };
            const char* Kinds() const { return reinterpret_cast<const char*>(this + 1); }
        };
        struct Definition
        {
            const RootLayout* layout;
            uint8_t address[8];
        };
        struct LayoutView
        {
            uintptr_t method;
            uint32_t words, flags;
            const uint8_t* address;
            const uint8_t* kinds;
            bool packed;
            bool tokenOnly = false;
            bool deferred = false;

            char Kind(unsigned i) const
            {
                if (!packed)
                    return char(kinds[i]);
                return "-obp"[(kinds[i / 4] >> (2 * (i % 4))) & 3];
            }
        };

        // PE exception directory and read-only frame descriptions. Both
        // arrays are ordered by code address, no lazy allocation in the GC.
        struct NativeIndex
        {
            MapBytes defs, data;
            bool indexed;
            uintptr_t base = uintptr_t(&__ImageBase);
            const RUNTIME_FUNCTION* ranges;
            size_t count, imageSize;

            NativeIndex()
            {
                defs.Find(".llvmdx");
                indexed = defs.data != nullptr;
                if (!indexed)
                    defs.Find(".llvmds");
                data.Find(indexed ? ".llvmlt" : ".rdata");
                auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + __ImageBase.e_lfanew);
                const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
                imageSize = nt->OptionalHeader.SizeOfImage;
                ranges = reinterpret_cast<const RUNTIME_FUNCTION*>(base + dir.VirtualAddress);
                count = dir.Size / sizeof(*ranges);
            }

            const LayoutView* Find(uintptr_t pc, const uint8_t*& x, uintptr_t& start, LayoutView& view) const
            {
                size_t l = 0, h = count;
                if (pc - base >= imageSize)
                    return nullptr;
                while (l < h)
                {
                    auto m = (l + h) / 2;
                    if (ranges[m].EndAddress <= pc - base) l = m + 1;
                    else h = m;
                }
                if (l == count || ranges[l].BeginAddress > pc - base || ranges[l].UnwindData > imageSize - 4)
                    return nullptr;
                x = reinterpret_cast<const uint8_t*>(base + ranges[l].UnwindData);
                start = base + ranges[l].BeginAddress;
                if (indexed)
                {
                    if ((defs.size & 7) || !data.data)
                        return nullptr;
                    auto key = ranges[l].BeginAddress;
                    size_t lo = 0, hi = defs.size / 8;
                    while (lo < hi)
                    {
                        size_t mid = (lo + hi) / 2;
                        if (defs.Read<uint32_t>(mid * 8) < key) lo = mid + 1;
                        else hi = mid;
                    }
                    if (lo == defs.size / 8 || defs.Read<uint32_t>(lo * 8) != key)
                        return nullptr;
                    size_t at = base + defs.Read<uint32_t>(lo * 8 + 4) - uintptr_t(data.data);
                    if ((at & 3) || !data.Contains(at, 16))
                        return nullptr;
                    uint32_t words = data.Read<uint32_t>(at);
                    uint32_t flags = data.Read<uint32_t>(at + 4);
                    bool tokenOnly = false, deferred = false;
#ifdef LLVM_REGISTER_ROOTS
                    // Bit 31 is set only for fixed, non-reverse frames with
                    // no extra spill area. Older runtimes reject the size.
                    tokenOnly = (words & 0x80000000u) != 0;
                    // Bit 30 indicates an immutable token in the ordered
                    // physical locals table, validated during linking.
                    deferred = (words & 0x40000000u) != 0;
                    words &= 0x3fffffffu;
                    if (deferred && (!tokenOnly || words != 1 || flags != RootLayout::Mapped))
                        return nullptr;
                    if (tokenOnly && (!words || (flags & ~uint32_t(RootLayout::Mapped | RootLayout::Homes))))
                        return nullptr;
#endif
                    if (words > (1u << 21) || !data.Contains(at + 16, 4 * ((words + 15) / 16)))
                        return nullptr;
                    view = {start, words, flags, data.data + at + 8, data.data + at + 16, true, tokenOnly, deferred};
                    return &view;
                }
                auto* entries = reinterpret_cast<const Definition*>(defs.data);
                size_t n = defs.size / sizeof(Definition);
                l = 0;
                h = n;
                while (l < h)
                {
                    auto m = (l + h) / 2;
                    if (!data.Contains(uintptr_t(entries[m].layout) - uintptr_t(data.data), sizeof(RootLayout)))
                        return nullptr;
                    if (entries[m].layout->method < start) l = m + 1;
                    else h = m;
                }
                if (l == n || entries[l].layout->method != start ||
                    !data.Contains(uintptr_t(entries[l].layout + 1) - uintptr_t(data.data), entries[l].layout->words))
                    return nullptr;
                const auto* old = entries[l].layout;
                view = {start, old->words, old->flags, entries[l].address,
                    reinterpret_cast<const uint8_t*>(old->Kinds()), false};
                return &view;
            }

            // Decode only the Win64 prologue operations emitted by clang.
            // Track saved RBP through intervening fixed activations.
            bool Unwind(const uint8_t* x, size_t& size, size_t& saved, uintptr_t& start, Saves& saves, unsigned depth = 0) const
            {
                unsigned n = x[2];
                if ((x[0] & 7) != 1 || depth > 8 || (x[3] && (x[3] & 15) != 5) ||
                    uintptr_t(x) - base > imageSize - 4 - 2*n)
                    return false;
                size = 0;
                saved = SIZE_MAX;
                auto* codes = reinterpret_cast<const uint16_t*>(x + 4);
                for (unsigned j = 0; j < n; ++j)
                {
                    unsigned op = (codes[j] >> 8) & 15, info = codes[j] >> 12;
                    if (op == 0)
                    {
                        if (!saves.Add(info, size)) return false;
                        if (info == 5) saved = size;
                        size += 8;
                    }
                    else if (op == 2) size += 8 + 8 * info;
                    else if (op == 3) continue;
                    else
                    {
                        if (!(op == 1 || op == 4 || op == 5 || op == 8 || op == 9))
                            return false;
                        bool wide = op == 1 ? info != 0 : (op & 1);
                        if (++j + wide >= n)
                            return false;
                        size_t off = codes[j];
                        if (wide) off += size_t(codes[++j]) << 16;
                        else off *= 8;
                        if (op == 1) size += off;
                        if (op == 4 || op == 5)
                        {
                            if (!saves.Add(info, off)) return false;
                            if (info == 5) saved = off;
                        }
                    }
                }
                if (x[0] & 32)
                {
                    // Chained unwind records for shrink-wrapped native helpers.
                    auto* chain = reinterpret_cast<const RUNTIME_FUNCTION*>(codes + ((n + 1) & ~1u));
                    size_t parent, prev;
                    if (uintptr_t(chain) - base > imageSize - sizeof(*chain) || chain->UnwindData > imageSize - 4)
                        return false;
                    start = base + chain->BeginAddress;
                    Saves chained{};
                    if (!Unwind(reinterpret_cast<const uint8_t*>(base + chain->UnwindData), parent, prev, start, chained, depth + 1))
                        return false;
                    if (saved == SIZE_MAX && prev != SIZE_MAX) saved = size + prev;
                    for (unsigned reg = 0; reg < 16; ++reg)
                        if ((chained.mask & (1u << reg)) && !saves.Add(reg, size + chained.offsets[reg]))
                            return false;
                    size += parent;
                }
                return size >= 40 && (size & 15) == 8 && (saved == SIZE_MAX || saved <= size - 8);
            }

            static uintptr_t Address(const LayoutView& d, uintptr_t sp, uintptr_t bp)
            {
                auto p = d.address;
                if (p[0] != 0x4c || p[1] != 0x8d || (p[2] & 56) != 24)
                    return 0;
                unsigned mod = p[2] >> 6, rm = p[2] & 7;
                if (mod == 3 || !((rm == 4 && p[3] == 36) || (rm == 5 && mod)))
                    return 0;
                p += rm == 4 ? 4 : 3;
                int32_t offset = 0;
                if (mod == 1) offset = int8_t(*p);
                if (mod == 2) memcpy(&offset, p, 4);
                return (rm == 4 ? sp : bp) + offset;
            }
        };

        unsigned explicitPins = 0, reentries = 0, typedSlots = 0, refusal = 0;
        bool precise = false;
        NOINLINE bool WalkNative(const NativeIndex& index, PhysicalMaps& tables, uintptr_t* ret,
                                 uintptr_t high, uintptr_t transitionPC)
        {
            auto* outer = suspended ? &target->GetLlvmAnchor() : nullptr;
            uintptr_t bp = 0;
            if (!target->IsWithinStackBounds(ret) || !BeginRegisters(ret, outer, bp))
            {
                refusal = 14;
                return false;
            }
            while (target->IsWithinStackBounds(ret))
            {
                uintptr_t pc = transitionPC ? transitionPC : *ret;
                uintptr_t sp = uintptr_t(ret + 1);
                const uint8_t* x = nullptr;
                uintptr_t function = 0;
                LayoutView l{};
                auto* d = index.Find(pc, x, function, l);
                auto miss = [&](unsigned reason)
                {
                    firstMiss = static_cast<unsigned>(pc - index.base);
                    refusal = reason;
                    return false;
                };
                Saves saves{};
                size_t fixed, saved;
                if (!x || (sp & 15) || !index.Unwind(x, fixed, saved, function, saves) || high - sp <= fixed)
                    return miss(1);
                if (!d)
                {
                    // This stub forwards its two arguments and returns a code
                    // pointer. Neither argument is used after managed resolution.
                    if (!frameCount || function != uintptr_t(&RhpResolveInterfaceDispatch))
                        return miss(11);
                    if (saved != SIZE_MAX) bp = *reinterpret_cast<uintptr_t*>(sp + saved);
                    if (!Advance(saves, sp, fixed, high)) return miss(13);
                    ret = reinterpret_cast<uintptr_t*>(sp + fixed);
                    continue;
                }
                bool reverse = (l.flags & RootLayout::Reverse) != 0;
                bool variable = (l.flags & RootLayout::Variable) != 0;
                bool homes = (l.flags & RootLayout::Homes) != 0;
                size_t delta = x[3] & 0xf0;
                auto* token = outer ? outer->StressToken() : nullptr;
                uintptr_t base = sp;
                if (variable && x[3])
                {
                    if (token && uintptr_t(token) >= sp && uintptr_t(token) <= high - 32)
                        base = token[2] - fixed;
                    else
                        base = bp - delta;
                    if (base < sp || base > high - fixed - 8 || (base & 15))
                        return miss(2);
                    variableFrame |= !frameCount && base != sp;
                }
                uintptr_t end = base + fixed;
                uintptr_t start = NativeIndex::Address(*d, sp, base + delta);
                unsigned extra = l.flags >> 4;
                if (reverse) start += sizeof(LlvmGcAnchor);
                auto* slots = reinterpret_cast<PTR_OBJECTREF>(start);
                if (l.words || extra)
                {
                    if ((start & 7) || start < sp + 32 || start > end ||
                        (size_t(l.words) + (l.tokenOnly ? 0 : 3) + extra) * 8 > end - start)
                        return miss(3);
                }
                if (l.words)
                {
                    auto* mark = reinterpret_cast<uintptr_t*>(start) + l.words - 1;
                    if ((token && mark != token) ||
                        (!l.tokenOnly && (mark[1] != uintptr_t(mark) || mark[2] != end ||
                            mark[3] != uintptr_t(&RhpLlvmNativeFramesV4))))
                        return miss(4);
                }
                unsigned first = rootCount, localCount = 0;
                PhysicalMaps::Site site{};
                bool mapped = tables.Lookup(pc, site);
                if (mapped)
                {
                    if (site.method != l.method || site.frameSize != fixed || base != sp ||
                        !DecodeSpills(tables, site, reinterpret_cast<uint8_t*>(sp)))
                        return miss(5);
                    if (homes)
                    {
                        auto* entry = locals.Find(l.method, true);
                        if (!entry || entry->count > rootCount - first)
                            return miss(6);
                        localCount = unsigned(entry->count);
                    }
                }
                else if (homes)
                    return miss(7);
                else if (l.flags & RootLayout::Mapped)
                {
                    // In v4 every collecting call in an RS4GC body has a
                    // statepoint, even when no addressable LSSA homes remain.
                    // Typed transition-only frames are outside RS4GC. Their
                    // root layout cannot stand in for a missing spill map.
                    return miss(12);
                }
                if (!frameCount && outer)
                {
                    if (transitionPC || (!mapped && !allocating))
                        transitionLayout.begin = slots;
                    frameStress = token && outer->kind == LlvmGcAnchor::Stress;
                    if (transitionPC)
                        nativeSpills = rootCount - first;
                }
                if (!homes && l.words)
                {
                    if (!roots.Ensure(size_t(rootCount) + l.words, rootCount))
                        return false;
                    for (unsigned j = 0; j < l.words; ++j)
                    {
                        char kind = l.Kind(j);
                        if (kind == '-') continue;
                        if (kind != 'p' && kind != 'o' && kind != 'b')
                            return miss(8);
                        roots[rootCount++] = {slots + j, false, false, false, kind};
                        ++typedSlots;
                        transitionRoots += transitionPC != 0;
                    }
                }
                if (!roots.Ensure(size_t(rootCount) + extra, rootCount))
                    return false;
                for (unsigned j = 0; j < extra; ++j)
                    roots[rootCount++] = {slots + l.words + 3 + j, false, false, false, 'b'};
                if (!frames.Ensure(size_t(frameCount) + 1, frameCount))
                    return false;
                frames[frameCount++] = {l.method, first, rootCount, true, true, localCount, 0,
                    reinterpret_cast<PTR_OBJECTREF>(sp), reinterpret_cast<PTR_OBJECTREF>(end + 8)};
                if (reverse)
                {
                    if (!l.words || start < sp + sizeof(LlvmGcAnchor))
                        return miss(9);
                    auto* frame = reinterpret_cast<ReversePInvokeFrame*>(start);
                    auto* previous = frame->m_savedPInvokeTransitionFrame;
                    if (previous == TOP_OF_STACK_MARKER)
                    {
                        precise = enableMoves = true;
                        return true;
                    }
                    outer = reinterpret_cast<const LlvmGcAnchor*>(start) - 1;
                    if (outer->kind != LlvmGcAnchor::Native || outer->top != previous ||
                        uintptr_t(outer->slot) + 8 != uintptr_t(outer->top) || uintptr_t(outer->slot) <= end)
                        return miss(10);
                    ++reentries;
                    ret = outer->slot;
                    // A reverse P/Invoke crosses a separate native interval.
                    // Start again from the older managed anchor.
                    memset(context, 0, sizeof(context));
                    transitionPC = outer->pc;
                    bp = 0;
                    continue;
                }
                if (!Advance(saves, base, fixed, high)) return miss(13);
                outer = nullptr;
                if (saved != SIZE_MAX)
                    bp = *reinterpret_cast<uintptr_t*>(base + saved);
                ret = reinterpret_cast<uintptr_t*>(end);
                transitionPC = 0;
            }
            return false;
        }

        // Only cross an opaque frame on the exact COFF/PE-verified PC
        // for its current anchor kind. The helper target is checked again
        // after rebasing. A poll is never a native transition or vice versa.
        static bool LookupTransition(uintptr_t pc, LlvmGcAnchor::Kind kind, PhysicalMaps::Site& site,
                                     bool hasToken = false)
        {
            struct Transition { uintptr_t method; uint32_t offset, size; };
            MapBytes section;
            uintptr_t target;
            switch (kind)
            {
                case LlvmGcAnchor::Native:
                    section.Find(hasToken ? ".llvmpn" : ".llvmpi");
                    target = hasToken ? uintptr_t(&RhpPInvokeFrame) : uintptr_t(&RhpPInvoke);
                    break;
                case LlvmGcAnchor::Poll:
                    section.Find(hasToken ? ".llvmpq" : ".llvmpp");
                    target = hasToken ? uintptr_t(&RhpGcPollFrame) : uintptr_t(&RhpGcPoll);
                    break;
                case LlvmGcAnchor::Stress:
                    section.Find(hasToken ? ".llvmpv" : ".llvmps");
                    target = hasToken ? uintptr_t(&RhpGcStressFrame) : uintptr_t(&RhpGcStressOnce);
                    break;
                default:
                    return false;
            }
            if (!section.size || section.size % sizeof(Transition))
                return false;
            auto* rows = reinterpret_cast<const Transition*>(section.data);
            for (size_t i = 0; i < section.size / sizeof(Transition); ++i)
            {
                const auto& row = rows[i];
                if (row.offset < 5 || pc - row.method != row.offset)
                    continue;
                auto* inst = reinterpret_cast<const uint8_t*>(pc) - 5;
                int32_t displacement;
                memcpy(&displacement, inst + 1, sizeof(displacement));
                if (row.size < 40 || (row.size & 15) != 8 || inst[0] != 0xe8 ||
                    pc + displacement != target)
                    return false;
                site.method = row.method;
                site.frameSize = row.size;
                site.count = 0;
                return true;
            }
            return false;
        }
#endif

        bool DecodeSpills(const PhysicalMaps& tables, PhysicalMaps::Site& site, uint8_t* rsp)
        {
            unsigned first = rootCount;
            uint32_t derived = 0;
#ifdef LLVM_NATIVE_FRAMES
            uint32_t pairBase = 0;
#endif
            for (unsigned j = 0; j < site.count; ++j)
            {
                uint32_t offset, width = 8;
                if (tables.indexed)
                {
                    if (j & 1)
                        offset = derived;
                    else if (!site.record.Pair(offset, derived))
                        return false;
                }
                else
                {
                    size_t loc = site.locations + j * 12;
                    offset = tables.maps.Read<uint32_t>(loc + 8);
                    width = tables.maps.Read<uint16_t>(loc+2);
#ifdef LLVM_REGISTER_ROOTS
                    if (tables.maps.Read<uint8_t>(loc) == 1)
                    {
                        if (offset || width != 8) return false;
                        offset = LlvmGcInfo::Register | tables.maps.Read<uint16_t>(loc + 4);
                    }
                    else
#endif
                    if (tables.maps.Read<uint8_t>(loc) != 3 || (width != 8 && width != 16) ||
                        tables.maps.Read<uint16_t>(loc+4) != 7 || offset < 32 || (offset & 7) ||
                        offset > site.frameSize - width)
                        return false;
                }
#ifdef LLVM_NATIVE_FRAMES
                if (!(j & 1)) pairBase = offset;
                PTR_OBJECTREF restore = nullptr;
                if (offset & LlvmGcInfo::Register)
                {
                    unsigned dwarf = offset & ~LlvmGcInfo::Register;
                    if (width != 8 || dwarf >= 16 || !(0xf078u & (1u << dwarf)))
                        return false;
                    restore = context[WinReg(dwarf)];
                    if (!restore || uintptr_t(restore) >= uintptr_t(rsp) + 32 || uintptr_t(restore) < restoresBegin)
                        return false;
                }
#endif
                // LGCR already expands an SLP pair into scalar slots.
                // Plain StackMaps still describe the entire vector.
                for (uint32_t lane = 0; lane < width; lane += 8)
                {
#ifdef LLVM_NATIVE_FRAMES
                    auto slot = restore ? restore : reinterpret_cast<PTR_OBJECTREF>(rsp + offset + lane);
#else
                    auto slot = reinterpret_cast<PTR_OBJECTREF>(rsp + offset + lane);
#endif
                    unsigned i = first;
                    while (i < rootCount && roots[i].slot != slot)
                        ++i;
                    if (i == rootCount)
                    {
                        if (!roots.Ensure(size_t(rootCount) + 1, rootCount))
                            return false;
                        roots[rootCount++] = {slot, false, false, false};
#ifdef LLVM_NATIVE_FRAMES
                        if (restore)
                        {
                            roots[rootCount - 1].kind = ((j & 1) && offset != pairBase) ? 'd' : 'r';
                            ++regSeen;
                        }
#endif
                    }
                }
            }
            return true;
        }

#ifdef LLVM_NATIVE_FRAMES
        bool DecodeTransition(const LlvmGcAnchor& a, uintptr_t rsp, uintptr_t high, PhysicalMaps::Site& site)
        {
            auto* p = a.StressToken();
            if (rsp != uintptr_t(anchor) || (rsp & 15) || rsp >= high ||
                !LookupTransition(a.pc, a.kind, site, p != nullptr) || high - rsp <= site.frameSize)
                return false;
            if (p)
            {
                // UnwindInfo describes the fixed prologue only. Use this
                // activation's return slot, never a search through localloc.
                if ((uintptr_t(p) & 7) || uintptr_t(p) < rsp + 32 || uintptr_t(p) > high - 32 ||
                    p[1] != uintptr_t(p) || p[3] != uintptr_t(&RhpLlvmNativeFramesV4) ||
                    (p[2] & 15) != 8 || p[2] < uintptr_t(p + 4) ||
                    p[2] < rsp + site.frameSize || p[2] >= high)
                    return false;
                variableFrame = p[2] > rsp + site.frameSize;
                site.frameSize = p[2] - rsp;
                frameStress = a.kind == LlvmGcAnchor::Stress;
            }
            frames[frameCount++] = {site.method, 0, 0, false, false, 0, 0,
                reinterpret_cast<PTR_OBJECTREF>(rsp),
                reinterpret_cast<PTR_OBJECTREF>(rsp + site.frameSize + sizeof(uintptr_t))};
            return ReadNativeLocals(frames[0], transitionLayout, true, p);
        }
#endif

        NOINLINE bool Walk(Thread* thread, uintptr_t* ret, bool allow, uintptr_t transitionPC = 0)
        {
            target = thread;
            PhysicalMaps tables;
            tables.maps.Find(".llvgc");
            tables.indexed = tables.maps.data != nullptr;
            if (!tables.indexed)
                tables.maps.Find(".llvm_st");
            else
                tables.modules.Init(tables.maps.data, tables.maps.size);
            // Legacy allowlists were audited only for explicit GC_Collect.
            if (!suspended)
                tables.approved.Find(".llvmmv");
            void* low;
            void* high;
            thread->GetStackBounds(&low, &high);
#ifdef LLVM_NATIVE_FRAMES
            NativeIndex index;
#ifdef LLVM_REGISTER_ROOTS
            if (index.defs.size)
            {
                if (!WalkNative(index, tables, ret, uintptr_t(high), transitionPC)) return false;
                enableMoves = allow;
                return true;
            }
#else
            if (allow && index.defs.size)
                return WalkNative(index, tables, ret, uintptr_t(high), transitionPC);
#endif
#endif
            if (transitionPC)
            {
                // RhpPInvoke has already returned. Its former slot belongs
                // to the native callee now. Never read or rewrite that slot,
                // nor use the captured PC to relocate the transition frame.
                // A native call can still use raw pointers. Never relocate
                // locals or spills of the transition itself.
                PhysicalMaps::Site site;
                uintptr_t rsp = uintptr_t(ret) + sizeof(uintptr_t);
                if (!thread->IsWithinStackBounds(ret) || (rsp & 15) || rsp >= uintptr_t(high))
                    return false;
                bool mapped = tables.Lookup(transitionPC, site);
                if (!mapped)
                {
#ifdef LLVM_NATIVE_FRAMES
                    if (!DecodeTransition(thread->GetLlvmAnchor(), rsp, uintptr_t(high), site))
                        return false;
#else
                    return false;
#endif
                }
                if (uintptr_t(high) - rsp <= site.frameSize)
                    return false;
#ifdef LLVM_NATIVE_FRAMES
                if (mapped)
                    frames[frameCount++] = {site.method, 0, 0, false, false, 0, 0,
                        reinterpret_cast<PTR_OBJECTREF>(rsp),
                        reinterpret_cast<PTR_OBJECTREF>(rsp + site.frameSize + sizeof(uintptr_t))};
                if (site.count)
                {
                    if (rsp != uintptr_t(anchor) || locals.Find(site.method, true) ||
                        !ReadNativeLocals(frames[0], transitionLayout, true) ||
                        !DecodeSpills(tables, site, reinterpret_cast<uint8_t*>(rsp)))
                        return false;
                    frames[0].end = nativeSpills = rootCount;
                }
#else
                if (site.count)
                    return false;
#endif
                ret = reinterpret_cast<uintptr_t*>(rsp + site.frameSize);
            }
            while (thread->IsWithinStackBounds(ret))
            {
                PhysicalMaps::Site site;
                if (!tables.Lookup(*ret, site))
                {
#ifdef LLVM_NATIVE_FRAMES
                    if (suspended && !frameCount && !allocating)
                    {
                        const auto& a = thread->GetLlvmAnchor();
                        auto rsp = uintptr_t(ret + 1);
                        if ((a.kind != LlvmGcAnchor::Poll && a.kind != LlvmGcAnchor::Stress) ||
                            *ret != a.pc || !DecodeTransition(a, rsp, uintptr_t(high), site))
                            return false;
                        ret = reinterpret_cast<uintptr_t*>(rsp + site.frameSize);
                        continue;
                    }
#endif
                    if (!allocating || frameCount)
                        break;
                    struct PinnedCall { uintptr_t method; uint32_t offset, size; };
                    MapBytes section;
                    section.Find(".llvmpc");
                    if (section.size % sizeof(PinnedCall))
                        return false;
                    auto* rows = reinterpret_cast<const PinnedCall*>(section.data);
                    auto* end = rows + section.size / sizeof(PinnedCall);
                    auto* p = rows;
                    while (p != end && (!p->offset || p->method + p->offset != *ret))
                        ++p;
                    if (p == end || p->size < 40 || (p->size & 15) != 8 || p->offset < 5 ||
                        reinterpret_cast<uint8_t*>(*ret)[-5] != 0xe8)
                        break;
                    site.method = p->method;
                    site.frameSize = p->size;
                    site.count = 0;
                    pinnedBegin = reinterpret_cast<PTR_OBJECTREF>(ret + 1);
                    pinnedEnd = reinterpret_cast<PTR_OBJECTREF>(uintptr_t(ret + 1) + p->size);
                }
                auto* rsp = reinterpret_cast<uint8_t*>(ret + 1);
                if ((uintptr_t(rsp) & 15) != 0 ||
                    size_t(reinterpret_cast<uint8_t*>(high) - rsp) <= site.frameSize)
                    return false;
                unsigned first = rootCount;
                if (!DecodeSpills(tables, site, rsp))
                    return false;
                auto* entry = locals.Find(site.method, true);
                auto count = entry ? static_cast<unsigned>(entry->count) : 0;
                if (count > rootCount - first)
                    return false;
                for (unsigned i = 1; i < count; ++i)
                    if (roots[first + i].slot != roots[first].slot + i)
                        return false;
                if (!frames.Ensure(size_t(frameCount) + 1, frameCount))
                    return false;
                auto& frame = frames[frameCount++];
                frame = {site.method, first, rootCount, entry || tables.IsApproved(site.method), entry != nullptr, count, 0};
#ifdef LLVM_NATIVE_FRAMES
                frame.begin = reinterpret_cast<PTR_OBJECTREF>(rsp);
                frame.limit = reinterpret_cast<PTR_OBJECTREF>(rsp + site.frameSize + sizeof(uintptr_t));
#endif
                ret = reinterpret_cast<uintptr_t*>(rsp + site.frameSize);
            }
#ifndef LLVM_NATIVE_FRAMES
            // Legacy methods can mirror several aliases of one physical root.
            // Their total cannot exceed the active shadow stack's word count.
            if (allow && tables.approved.size)
            {
                auto bottom = reinterpret_cast<uintptr_t>(thread->GetShadowStackBottom());
                auto top = reinterpret_cast<uintptr_t>(anchor);
                if (top < bottom || !mirrors.Ensure((top - bottom) / sizeof(void*), 0))
                    return false;
            }
#endif
            enableMoves = allow;
            return frameCount != 0;
        }

        static bool InHeap(PTR_OBJECTREF slot)
        {
            auto* value = reinterpret_cast<uint8_t*>(*slot);
            return value >= g_lowest_address && value <= g_highest_address;
        }

#ifdef LLVM_NATIVE_FRAMES
        // DynamicInvoke registers typed argument arrays in a dynamic native
        // allocation. Thread enumerates these slots as object/byref roots
        // separately, including relocation. Never also report them as pins.
        void PinRange(PTR_OBJECTREF begin, PTR_OBJECTREF end, ScanFunc* fn, ScanContext* sc)
        {
            // Registrations need not be sorted by address. Merge intersecting
            // ranges without recursion or allocation on the collector thread.
            while (begin < end)
            {
                auto* next = end;
                auto* after = end;
                for (auto* r = target->GetExplicitRoots(); r; r = r->m_pNext)
                {
                    if (!r->m_numObjRefs)
                        continue;
                    auto* first = reinterpret_cast<PTR_OBJECTREF>(r->m_pObjRefs);
                    auto* limit = first + r->m_numObjRefs;
                    if (first < next && limit > begin)
                    {
                        next = first;
                        after = limit;
                    }
                }
                if (begin < next)
                    EnumGcRefsInRegionConservatively(begin, next, fn, sc);
                begin = after;
            }
        }

        // A non-relocating method still has precise LSSA locals. A saved
        // nonvolatile register can contain an integer address sampled by
        // its caller. Do not mistake every saved register for a pinned root.
        // Require the exact return slot from this PC's verified frame size.
        bool ReadNativeLocals(const Frame& frame, LocalLayout& layout, bool transition,
                              uintptr_t* token = nullptr)
        {
            if (frame.begin == pinnedBegin)
                return false;
            auto* start = reinterpret_cast<uintptr_t*>(frame.begin);
            auto* slot = reinterpret_cast<uintptr_t*>(frame.limit) - 1;
            // The first four words belong to the native callee on Win64.
            if (transition)
                start += 4;
            if (token)
            {
                // InitializeModules can stress before registration of the first
                // TypeManager. The helper checked the compiler's relocation;
                // bound the read to this PE. Outlined records for generated
                // stubs omit the optional function pointer. Their identity
                // comes from the verified PC and the exact per-method token.
                MapBytes data;
                data.Find(".rdata");
                size_t offset = *token - uintptr_t(data.data);
                size_t words;
                uintptr_t method = frame.method; // ReadFrame overwrites this when present.
                const uint8_t* map;
                if (!data.Contains(offset, 1) || !ReadFrame(*token, data.size - offset, words, map, method) ||
                    method != frame.method || words > size_t(token - start) + 1)
                    return false;
                layout = {reinterpret_cast<PTR_OBJECTREF>(token + 1 - words), words, map};
                return true;
            }
            auto* runtime = GetRuntimeInstance();
            if (!runtime)
                return false;
            for (auto* p = start; slot - p >= 4; ++p)
            {
                if (p[3] != uintptr_t(&RhpLlvmNativeFramesV4) || p[1] != uintptr_t(p) ||
                    p[2] != uintptr_t(slot) || !*p)
                    continue;
                if (*p < AbsoluteFrameSizeLimit)
                    return !transition && *p <= size_t(p - start) + 1;
                for (auto* e = runtime->GetTypeManagerList().GetHead(); e; e = e->m_pNext)
                {
                    UnwindSections sections;
                    sections.Init(e->m_pTypeManager);
                    size_t words;
                    uintptr_t method = 0;
                    const uint8_t* map;
                    if (!ReadFrame(*p, sections.Available(*p), words, map, method) ||
                        words > size_t(p - start) + 1 || (transition && method != frame.method))
                        continue;
                    layout = {reinterpret_cast<PTR_OBJECTREF>(p + 1 - words), words, map};
                    return true;
                }
            }
            return false;
        }
#endif

        void Promote(PTR_OBJECTREF bottom, PTR_OBJECTREF top, ScanFunc* fn, ScanContext* sc)
        {
            ++promotions;
#ifdef LLVM_NATIVE_FRAMES
            if (precise)
            {
                localFrames = frameCount;
                physical = localLive = 0;
                for (unsigned j = 0; j < rootCount; ++j)
                {
                    auto& r = roots[j];
                    r.live = InHeap(r.slot);
                    if (!r.live) continue;
                    if (r.kind == 'r' || r.kind == 'd') ++regLive;
                    if (r.kind == 'p')
                    {
                        fn(r.slot, sc, GC_CALL_INTERIOR | GC_CALL_PINNED);
                        ++explicitPins;
                        r.live = false;
                        continue;
                    }
                    if (!enableMoves)
                        EnumGcRefConservatively(r.slot, fn, sc);
                    ++physical;
                    ++localLive;
                }
                return;
            }
            // top is the machine SP published at the transition. Skip only
            // ranges whose complete live set is proven by the PC and layout.
            // This also covers nested unmanaged callbacks and unmapped tails.
            auto* next = top;
            localFrames = localLive = physical = 0;
            for (unsigned f = 0; f < frameCount; ++f)
            {
                auto& frame = frames[f];
                if (frame.begin < next || frame.limit > bottom)
                    RhFailFast();
                if (next != frame.begin)
                    PinRange(next, frame.begin, fn, sc);
                next = frame.limit;
                if (!frame.independent)
                {
                    bool transition = !f && transitionLayout.begin;
                    LocalLayout layout = transition ? transitionLayout : LocalLayout{};
                    if (!transition && !ReadNativeLocals(frame, layout, false))
                        PinRange(frame.begin, frame.limit, fn, sc);
                    else
                    {
                        // The native callee can still hold raw interior
                        // pointers. Pin only the bitmap slots, and allow the
                        // independently mapped caller frames to relocate.
                        for (size_t j = 0; j < layout.words; ++j)
                            if (layout.bitmap[j / 8] & (1u << (j & 7)))
                            {
                                EnumGcRefConservatively(layout.begin + j, fn, sc);
                                transitionRoots += transition;
                            }
                        for (unsigned i = frame.first; i < frame.end; ++i)
                            if (InHeap(roots[i].slot))
                            {
                                EnumGcRefConservatively(roots[i].slot, fn, sc);
                                ++spillPins;
                            }
                    }
                    continue;
                }
                ++localFrames;
                for (unsigned i = frame.first; i < frame.end; ++i)
                {
                    auto& root = roots[i];
                    root.live = InHeap(root.slot);
                    if (root.live)
                    {
                        ++physical;
                        ++localLive;
                        if (!enableMoves)
                            EnumGcRefConservatively(root.slot, fn, sc);
                    }
                }
            }
            if (next < bottom)
                PinRange(next, bottom, fn, sc);
#else
            if (pinnedBegin)
                EnumGcRefsInRegionConservatively(pinnedBegin, pinnedEnd, fn, sc);
            bool consistent = true;
            localFrames = localLive = 0;
            seen = distinct = firstMiss = 0;
            mirrorCount = physical = shadow = matched = paired = shadowOnly = 0;
            for (unsigned i = 0; i < rootCount; ++i)
            {
                roots[i].matched = roots[i].seen = false;
                roots[i].live = InHeap(roots[i].slot);
                if (roots[i].live)
                {
                    ++physical;
                    unsigned j = 0;
                    while (j < i && *roots[i].slot != *roots[j].slot)
                        ++j;
                    distinct += j == i;
                }
            }

            // Match by method and stack order, then by exact pointer value.
            // A shadow-only slot may be an address-taken or pinned local.
            // Keep the original conservative scan on every such slot and on
            // the entire undecodable tail of the shadow stack.
            LlvmShadowStackWalker walker(bottom, top);
            size_t slots;
            const uint8_t* map;
            uintptr_t method;
            unsigned depth = 0;
            while (walker.Next(slots, map, method))
            {
                top = (PTR_OBJECTREF)walker.Top();
                auto* entry = locals.FromToken(walker.Top(), slots, map);
                if (entry)
                    method = entry->method;
                Frame* frame = nullptr;
                if (method && depth < frameCount)
                {
                    unsigned j = depth;
                    while (j < frameCount && (frames[j].method != method || frames[j].independent != (entry != nullptr) ||
                           (entry && entry->count && uintptr_t(roots[frames[j].first].slot) != *walker.Top())))
                        ++j;
                    if (j < frameCount)
                    {
                        frame = &frames[j];
                        depth = j + 1;
                        ++paired;
                    }
                }
                if (entry)
                {
                    if (!frame)
                    {
                        LocalRootTable::Pin(target, entry, walker.Top(), fn, sc);
                        if (!localPins++)
                            firstPinned = static_cast<unsigned>(entry->method - uintptr_t(&__ImageBase));
                    }
                    continue;
                }
                if (!map)
                    continue;
                for (size_t s = 0; s < slots; ++s)
                {
                    if ((map[s / 8] & (1u << (s % 8))) == 0)
                        continue;
                    auto slot = top + s;
                    if (!InHeap(slot))
                        continue;
                    ++shadow;
                    // Compare the entire mapped shadow walk as well as the
                    // same frame. An EH funclet can refer to its parent's roots.
                    for (unsigned k = 0; k < rootCount; ++k)
                    {
                        if (!roots[k].seen && *roots[k].slot == *slot)
                        {
                            roots[k].seen = true;
                            ++seen;
                        }
                    }
                    PTR_OBJECTREF source = nullptr;
                    if (frame)
                    {
                        for (unsigned k = frame->first; k < frame->end; ++k)
                        {
                            Root& root = roots[k];
                            if (*root.slot != *slot)
                                continue;
                            if (!root.matched)
                                ++matched;
                            root.matched = true;
                            source = root.slot;
                        }
                    }
                    if (!source)
                        ++shadowOnly;
                    if (enableMoves && frame && frame->approved)
                    {
                        if (source && mirrorCount < mirrors.Capacity())
                        {
                            mirrors[mirrorCount++] = {slot, source};
                            continue;
                        }
                        consistent = false;
                    }
                    EnumGcRefConservatively(slot, fn, sc);
                }
            }
            EnumGcRefsInRegionConservatively(bottom, (PTR_OBJECTREF)walker.Top(), fn, sc);
            for (unsigned f = 0; f < frameCount; ++f)
            {
                // The return PC alone defines these roots. A legacy token,
                // same-value alias and shadow mirror are all unnecessary.
                if (frames[f].independent)
                {
                    ++localFrames;
                    for (unsigned k = frames[f].first; k < frames[f].end; ++k)
                        localLive += roots[k].live;
                    continue;
                }
                for (unsigned k = frames[f].first; k < frames[f].end; ++k)
                {
                    if (roots[k].live && !roots[k].matched)
                    {
                        // WinEH filters borrow their parent's roots. If the
                        // exact value was already conservatively pinned in
                        // another frame, this unapproved slot cannot move.
                        // Never rely on a deferred (mirrored) shadow pin.
                        if (!frames[f].approved && !mirrorCount && roots[k].seen)
                        {
                            ++sharedPins;
                            continue;
                        }
                        // A legacy frame can expose a temporary spill across
                        // an allocation or stress call with no shadow alias.
                        // The suspended walk never moves legacy frames. Pin
                        // this specific interior value too, so no alias of
                        // its object can move even in an independent parent.
                        if (suspended && !frames[f].approved)
                        {
                            EnumGcRefConservatively(roots[k].slot, fn, sc);
                            ++spillPins;
                            continue;
                        }
                        if (!firstMiss)
                            firstMiss = static_cast<uint32_t>(frames[f].method - uintptr_t(&__ImageBase));
                        consistent = false;
                    }
                }
            }
            // Decide before reporting even one movable root. Restore every
            // deferred pin if a live physical reference cannot be reconciled.
            if (enableMoves && !consistent)
            {
                ++fallback;
                enableMoves = false;
                for (unsigned i = 0; i < mirrorCount; ++i)
                    EnumGcRefConservatively(mirrors[i].shadow, fn, sc);
                mirrorCount = 0;
            }
            if (!enableMoves)
                for (unsigned f = 0; f < frameCount; ++f)
                    if (frames[f].independent)
                        for (unsigned i = frames[f].first; i < frames[f].end; ++i)
                            if (roots[i].live)
                                EnumGcRefConservatively(roots[i].slot, fn, sc);
#endif
        }

        void Scan(PTR_OBJECTREF bottom, PTR_OBJECTREF top, ScanFunc* fn, ScanContext* sc)
        {
            if (sc->promotion)
                Promote(bottom, top, fn, sc);
            else
                ++relocations;

            // Stack maps don't distinguish an incoming ref T from an object
            // base. Report each distinct location exactly once as interior.
            // This also permits a live byref with no surviving base variable.
            if (!enableMoves)
                return;
            for (unsigned f = 0; f < frameCount; ++f)
            {
                if (!frames[f].approved)
                    continue;
                for (unsigned i = frames[f].first; i < frames[f].end; ++i)
                {
                    if (frames[f].independent ? !roots[i].live : !roots[i].matched)
                        continue;
                    auto slot = roots[i].slot;
                    auto before = *slot;
                    EnumGcRef(slot, GCRK_Byref, fn, sc);
                    if (sc->promotion)
                    {
                        ++reported;
                        localReported += frames[f].independent;
                    }
                    else if (*slot != before)
                    {
                        ++moved;
#ifdef LLVM_NATIVE_FRAMES
                        if (roots[i].kind == 'r' || roots[i].kind == 'd') ++regMoved;
                        if (roots[i].kind == 'd') ++derivedMoves;
                        if ((roots[i].kind == 'r' || roots[i].kind == 'd') &&
                            uintptr_t(slot) < uintptr_t(anchor)) ++entryMoves;
#endif
                        if (frames[f].independent)
                        {
                            ++frames[f].updated;
                            ++localMoved;
                            homeMoved += i - frames[f].first < frames[f].locals;
                        }
                    }
                }
            }
#ifndef LLVM_NATIVE_FRAMES
            // Never enumerate the shadow aliases a second time. Rebuild them
            // after the GC has updated all the physical references in place.
            if (!sc->promotion)
            {
                for (unsigned i = 0; i < mirrorCount; ++i)
                {
                    auto& m = mirrors[i];
                    copied += *m.shadow != *m.physical;
                    *m.shadow = *m.physical;
                }
            }
#endif
        }
    };

}

// Keep the inline buffers until thread detach. Only the collector installs
// a scan. Stale slot addresses are inaccessible between suspensions.
struct LlvmSuspendedScan
{
    bool active = false;
    PhysicalScan scan;
};

namespace
{
    static thread_local PhysicalScan* t_physicalScan;

    static PhysicalScan* TryScanPhysical(Thread* thread, PTR_OBJECTREF bottom, PTR_OBJECTREF top, ScanFunc* fn, ScanContext* sc)
    {
        auto* state = thread->LlvmScan();
        auto* scan = state && state->active ? &state->scan : nullptr;
        if (!scan && thread == ThreadStore::RawGetCurrentThread())
            scan = t_physicalScan;
        if (!scan)
            return nullptr;
        if (scan->anchor != top)
        {
            ++scan->anchorMiss;
            return nullptr;
        }
        scan->Scan(bottom, top, fn, sc);
        return scan;
    }

    struct SuspensionStats
    {
        unsigned mode, skipped, fallback, mismatch, frames, pins, spillPins, qcall;
        unsigned scans[5], relocated[5], reported[5], moved[5];
        unsigned owner, ownerScans, ownerRoots, ownerMoved, foreign, foreignMoved;
        unsigned ownerRva, ownerWalk, ownerPinned;
        unsigned typedTransitions, transitionRoots, transitionCallers, transitionMoved, firstMiss, missKind;
        unsigned typedPolls, typedStress, ownerSkipped, foreignSkipped;
        unsigned frameStress, nativeSpills, variableFrames;
        unsigned precise, typedSlots, explicitPins, reentries, untracked, refusedPC, refusal;
        unsigned regSeen, regLive, regMoved, derivedMoves, foreignRegs, foreignRegMoves, pollRegMoves, nativeRegMoves, savedMoves, savedPoll, savedAlloc, savedStress;
    };
    static thread_local SuspensionStats t_stop;
}

// SuspendAllThreads has published the deferred transition of the initiator
// and cached all other transitions. Use exactly this snapshot for both GC
// phases, including when a native thread stays parked across several GCs.
void LlvmPrepareSuspended(unsigned mode)
{
    auto& stats = t_stop;
    stats = {};
    stats.mode = mode;
    auto* owner = ThreadStore::GetSuspendingThread();
    FOREACH_THREAD(thread)
    {
        if (thread->IsGCSpecial() || (thread == owner && t_physicalScan))
            continue;
        const auto& a = thread->GetLlvmAnchor();
        if (a.kind == LlvmGcAnchor::None)
            continue;
        // A QCall on the initiating thread can be GC_Collect itself.
        // Its relocation policy belongs exclusively to LlvmPhysicalGc.
        if (thread == owner && a.kind == LlvmGcAnchor::Native)
            continue;
        if (thread == owner)
        {
            stats.owner = a.kind;
            stats.qcall = a.qcall;
            auto rva = a.pc - uintptr_t(&__ImageBase);
            stats.ownerRva = rva <= UINT32_MAX ? static_cast<unsigned>(rva) : 0;
        }
#ifdef LLVM_NATIVE_FRAMES
        if (a.top != thread->GetTransitionFrame() ||
#else
        if (a.top != thread->GetShadowStackTop(thread->GetTransitionFrame()) ||
#endif
            !thread->IsWithinStackBounds(a.slot) || (uintptr_t(a.slot) & 7) ||
            (a.kind != LlvmGcAnchor::Native && *a.slot != a.pc))
        {
            ++stats.mismatch;
            continue;
        }
        auto*& state = thread->LlvmScan();
        if (!state)
        {
            void* storage = VirtualAlloc(nullptr, sizeof(LlvmSuspendedScan), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!storage)
            {
                ++stats.skipped;
                ++(thread == owner ? stats.ownerSkipped : stats.foreignSkipped);
                continue;
            }
            state = new(storage) LlvmSuspendedScan;
        }
        else
        {
            ASSERT(!state->active);
            state->scan.~PhysicalScan();
            new(&state->scan) PhysicalScan;
        }
        state->scan.suspended = true;
        state->scan.allocating = a.kind == LlvmGcAnchor::Allocation;
        state->scan.anchor = (PTR_OBJECTREF)a.top;
        state->active = state->scan.Walk(thread, a.slot, mode == 2, a.kind == LlvmGcAnchor::Native ? a.pc : 0);
        if (!state->active)
        {
            ++(thread == owner ? stats.ownerSkipped : stats.foreignSkipped);
            if (++stats.skipped == 1)
            {
                stats.firstMiss = static_cast<unsigned>(a.pc - uintptr_t(&__ImageBase));
                stats.missKind = a.kind;
#ifdef LLVM_NATIVE_FRAMES
                stats.refusedPC = state->scan.firstMiss;
                stats.refusal = state->scan.refusal;
#endif
            }
        }
        if (thread == owner && state->active)
        {
            stats.ownerWalk = state->scan.frameCount;
            stats.ownerPinned = state->scan.pinnedBegin != nullptr;
        }
    }
    END_FOREACH_THREAD
}

void LlvmFinishSuspended()
{
    auto& stats = t_stop;
    if (!stats.mode)
        return;
    FOREACH_THREAD(thread)
    {
        auto* state = thread->LlvmScan();
        if (!state || !state->active)
            continue;
        state->active = false;
        auto* scan = &state->scan;
        const unsigned k = thread->GetLlvmAnchor().kind;
        stats.scans[k] += scan->promotions;
        stats.relocated[k] += scan->relocations;
        stats.reported[k] += scan->localReported;
        stats.moved[k] += scan->localMoved;
        stats.frames += scan->localFrames;
        stats.pins += scan->localPins;
        stats.spillPins += scan->spillPins;
        stats.fallback += scan->fallback;
        stats.mismatch += scan->anchorMiss;
#ifdef LLVM_NATIVE_FRAMES
        stats.frameStress += scan->frameStress ? scan->promotions : 0;
        stats.precise += scan->precise ? scan->promotions : 0;
        stats.typedSlots += scan->typedSlots;
        stats.explicitPins += scan->explicitPins;
        stats.reentries += scan->reentries;
        stats.variableFrames += scan->variableFrame ? scan->promotions : 0;
        stats.nativeSpills += scan->nativeSpills;
        stats.regSeen += scan->regSeen;
        stats.regLive += scan->regLive;
        stats.regMoved += scan->regMoved;
        stats.derivedMoves += scan->derivedMoves;
        stats.savedMoves += scan->entryMoves;
        if (k == LlvmGcAnchor::Poll) stats.savedPoll += scan->entryMoves;
        if (k == LlvmGcAnchor::Allocation) stats.savedAlloc += scan->entryMoves;
        if (k == LlvmGcAnchor::Stress) stats.savedStress += scan->entryMoves;
        if (thread != ThreadStore::GetSuspendingThread())
        {
            stats.foreignRegs += scan->regLive;
            stats.foreignRegMoves += scan->regMoved;
            if (k == LlvmGcAnchor::Poll) stats.pollRegMoves += scan->regMoved;
            if (k == LlvmGcAnchor::Native) stats.nativeRegMoves += scan->regMoved;
        }
        if (scan->transitionLayout.begin && k == LlvmGcAnchor::Poll)
            stats.typedPolls += scan->promotions;
        else if (scan->transitionLayout.begin && k == LlvmGcAnchor::Stress)
            stats.typedStress += scan->promotions;
        else if (scan->transitionLayout.begin)
        {
            stats.typedTransitions += scan->promotions;
            stats.transitionRoots += scan->transitionRoots;
            stats.transitionCallers += scan->frameCount - 1;
            stats.transitionMoved += scan->localMoved;
        }
#endif
        if (thread != ThreadStore::GetSuspendingThread())
        {
            stats.foreign += scan->promotions;
            stats.foreignMoved += scan->localMoved;
        }
        else
        {
            stats.ownerScans += scan->promotions;
            stats.ownerRoots += scan->localReported;
            stats.ownerMoved += scan->localMoved;
        }
    }
    END_FOREACH_THREAD
}

void LlvmReportSuspended()
{
    const auto s = t_stop;
    if (!s.mode)
        return;
    t_stop.mode = 0;
    fprintf(stderr, "LLVMSTOP mode=%u owner=%u foreign=%u foreignMoved=%u skipped=%u fallback=%u mismatch=%u frames=%u pins=%u "
            "ownerRva=%u ownerWalk=%u ownerPinned=%u spillPins=%u qcall=%u ownerScans=%u ownerRoots=%u ownerMoved=%u poll=%u pollReloc=%u pollRoots=%u pollMoved=%u "
            "native=%u nativeReloc=%u nativeRoots=%u nativeMoved=%u "
            "alloc=%u allocReloc=%u allocRoots=%u allocMoved=%u stress=%u stressReloc=%u stressRoots=%u stressMoved=%u "
            "typedTransitions=%u transitionRoots=%u transitionCallers=%u transitionMoved=%u firstMiss=%u missKind=%u "
            "typedPolls=%u typedStress=%u ownerSkipped=%u foreignSkipped=%u frameStress=%u nativeSpills=%u variableFrames=%u "
            "precise=%u typedSlots=%u explicitPins=%u reentries=%u untracked=%u refusedPC=%u refusal=%u regSeen=%u regLive=%u regMoved=%u foreignRegs=%u foreignRegMoves=%u pollRegMoves=%u nativeRegMoves=%u derivedRegMoves=%u savedMoves=%u savedPoll=%u savedAlloc=%u savedStress=%u\n",
            s.mode, s.owner, s.foreign, s.foreignMoved, s.skipped, s.fallback, s.mismatch, s.frames, s.pins,
            s.ownerRva, s.ownerWalk, s.ownerPinned, s.spillPins, s.qcall, s.ownerScans, s.ownerRoots, s.ownerMoved,
            s.scans[1], s.relocated[1], s.reported[1], s.moved[1],
            s.scans[2], s.relocated[2], s.reported[2], s.moved[2],
            s.scans[3], s.relocated[3], s.reported[3], s.moved[3], s.scans[4], s.relocated[4], s.reported[4], s.moved[4],
            s.typedTransitions, s.transitionRoots, s.transitionCallers, s.transitionMoved, s.firstMiss, s.missKind,
            s.typedPolls, s.typedStress, s.ownerSkipped, s.foreignSkipped, s.frameStress, s.nativeSpills, s.variableFrames,
            s.precise, s.typedSlots, s.explicitPins, s.reentries, s.untracked, s.refusedPC, s.refusal,
            s.regSeen, s.regLive, s.regMoved, s.foreignRegs, s.foreignRegMoves, s.pollRegMoves, s.nativeRegMoves, s.derivedMoves,
            s.savedMoves, s.savedPoll, s.savedAlloc, s.savedStress);
}

#ifndef LLVM_NATIVE_FRAMES
// A mixed program needs a legacy view only while executing an old callee.
// The transition adapter supplies its real return *slot* (not a guessed
// address or a TLS cursor). All descriptors are verified against final PCs,
// frame sizes and alloca offsets by ilc-statepoints. No GC can occur here.
namespace
{
    struct BoundaryV3
    {
        uintptr_t method, token;
        uint32_t pc, frame, home, locals;
    };
    static_assert(sizeof(BoundaryV3) == 32);

    struct BoundaryIndex
    {
        size_t mask;
        const BoundaryV3* slots[1];

        static size_t Hash(uintptr_t pc)
        {
            return (pc * 0x9E3779B97F4A7C15ull) >> 24;
        }
        const BoundaryV3* Lookup(uintptr_t pc) const
        {
            for (size_t i = Hash(pc); ; ++i)
            {
                auto* record = slots[i & mask];
                if (!record)
                    RhFailFast();
                if (record->method + record->pc == pc)
                    return record;
            }
        }
    };
    static void* volatile s_boundaryIndex;

    NOINLINE BoundaryIndex* BuildBoundaryIndex()
    {
        MapBytes section;
        section.Find(".llvmbg");
        size_t count = section.size / sizeof(BoundaryV3);
        if (!count || section.size % sizeof(BoundaryV3))
            RhFailFast();
        size_t capacity = 1;
        while (capacity < 2 * count)
            capacity *= 2;
        auto* index = static_cast<BoundaryIndex*>(VirtualAlloc(nullptr, sizeof(BoundaryIndex) +
            (capacity - 1) * sizeof(void*), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!index)
            RhFailFast();
        index->mask = capacity - 1;
        auto* records = reinterpret_cast<const BoundaryV3*>(section.data);
        for (size_t n = 0; n < count; ++n)
        {
            auto* r = records + n;
            if (!r->pc || r->frame < 40 || (r->frame & 15) != 8 || r->locals > 32 ||
                (!r->token && r->locals) || ((!r->token || r->locals) &&
                (r->home < 32 || (r->home & 7) || r->home > r->frame ||
                 r->frame - r->home < (r->token ? r->locals * 8 : 8))))
                RhFailFast();
            size_t i = BoundaryIndex::Hash(r->method + r->pc);
            while (index->slots[i & index->mask])
                ++i;
            index->slots[i & index->mask] = r;
        }
        auto* other = static_cast<BoundaryIndex*>(InterlockedCompareExchangePointer(&s_boundaryIndex, index, nullptr));
        if (!other)
            return index;
        VirtualFree(index, 0, MEM_RELEASE);
        return other;
    }
}

extern "C" thread_local void* RhpShadowStackLimit;
extern "C" void F_CALL_CONV RhpFailFastForStackOverflow();

extern "C" NOINLINE void* RhpLlvmLegacyTopV3(uintptr_t* first)
{
    auto* index = static_cast<BoundaryIndex*>(s_boundaryIndex);
    if (!index)
        index = BuildBoundaryIndex();

    // Only the compatibility adapter needs the old runtime's bounds.
    auto* thread = ThreadStore::RawGetCurrentThread();
    void *low, *high;
    thread->GetStackBounds(&low, &high);
    auto* ret = first;
    uintptr_t* bottom;
    size_t words = 0;
    for (;;)
    {
        if (uintptr_t(ret) < uintptr_t(low) || uintptr_t(ret) >= uintptr_t(high) || (uintptr_t(ret) & 15) != 8)
            RhFailFast();
        auto* site = index->Lookup(*ret);
        auto* rsp = reinterpret_cast<uint8_t*>(ret + 1);
        if (uintptr_t(high) - uintptr_t(rsp) <= site->frame)
            RhFailFast();
        if (!site->token)
        {
            bottom = *reinterpret_cast<uintptr_t**>(rsp + site->home);
            break;
        }
        words += 1 + site->locals;
        ret = reinterpret_cast<uintptr_t*>(rsp + site->frame);
    }
    if (uintptr_t(bottom) < uintptr_t(thread->GetShadowStackBottom()) ||
        uintptr_t(bottom) > uintptr_t(RhpShadowStackLimit) ||
        words > (uintptr_t(RhpShadowStackLimit) - uintptr_t(bottom)) / sizeof(uintptr_t))
        RhpFailFastForStackOverflow();

    auto* top = bottom + words;
    auto* cursor = top;
    for (auto* slot = first; slot != ret;)
    {
        auto* site = index->Lookup(*slot);
        auto* rsp = reinterpret_cast<uint8_t*>(slot + 1);
        *--cursor = site->token;
        if (site->locals)
        {
            cursor -= site->locals;
            memset(cursor, 0, site->locals * sizeof(uintptr_t));
            *cursor = uintptr_t(rsp + site->home);
        }
        slot = reinterpret_cast<uintptr_t*>(rsp + site->frame);
    }
    return top;
}

#endif
NOINLINE void LlvmCollectWithMaps(Thread* thread, uintptr_t* ret, unsigned generation,
                                  unsigned mode, UInt32_BOOL lowMemory, bool move)
{
    uint64_t benchmark = 0;
    RhConfig::Environment::TryGetIntegerValue("LlvmGcWalkBenchmark", &benchmark);
    LARGE_INTEGER start{}, stop{}, frequency{};
    constexpr unsigned Repeats = 32;
    PhysicalScan scan;
#ifdef LLVM_NATIVE_FRAMES
    scan.anchor = reinterpret_cast<PTR_OBJECTREF>(thread->GetCurrentTransitionFrame_Llvm());
#else
    scan.anchor = (PTR_OBJECTREF)thread->GetShadowStackTop(thread->GetCurrentTransitionFrame_Llvm());
#endif
    thread->DeferTransitionFrame();
    thread->DisablePreemptiveMode();
    bool ready = !t_physicalScan && scan.Walk(thread, ret, move);
    // Optional warm walks of the exact same suspended caller chain. Only
    // collect slot addresses here. Promotion and relocation still run once.
    if (ready && benchmark == 1 && QueryPerformanceFrequency(&frequency))
    {
        QueryPerformanceCounter(&start);
        for (unsigned i = 0; i < Repeats; ++i)
        {
            scan.frameCount = scan.rootCount = scan.fallback = 0;
            if (!scan.Walk(thread, ret, move))
            {
                ready = false;
                break;
            }
        }
        QueryPerformanceCounter(&stop);
    }
    if (!ready)
        ++scan.fallback;
    if (ready)
        t_physicalScan = &scan;
    // A competing collector can satisfy a blocking request while we
    // wait for gc_lock. Do not count this as a physical scan on this TLS.
    auto* heap = GCHeapUtilities::GetGCHeap();
    unsigned gcBefore = heap->GetGcCount();
    heap->GarbageCollect(generation, lowMemory, mode);
    unsigned cycles = heap->GetGcCount() - gcBefore;
    if (ready)
        t_physicalScan = nullptr;
    thread->EnablePreemptiveMode();

    if (ready && frequency.QuadPart > 0)
        fprintf(stderr, "LLVMWALK frames=%u slots=%u count=%u ticks=%lld frequency=%lld\n",
                scan.frameCount, scan.rootCount, Repeats, stop.QuadPart - start.QuadPart, frequency.QuadPart);

    for (unsigned f = 0; f < scan.frameCount; ++f)
        if (scan.frames[f].independent
#ifdef LLVM_NATIVE_FRAMES
            && (!scan.precise || scan.locals.Find(scan.frames[f].method, true))
#endif
            )
            fprintf(stderr, "LLVMLOCAL rva=%u updated=%u\n",
                    static_cast<unsigned>(scan.frames[f].method - uintptr_t(&__ImageBase)), scan.frames[f].updated);

    fprintf(stderr, "LLVMGC mode=%u frames=%u paired=%u physical=%u shadow=%u matched=%u shadowOnly=%u "
                    "promotions=%u relocations=%u reported=%u mirrors=%u moved=%u copied=%u "
                    "distinct=%u seen=%u fallback=%u missRva=%u registrations=%u registeredSlots=%u "
                    "localFrames=%u localLive=%u localReported=%u localMoved=%u homeMoved=%u localPins=%u cycles=%u anchorMiss=%u pinnedRva=%u sharedPins=%u"
#ifdef LLVM_NATIVE_FRAMES
                    " precise=%u typedSlots=%u explicitPins=%u reentries=%u refusal=%u regSeen=%u regLive=%u regMoved=%u derivedRegMoves=%u"
#endif
                    "\n",
            move ? 2 : 1, scan.frameCount, scan.paired, scan.physical, scan.shadow, scan.matched, scan.shadowOnly,
            scan.promotions, scan.relocations, scan.reported, scan.mirrorCount, scan.moved, scan.copied, scan.distinct, scan.seen, scan.fallback, scan.firstMiss,
            scan.registrations, scan.registeredSlots, scan.localFrames, scan.localLive, scan.localReported,
            scan.localMoved, scan.homeMoved, scan.localPins, cycles, scan.anchorMiss, scan.firstPinned, scan.sharedPins
#ifdef LLVM_NATIVE_FRAMES
            , scan.precise, scan.typedSlots, scan.explicitPins, scan.reentries, scan.refusal, scan.regSeen, scan.regLive, scan.regMoved, scan.derivedMoves
#endif
            );
}
