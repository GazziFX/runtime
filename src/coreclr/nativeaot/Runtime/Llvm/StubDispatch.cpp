// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "CommonTypes.h"
#include "CommonMacros.h"
#include "daccess.h"
#include "rhbinder.h"
#include "MethodTable.h"
#include "ObjectLayout.h"
#include "volatile.h"

//
// Resolve the target without assuming its signature. WASM calls it at the use site.
// Native LLVM can generate a typed dispatch stub for a known cell and use this
// resolver on a cache miss. Generic virtual methods also use the resolver directly.
//

// Keep in sync with the managed "System.Runtime.DispatchCell".
struct DispatchCell
{
    MethodTable* m_pMethodTable; // The type of the object that "m_pCode" was resolved for (the monomorphic case).
    PCODE m_pCode;
};

// Looks up the dispatch cache and, on a miss, resolves the target and updates the cell / cache.
#ifdef LLVM_NATIVE_FRAMES
extern "C" PCODE F_CALL_CONV RhpResolveInterfaceMethod(Object* pObject, DispatchCell* pCell);
#else
extern "C" PCODE F_CALL_CONV RhpResolveInterfaceMethod(void* pShadowStack, Object* pObject, DispatchCell* pCell);
#endif

// The cache of "System.Runtime.CachedInterfaceDispatch": a "GenericCache<Key, nint>" registered by
// "RhpRegisterDispatchCache". Probing it here, as the assembly stubs of the other platforms do, spares sites that
// see several types the cost of the managed resolver. Keep in sync with the managed "GenericCache.TryGet".
// The pointer-sized fields are naturally aligned, which matches the managed layout on 32-bit and 64-bit targets.
struct DispatchCacheEntry
{
    uint32_t m_version;
    DispatchCell* m_pCell;
    MethodTable* m_pMethodTable;
    PCODE m_pCode;
};

struct DispatchCacheTable
{
    MethodTable* m_pArrayType;
    uint32_t m_length;
    DispatchCacheEntry m_entries[1]; // The first entry only holds the hash shift in its first byte.
};

static_assert(sizeof(DispatchCacheEntry) == 4 * sizeof(void*), "Unexpected managed 'GenericCache.Entry' size");
static_assert(offsetof(DispatchCacheEntry, m_pCode) == 3 * sizeof(void*), "Unexpected managed 'GenericCache.Entry' layout");
static_assert(offsetof(DispatchCacheTable, m_length) == sizeof(void*), "Unexpected managed array layout");
static_assert(offsetof(DispatchCacheTable, m_entries) == 2 * sizeof(void*), "Unexpected managed array layout");

extern "C" DispatchCacheTable** g_pDispatchCache;

static PCODE ProbeDispatchCache(Object* pObject, DispatchCell* pCell)
{
    DispatchCacheTable** ppCache = g_pDispatchCache;
    if (ppCache == nullptr)
    {
        return NULL;
    }

    DispatchCacheTable* pTable = *ppCache;
    MethodTable* pType = pObject->GetMethodTable();

    // The managed "Key.GetHashCode" and "GenericCache.HashToBucket".
    uintptr_t cell = (uintptr_t)pCell;
    uintptr_t context = (cell << 16) | (cell >> (sizeof(uintptr_t) * 8 - 16));
    uintptr_t key = context ^ (uintptr_t)pType;
#ifdef HOST_64BIT
    int32_t hash = (int32_t)key ^ (int32_t)(key >> 32);
    const uintptr_t HashMultiplier = 11400714819323198485ull;
#else
    int32_t hash = (int32_t)key;
    const uintptr_t HashMultiplier = 2654435769u;
#endif
    uint8_t hashShift = *(uint8_t*)&pTable->m_entries[0];
    uint32_t index = (uint32_t)(((uintptr_t)(intptr_t)hash * HashMultiplier) >> hashShift);
    uint32_t mask = pTable->m_length - 2;

    for (uint32_t i = 0; i < 8;)
    {
        DispatchCacheEntry* pEntry = &pTable->m_entries[index + 1];

        // The version is odd while the entry is being written. Zero marks the end of a probe sequence.
        uint32_t version = VolatileLoad(&pEntry->m_version);
        if ((version & 1) == 0)
        {
            if ((pEntry->m_pCell == pCell) && (pEntry->m_pMethodTable == pType))
            {
                PCODE pCode = VolatileLoad(&pEntry->m_pCode);
                return (pEntry->m_version == version) ? pCode : NULL;
            }
        }

        if (version == 0)
        {
            break;
        }

        i++;
        index = (index + i) & mask;
    }

    return NULL;
}

FCIMPL2(PCODE, RhpResolveInterfaceDispatch, Object* pObject, DispatchCell* pCell)
{
    ASSERT(pObject != nullptr);

    // The managed side publishes the code before the type; reading the type first thus guarantees that the
    // code observed after a successful comparison is the one that belongs to it.
    MethodTable* pCachedType = VolatileLoad(&pCell->m_pMethodTable);
    if (pCachedType == pObject->GetMethodTable())
    {
        return pCell->m_pCode;
    }

    PCODE pCachedCode = ProbeDispatchCache(pObject, pCell);
    if (pCachedCode != NULL)
    {
        return pCachedCode;
    }

#ifdef LLVM_NATIVE_FRAMES
    return RhpResolveInterfaceMethod(pObject, pCell);
#else
    return RhpResolveInterfaceMethod(pShadowStack, pObject, pCell);
#endif
}
FCIMPLEND

// The helper used for resolving the targets of generic virtual methods (CORINFO_HELP_GVMLOOKUP_FOR_SLOT).
#ifdef _MSC_VER
// NAOT-LLVM: MSVC does not support symbol aliases; let the linker substitute the resolver instead.
#ifdef HOST_X86
#pragma comment(linker, "/alternatename:_RhpDispatchResolve=_RhpResolveInterfaceDispatch")
#else
#pragma comment(linker, "/alternatename:RhpDispatchResolve=RhpResolveInterfaceDispatch")
#endif
#else
extern "C" PCODE RhpDispatchResolve(void*, Object*, DispatchCell*) __attribute__((alias ("RhpResolveInterfaceDispatch")));
#endif
