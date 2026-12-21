// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//
// Unmanaged portion of finalization implementation for a single-threaded environment.
// Finalizers run after a GC, at the allocation which triggered it, on an explicit wait for them,
// or, for a host with an event loop, when that host gets to them ("RhSetFinalizationScheduler").
//
#include "common.h"
#include "gcenv.h"
#include "gcheaputilities.h"

#include "thread.h"
#include "threadstore.h"
#include "threadstore.inl"
#include "thread.inl"

// Set when we have finalizable objects in the queue. Used for quick early outs.
bool g_FinalizationRequestPending = false;
static bool g_FinalizationInProgress = false;

// Set by a host which runs the finalizers from its event loop. Finalizers that run in the middle of
// arbitrary managed code can break such a host, e. g. by releasing an object that is being marshalled.
static void (*g_pScheduleFinalization)() = nullptr;

// Finalizer method implemented by the managed runtime.
extern "C" void RhpProcessFinalizersAndReturn();

static void ProcessFinalizers()
{
    // Must be called in preemptive mode as "RhpProcessFinalizersAndReturn" RPIs back into managed.
    ASSERT(!ThreadStore::GetCurrentThread()->IsCurrentThreadInCooperativeMode());

    // Recursive wait on finalization is a no-op.
    if (!g_FinalizationInProgress)
    {
        g_FinalizationInProgress = true;

        // Run the work items of the GC first, like the finalizer thread of other targets, e. g. the
        // callback of "GC.RegisterNoGCRegionCallback".
        FinalizerWorkItem* pWork = GCHeapUtilities::GetGCHeap()->GetExtraWorkForFinalization();
        while (pWork != nullptr)
        {
            FinalizerWorkItem* pNext = pWork->next;
            pWork->callback(pWork);
            pWork = pNext;
        }

        RhpProcessFinalizersAndReturn();

        // Note that managed code from above may have added new objects into the queue (via, e. g.,
        // "GC.ReRegisterForFinalize"). Let them wait for the next 'top-level' GC cycle. Restarting
        // now could lead to an infinite loop with "self-rearming" finalizers.
        g_FinalizationRequestPending = false;
        g_FinalizationInProgress = false;
    }
}

void FinalizeFinalizableObjects()
{
    if (g_FinalizationRequestPending && !g_FinalizationInProgress)
    {
        if (g_pScheduleFinalization != nullptr)
        {
            // The host calls "RhWaitForPendingFinalizers" when it is time.
            g_FinalizationRequestPending = false;
            g_pScheduleFinalization();
            return;
        }

        ProcessFinalizers();
    }
}

EXTERN_C void QCALLTYPE RhSetFinalizationScheduler(void (*pScheduleFinalization)())
{
    g_pScheduleFinalization = pScheduleFinalization;
}

bool RhInitializeFinalization()
{
    return true;
}

// This method is called at the end of GC in case finalizable objects were present.
void RhEnableFinalization()
{
    g_FinalizationRequestPending = true;
}

EXTERN_C void QCALLTYPE RhWaitForPendingFinalizers(UInt32_BOOL allowReentrantWait)
{
    // Not conditional on a pending request: a scheduled one is no longer marked as pending.
    ProcessFinalizers();
}

// Fetch next object which needs finalization or return null if we've reached the end of the list.
FCIMPL0 (OBJECTREF, RhpGetNextFinalizableObject)
{
    while (true)
    {
        // Get the next finalizable object. If we get back NULL we've reached the end of the list.
        OBJECTREF refNext = GCHeapUtilities::GetGCHeap()->GetNextFinalizable();
        if (refNext == NULL)
            return NULL;

        // The queue may contain objects which have been marked as finalized already (via GC.SuppressFinalize()
        // for instance). Skip finalization for these but reset the flag so that the object can be put back on
        // the list with RegisterForFinalization().
        if (refNext->GetHeader()->GetBits() & BIT_SBLK_FINALIZER_RUN)
        {
            refNext->GetHeader()->ClrBit(BIT_SBLK_FINALIZER_RUN);
            continue;
        }

        // We've found the first finalizable object, return it to the caller.
        return refNext;
    }
}
FCIMPLEND
