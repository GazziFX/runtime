// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Experimental Win64 workstation GC bridge for blocking collections.
// Included in thread.cpp after ShadowStackGc.inl. Never allocate, log, take a
// lock or call an OS unwinder in the root callback.
#include <cstdio>
#include <new>
#include "CompactGcInfo.h"

namespace
{
    // The test image must explicitly opt in each audited method by address.
    // Unknown methods, including frames with a fixed local, keep their pins.
    struct PhysicalMaps
    {
        MapBytes maps, approved;
        bool indexed = false;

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
        bool Lookup(uintptr_t pc, Site& site) const
        {
            if (indexed)
            {
                uintptr_t base = reinterpret_cast<uintptr_t>(&__ImageBase);
                if (pc - base > UINT32_MAX ||
                    !LlvmGcInfo::Lookup(maps.data, maps.size, static_cast<uint32_t>(pc - base), site.record))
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
        };
        struct Root
        {
            PTR_OBJECTREF slot;
            bool matched, seen, live;
        };
        struct Mirror
        {
            PTR_OBJECTREF shadow;
            PTR_OBJECTREF physical;
        };

        WalkStorage<Frame, 16> frames;
        WalkStorage<Root, 64> roots;
        WalkStorage<Mirror, 64> mirrors;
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

        NOINLINE bool Walk(Thread* thread, uintptr_t* ret, bool allow, uintptr_t transitionPC = 0)
        {
            target = thread;
            PhysicalMaps tables;
            tables.maps.Find(".llvgc");
            tables.indexed = tables.maps.data != nullptr;
            if (!tables.indexed)
                tables.maps.Find(".llvm_st");
            // Legacy allowlists were audited only for explicit GC_Collect.
            if (!suspended)
                tables.approved.Find(".llvmmv");
            void* low;
            void* high;
            thread->GetStackBounds(&low, &high);
            if (transitionPC)
            {
                // RhpPInvoke has already returned. Its former slot belongs
                // to the native callee now. Never read or rewrite that slot,
                // nor use the captured PC to relocate the transition frame.
                // Only cross a fixed frame with no live statepoint spills.
                PhysicalMaps::Site site;
                uintptr_t rsp = uintptr_t(ret) + sizeof(uintptr_t);
                if (!thread->IsWithinStackBounds(ret) || (rsp & 15) ||
                    !tables.Lookup(transitionPC, site) || site.count ||
                    uintptr_t(high) - rsp <= site.frameSize)
                    return false;
                ret = reinterpret_cast<uintptr_t*>(rsp + site.frameSize);
            }
            while (thread->IsWithinStackBounds(ret))
            {
                PhysicalMaps::Site site;
                if (!tables.Lookup(*ret, site))
                    break;
                auto* rsp = reinterpret_cast<uint8_t*>(ret + 1);
                if ((uintptr_t(rsp) & 15) != 0 ||
                    size_t(reinterpret_cast<uint8_t*>(high) - rsp) <= site.frameSize)
                    return false;
                unsigned first = rootCount;
                uint32_t derived = 0;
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
                        if (tables.maps.Read<uint8_t>(loc) != 3 || (width != 8 && width != 16) ||
                            tables.maps.Read<uint16_t>(loc+4) != 7 || offset < 32 || (offset & 7) ||
                            offset > site.frameSize - width)
                            return false;
                    }
                    // LGC1 already expands an SLP pair into scalar slots.
                    // Plain StackMaps still describe the entire vector.
                    for (uint32_t lane = 0; lane < width; lane += 8)
                    {
                        auto slot = reinterpret_cast<PTR_OBJECTREF>(rsp + offset + lane);
                        unsigned i = first;
                        while (i < rootCount && roots[i].slot != slot)
                            ++i;
                        if (i == rootCount)
                        {
                            if (!roots.Ensure(size_t(rootCount) + 1, rootCount))
                                return false;
                            roots[rootCount++] = {slot, false, false, false};
                        }
                    }
                }
                auto* entry = locals.Find(site.method, true);
                auto count = entry ? static_cast<unsigned>(entry->count) : 0;
                if (count > rootCount - first)
                    return false;
                for (unsigned i = 1; i < count; ++i)
                    if (roots[first + i].slot != roots[first].slot + i)
                        return false;
                if (!frames.Ensure(size_t(frameCount) + 1, frameCount))
                    return false;
                frames[frameCount++] = {site.method, first, rootCount, entry || tables.IsApproved(site.method), entry != nullptr, count, 0};
                ret = reinterpret_cast<uintptr_t*>(rsp + site.frameSize);
            }
            // Legacy methods can mirror several aliases of one physical root.
            // Their total cannot exceed the active shadow stack's word count.
            if (allow && tables.approved.size)
            {
                auto bottom = reinterpret_cast<uintptr_t>(thread->GetShadowStackBottom());
                auto top = reinterpret_cast<uintptr_t>(anchor);
                if (top < bottom || !mirrors.Ensure((top - bottom) / sizeof(void*), 0))
                    return false;
            }
            enableMoves = allow;
            return frameCount != 0;
        }

        static bool InHeap(PTR_OBJECTREF slot)
        {
            auto* value = reinterpret_cast<uint8_t*>(*slot);
            return value >= g_lowest_address && value <= g_highest_address;
        }

        void Promote(PTR_OBJECTREF bottom, PTR_OBJECTREF top, ScanFunc* fn, ScanContext* sc)
        {
            ++promotions;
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
                        if (frames[f].independent)
                        {
                            ++frames[f].updated;
                            ++localMoved;
                            homeMoved += i - frames[f].first < frames[f].locals;
                        }
                    }
                }
            }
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
        }
        if (a.top != thread->GetShadowStackTop(thread->GetTransitionFrame()) ||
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
        state->scan.anchor = (PTR_OBJECTREF)a.top;
        state->active = state->scan.Walk(thread, a.slot, mode == 2, a.kind == LlvmGcAnchor::Native ? a.pc : 0);
        stats.skipped += !state->active;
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
            "spillPins=%u qcall=%u ownerScans=%u ownerRoots=%u ownerMoved=%u poll=%u pollReloc=%u pollRoots=%u pollMoved=%u "
            "native=%u nativeReloc=%u nativeRoots=%u nativeMoved=%u "
            "alloc=%u allocReloc=%u allocRoots=%u allocMoved=%u stress=%u stressReloc=%u stressRoots=%u stressMoved=%u\n",
            s.mode, s.owner, s.foreign, s.foreignMoved, s.skipped, s.fallback, s.mismatch, s.frames, s.pins,
            s.spillPins, s.qcall, s.ownerScans, s.ownerRoots, s.ownerMoved, s.scans[1], s.relocated[1], s.reported[1], s.moved[1],
            s.scans[2], s.relocated[2], s.reported[2], s.moved[2],
            s.scans[3], s.relocated[3], s.reported[3], s.moved[3], s.scans[4], s.relocated[4], s.reported[4], s.moved[4]);
}

NOINLINE void LlvmCollectWithMaps(Thread* thread, uintptr_t* ret, unsigned generation,
                                  unsigned mode, UInt32_BOOL lowMemory, bool move)
{
    uint64_t benchmark = 0;
    RhConfig::Environment::TryGetIntegerValue("LlvmGcWalkBenchmark", &benchmark);
    LARGE_INTEGER start{}, stop{}, frequency{};
    constexpr unsigned Repeats = 32;
    PhysicalScan scan;
    scan.anchor = (PTR_OBJECTREF)thread->GetShadowStackTop(thread->GetCurrentTransitionFrame_Llvm());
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
        if (scan.frames[f].independent)
            fprintf(stderr, "LLVMLOCAL rva=%u updated=%u\n",
                    static_cast<unsigned>(scan.frames[f].method - uintptr_t(&__ImageBase)), scan.frames[f].updated);

    fprintf(stderr, "LLVMGC mode=%u frames=%u paired=%u physical=%u shadow=%u matched=%u shadowOnly=%u "
                    "promotions=%u relocations=%u reported=%u mirrors=%u moved=%u copied=%u "
                    "distinct=%u seen=%u fallback=%u missRva=%u registrations=%u registeredSlots=%u "
                    "localFrames=%u localLive=%u localReported=%u localMoved=%u homeMoved=%u localPins=%u cycles=%u anchorMiss=%u pinnedRva=%u sharedPins=%u\n",
            move ? 2 : 1, scan.frameCount, scan.paired, scan.physical, scan.shadow, scan.matched, scan.shadowOnly,
            scan.promotions, scan.relocations, scan.reported, scan.mirrorCount, scan.moved, scan.copied, scan.distinct, scan.seen, scan.fallback, scan.firstMiss,
            scan.registrations, scan.registeredSlots, scan.localFrames, scan.localLive, scan.localReported,
            scan.localMoved, scan.homeMoved, scan.localPins, cycles, scan.anchorMiss, scan.firstPinned, scan.sharedPins);
}
