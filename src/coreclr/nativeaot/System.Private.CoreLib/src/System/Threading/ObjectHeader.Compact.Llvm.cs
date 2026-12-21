// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Runtime;
using System.Runtime.CompilerServices;

namespace System.Threading
{
    // ILC detects this type in the input CoreLib. Require the matching offsets
    // at compile time, before any managed code can run against the wrong heap.
    internal static class CompactObjectHeaders
    {
        internal const bool Enabled = AsmOffsets.CompactObjectHeaders;
    }

    [EagerStaticClassConstruction]
    internal static class ObjectHeader
    {
        internal const int MASK_HASHCODE_INDEX = (1 << 26) - 1;

        // A dependent handle keeps the monitor alive only while its owner lives.
        // Hash-only entries need neither a Lock nor a finalizable cleanup object.
        private struct Entry
        {
            internal DependentHandle Owner;
            internal int Hash;
            internal int Next;
        }

        // Slot zero is the end of a chain. Cache indices, never strong references.
        private static readonly Lock s_gate = new Lock(useTrivialWaits: true);
        private static Entry[] s_entries = new Entry[17];
        private static int[] s_buckets = new int[16];
        private static readonly int[] s_cache = new int[8];
        private static int s_count;
        private static int s_epoch;

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static int AddressHash(object obj)
        {
            // Mix the aligned address so arrays of equally spaced objects spread out.
            uint address = (uint)Unsafe.As<object, nuint>(ref obj);
            uint mixed = unchecked((address >> 2) * 2654435761u);
            return (int)(mixed ^ (mixed >> 16));
        }

        // Called under s_gate. No allocation or user callbacks during reindexing.
        // A collection during the walk invalidates the epoch and forces a retry
        // before any miss can create a second entry for the same object.
        private static void Rebuild(int epoch)
        {
            Array.Clear(s_cache);
            Array.Clear(s_buckets);
            int live = 0;
            for (int i = 1; i <= s_count; i++)
            {
                ref Entry entry = ref s_entries[i];
                object? target = entry.Owner.Target;
                if (target == null)
                {
                    entry.Owner.Dispose();
                    continue;
                }
                int bucket = AddressHash(target) & (s_buckets.Length - 1);
                entry.Next = s_buckets[bucket];
                s_entries[++live] = entry;
                s_buckets[bucket] = live;
            }
            Array.Clear(s_entries, live + 1, s_count - live);
            s_count = live;
            s_epoch = epoch;
        }

        private static int Find(object obj)
        {
            while (true)
            {
                int hash = AddressHash(obj);
                ref int cached = ref s_cache[hash & (s_cache.Length - 1)];
                if (cached != 0 && ReferenceEquals(s_entries[cached].Owner.Target, obj))
                    return cached;

                for (int i = s_buckets[hash & (s_buckets.Length - 1)]; i != 0; i = s_entries[i].Next)
                {
                    if (ReferenceEquals(s_entries[i].Owner.Target, obj))
                        return cached = i;
                }

                // Gen0 count includes higher generations. Hits are always validated
                // against the handle, even after relocation or address reuse.
                int epoch = GC.CollectionCount(0);
                if (epoch == s_epoch)
                    return 0;
                Rebuild(epoch);
            }
        }

        // Indices never escape the gate. Allocate candidate arrays before publishing
        // either one, and recheck after allocation (including inline finalizers).
        private static ref Entry GetOrAdd(object obj)
        {
            int index;
            while ((index = Find(obj)) == 0)
            {
                if (s_count + 1 == s_entries.Length)
                {
                    int length = checked(s_buckets.Length * 2);
                    Entry[] entries = new Entry[length + 1];
                    int[] buckets = new int[length];
                    if (length <= s_buckets.Length)
                        continue;
                    Array.Copy(s_entries, entries, s_count + 1);
                    s_entries = entries;
                    s_buckets = buckets;
                    Rebuild(GC.CollectionCount(0));
                    continue;
                }

                var handle = new DependentHandle(obj, null);
                int hash = AddressHash(obj);
                ref int bucket = ref s_buckets[hash & (s_buckets.Length - 1)];
                index = ++s_count;
                s_entries[index] = new Entry { Owner = handle, Next = bucket };
                s_cache[hash & (s_cache.Length - 1)] = bucket = index;
                break;
            }
            return ref s_entries[index];
        }

        public static int GetHashCode(object o)
        {
            if (o == null)
                return 0;

            int hash = TryGetHashCode(o);
            if (hash != 0)
                return hash;

            // Random.Shared may initialize thread-local state. Do this before
            // taking a reference into a table which can grow during allocation.
            hash = RuntimeHelpers.GetNewHashCode() & MASK_HASHCODE_INDEX;
            using (s_gate.EnterScope())
            {
                ref Entry entry = ref GetOrAdd(o);
                if (entry.Hash == 0)
                    entry.Hash = hash == 0 ? 1 : hash;
                return entry.Hash;
            }
        }

        public static int TryGetHashCode(object o)
        {
            if (o == null)
                return 0;

            using (s_gate.EnterScope())
                return s_entries[Find(o)].Hash;
        }

        private static Lock? TryGetLock(object o)
        {
            using (s_gate.EnterScope())
            {
                int index = Find(o);
                Lock? result = index == 0 ? null : (Lock?)s_entries[index].Owner.Dependent;
                GC.KeepAlive(o);
                return result;
            }
        }

        public static Lock GetLockObject(object o)
        {
            Lock? existing = TryGetLock(o);
            if (existing != null)
                return existing;

            var candidate = new Lock();
            candidate.InitializeForMonitor(0, 0);
            using (s_gate.EnterScope())
            {
                ref Entry entry = ref GetOrAdd(o);
                if (entry.Owner.Dependent is Lock winner)
                    return winner;
#pragma warning disable CS9216 // Store the monitor as handle data. It is never locked as an object.
                entry.Owner.Dependent = candidate;
#pragma warning restore CS9216
                GC.KeepAlive(o);
                return candidate;
            }
        }

        public static bool TryAcquireThinLock(object obj, int millisecondsTimeout = 0) =>
            GetLockObject(obj).TryEnter_Outlined(millisecondsTimeout);

        public static void AcquireThinLock(object obj) => TryAcquireThinLock(obj, Timeout.Infinite);

        public static void Release(object obj) =>
            (TryGetLock(obj) ?? throw new SynchronizationLockException()).Exit();

        public static bool IsAcquired(object obj) => TryGetLock(obj)?.IsHeldByCurrentThread ?? false;
    }
}
