// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//
// WASM cannot create code at run time, and the caller and callee signatures must match. The thunks are therefore
// compiled ahead of time, in fixed-size pools, one pool for each thunk target (see "LlvmThunkPoolNode" in the
// compiler). A thunk stores the context of its slot with "RhpSetThunkContext" and calls the target, which reads
// it back with "RhGetCurrentThunkContext", just like on other targets. The differences are that allocating a thunk
// requires the target up front, and that it fails once the pool of that target is exhausted.
//

using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;

using Internal.Runtime;
using Internal.Runtime.Augments;
using Internal.Runtime.CompilerHelpers;

namespace System.Runtime
{
    internal sealed unsafe class ThunksHeap
    {
        // Pools are global, as they are a static resource, but each heap tracks the thunks it allocated.
        private static readonly Lock s_lock = new Lock(useTrivialWaits: true);
        private static Dictionary<IntPtr, ThunkPool>? s_poolsByTarget;

        private readonly Dictionary<IntPtr, (ThunkPool Pool, int Index)> _allocatedThunks = new Dictionary<IntPtr, (ThunkPool Pool, int Index)>();

        private ThunksHeap()
        {
        }

#pragma warning disable IDE0060 // Remove unused parameter
        public static ThunksHeap CreateThunksHeap(IntPtr commonStubAddress)
        {
            // The thunks call their targets directly; there is no common stub.
            return new ThunksHeap();
        }
#pragma warning restore IDE0060

        /// <summary>
        /// Returns whether thunks with the given target can be allocated.
        /// </summary>
        public static bool IsThunkTarget(IntPtr target)
        {
            using (s_lock.EnterScope())
            {
                return GetPools().ContainsKey(target);
            }
        }

#pragma warning disable CA1822 // Mark members as static
        public IntPtr AllocateThunk()
        {
            // The thunk address depends on the target, which is not known yet. Use the overloads below.
            throw new PlatformNotSupportedException();
        }
#pragma warning restore CA1822

        /// <summary>
        /// Allocates the thunk for <see cref="Marshal.GetFunctionPointerForDelegate(Delegate)"/>.
        /// </summary>
        public static IntPtr AllocateThunk(object thunksHeap, Delegate del)
        {
            IntPtr target = RuntimeInteropData.GetDelegateMarshallingStub(
                new RuntimeTypeHandle(del.GetMethodTable()), del.TryGetOpenStaticFunctionPointer() != IntPtr.Zero);
            return ((ThunksHeap)thunksHeap).AllocateThunk(target);
        }

        public static IntPtr AllocateThunk(object thunksHeap, IntPtr target)
        {
            return ((ThunksHeap)thunksHeap).AllocateThunk(target);
        }

        /// <summary>
        /// Used by IDynamicInterfaceCastable dispatch. WASM function pointers are table indices and cannot carry the
        /// "RequiresInstantiatingThunkFlag" flag, so the generic context is always reported. The targets that need it
        /// are exactly the ones the compiler generated thunk pools for.
        /// </summary>
        public static MethodTable* GetGenericContextForDynamicInterfaceDispatch(IntPtr target, MethodTable* genericContext)
        {
            return genericContext != null && IsThunkTarget(target) ? genericContext : null;
        }

        public IntPtr AllocateThunk(IntPtr target)
        {
            using (s_lock.EnterScope())
            {
                if (!GetPools().TryGetValue(target, out ThunkPool? pool))
                {
                    // The compiler did not generate a pool for this target.
                    throw new PlatformNotSupportedException();
                }

                if (!pool.TryAllocate(out int index))
                {
                    throw new OutOfMemoryException(
                        $"All {pool.Count} WebAssembly thunks for this target are in use. WebAssembly thunks are compiled ahead of time and their number is fixed. " +
                        "Thunks of marshalled delegates are released once the delegates are garbage collected.");
                }

                IntPtr thunk = pool.GetThunk(index);
                try
                {
                    _allocatedThunks.Add(thunk, (pool, index));
                }
                catch
                {
                    // NAOT-LLVM: the insert can run out of memory while resizing. Return the slot, or it would be lost for good.
                    pool.Free(index);
                    throw;
                }
                return thunk;
            }
        }

        public void FreeThunk(IntPtr thunkAddress)
        {
            using (s_lock.EnterScope())
            {
                if (!_allocatedThunks.Remove(thunkAddress, out (ThunkPool Pool, int Index) thunk))
                {
                    Environment.FailFast("Thunk not allocated from this heap.");
                }

                thunk.Pool.GetContext(thunk.Index) = IntPtr.Zero;
                thunk.Pool.Free(thunk.Index);
            }
        }

        public bool TryGetThunkData(IntPtr thunkAddress, out IntPtr context, out IntPtr target)
        {
            using (s_lock.EnterScope())
            {
                if (_allocatedThunks.TryGetValue(thunkAddress, out (ThunkPool Pool, int Index) thunk))
                {
                    context = thunk.Pool.GetContext(thunk.Index);
                    target = thunk.Pool.Target;
                    return true;
                }
            }

            context = IntPtr.Zero;
            target = IntPtr.Zero;
            return false;
        }

        public void SetThunkData(IntPtr thunkAddress, IntPtr context, IntPtr target)
        {
            using (s_lock.EnterScope())
            {
                if (!_allocatedThunks.TryGetValue(thunkAddress, out (ThunkPool Pool, int Index) thunk))
                {
                    Environment.FailFast("Thunk not allocated from this heap.");
                }

                // The target is fixed for a given thunk.
                Debug.Assert(thunk.Pool.Target == target);
                Volatile.Write(ref thunk.Pool.GetContext(thunk.Index), context);
            }
        }

        private static Dictionary<IntPtr, ThunkPool> GetPools()
        {
            Debug.Assert(s_lock.IsHeldByCurrentThread);

            if (s_poolsByTarget == null)
            {
                Dictionary<IntPtr, ThunkPool> pools = new Dictionary<IntPtr, ThunkPool>();
                foreach (TypeManagerHandle module in RuntimeAugments.GetLoadedModules())
                {
                    byte* pBlob;
                    uint cbBlob;
                    if (RuntimeImports.RhFindBlob(module, (uint)ReflectionMapBlob.BlobIdLlvmThunkPools, &pBlob, &cbBlob))
                    {
                        // Keep in sync with "LlvmThunkPoolDirectoryNode": nint Count; ThunkPool* Pools[Count].
                        nint poolCount = *(nint*)pBlob;
                        IntPtr** pPools = (IntPtr**)(pBlob + sizeof(nint));
                        for (nint i = 0; i < poolCount; i++)
                        {
                            ThunkPool pool = new ThunkPool(pPools[i]);
                            pools.TryAdd(pool.Target, pool);
                        }
                    }
                }

                s_poolsByTarget = pools;
            }

            return s_poolsByTarget;
        }

        private sealed class ThunkPool
        {
            // Keep in sync with "LlvmThunkPoolNode": nint Target; nint Count; nint Thunks[Count]; nint Contexts[Count].
            private const int HeaderSlotCount = 2;

            private readonly IntPtr* _pool;
            private readonly int[] _freeIndices;
            private int _freeCount;

            public ThunkPool(IntPtr* pool)
            {
                _pool = pool;
                Count = (int)pool[1];

                // Hand out the thunks in order, starting with the first one.
                _freeIndices = new int[Count];
                for (int i = 0; i < Count; i++)
                {
                    _freeIndices[i] = Count - 1 - i;
                }
                _freeCount = Count;
            }

            public int Count { get; }

            public IntPtr Target => _pool[0];

            public IntPtr GetThunk(int index) => _pool[HeaderSlotCount + index];

            public ref IntPtr GetContext(int index) => ref _pool[HeaderSlotCount + Count + index];

            public bool TryAllocate(out int index)
            {
                if (_freeCount == 0)
                {
                    index = -1;
                    return false;
                }

                index = _freeIndices[--_freeCount];
                return true;
            }

            public void Free(int index)
            {
                Debug.Assert(_freeCount < Count);
                _freeIndices[_freeCount++] = index;
            }
        }
    }
}
