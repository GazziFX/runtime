// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Diagnostics for the conservative scan of the shadow stack, enabled with DOTNET_WasmGcRootStats=1.
// For each GC it classifies the words of the shadow stack: how many lie in the GC heap range, how
// many of those point at the start of an object, into an object, or at no object at all, and how
// many distinct objects (and bytes) of the condemned generations end up pinned. The totals are
// printed to stderr when the process exits.

#include <cstdio>
#include <cstdlib>

#include "common.h"
#include "gcenv.h"
#include "gcheaputilities.h"
#include "GcRootStats.h"

namespace
{
    struct RootStats
    {
        uint64_t Scans;
        uint64_t Words;
        uint64_t WordsInHeapRange;
        uint64_t ObjectStarts;
        uint64_t InteriorPointers;
        uint64_t NoObject;
        uint64_t PinnedObjects;          // Distinct objects of the condemned generations, summed over scans.
        uint64_t PinnedBytes;
        uint64_t MaxPinnedObjectsPerScan;
        uint64_t MaxShadowStackBytes;
    };

    RootStats s_stats;
    bool s_registeredExit;

    // A small open-addressing set of the objects seen in the current scan, to count each pinned object once.
    const uint32_t SeenCapacity = 16384;
    Object* s_seen[SeenCapacity];

    bool AddSeen(Object* obj)
    {
        uint32_t hash = (uint32_t)((size_t)obj >> 3) * 2654435761u;
        for (uint32_t i = 0; i < SeenCapacity; i++)
        {
            uint32_t index = (hash + i) & (SeenCapacity - 1);
            if (s_seen[index] == obj)
            {
                return false;
            }
            if (s_seen[index] == nullptr)
            {
                s_seen[index] = obj;
                return true;
            }
        }
        return false; // Full: stop counting rather than fail.
    }

    void PrintStats()
    {
        fprintf(stderr,
            "GCROOTSTATS scans=%llu words=%llu in_heap_range=%llu object_starts=%llu interior=%llu no_object=%llu "
            "pinned_objects=%llu pinned_kb=%llu max_pinned_per_scan=%llu max_shadow_stack_kb=%llu\n",
            (unsigned long long)s_stats.Scans, (unsigned long long)s_stats.Words,
            (unsigned long long)s_stats.WordsInHeapRange, (unsigned long long)s_stats.ObjectStarts,
            (unsigned long long)s_stats.InteriorPointers, (unsigned long long)s_stats.NoObject,
            (unsigned long long)s_stats.PinnedObjects, (unsigned long long)(s_stats.PinnedBytes / 1024),
            (unsigned long long)s_stats.MaxPinnedObjectsPerScan, (unsigned long long)(s_stats.MaxShadowStackBytes / 1024));
    }
}

void WasmGcRootStats_RecordRange(PTR_OBJECTREF pLowerBound, PTR_OBJECTREF pUpperBound, ScanContext* pScanContext)
{
    if (!pScanContext->promotion)
    {
        return;
    }

    if (!s_registeredExit)
    {
        s_registeredExit = true;
        atexit(PrintStats);
    }

    IGCHeap* pHeap = GCHeapUtilities::GetGCHeap();
    unsigned condemned = pHeap->GetCondemnedGeneration();
    memset(s_seen, 0, sizeof(s_seen));
    uint64_t pinnedThisScan = 0;

    s_stats.Scans++;
    size_t stackBytes = (size_t)pUpperBound - (size_t)pLowerBound;
    if (stackBytes > s_stats.MaxShadowStackBytes)
    {
        s_stats.MaxShadowStackBytes = stackBytes;
    }

    for (PTR_OBJECTREF pSlot = pLowerBound; pSlot < pUpperBound; pSlot++)
    {
        s_stats.Words++;
        uint8_t* value = (uint8_t*)*pSlot;
        if ((value < g_lowest_address) || (value > g_highest_address))
        {
            continue;
        }
        s_stats.WordsInHeapRange++;

        Object* obj = pHeap->GetContainingObject(value, false);
        if (obj == nullptr)
        {
            s_stats.NoObject++;
            continue;
        }
        if ((uint8_t*)obj == value)
        {
            s_stats.ObjectStarts++;
        }
        else
        {
            s_stats.InteriorPointers++;
        }

        if ((pHeap->WhichGeneration(obj) <= condemned) && AddSeen(obj))
        {
            pinnedThisScan++;
            s_stats.PinnedBytes += obj->GetSize();
        }
    }

    s_stats.PinnedObjects += pinnedThisScan;
    if (pinnedThisScan > s_stats.MaxPinnedObjectsPerScan)
    {
        s_stats.MaxPinnedObjectsPerScan = pinnedThisScan;
    }
}
