// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Intrinsics;
using System.Threading;
using Xunit;

// When a thread-local object is stored where other threads can see it, the write barrier calls into the GC to escape
// everything reachable from the object. That must not change the registers that the code around the barrier relies on.
public static class WriteBarrierEscape
{
    private const int LiveValueCount = 32;
    private const int Rounds = 5;
    private const int MaxRegionAttempts = 100_000;

    public static bool IsSatori =>
        GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? value) && value is true;

    public enum ObjectKind
    {
        Leaf,
        ManyChildren,
        ArrayOfStructs,
        LargeArray,
    }

    private struct Entry
    {
        public long Padding0;
        public object? First;
        public long Padding1;
        public object? Second;
    }

    private sealed class Node
    {
        public object? Child0, Child1, Child2, Child3, Child4, Child5, Child6, Child7, Child8, Child9, Child10, Child11;
    }

    private sealed class Holder
    {
        public object? First;
        public object? Second;
    }

    [ConditionalTheory(typeof(WriteBarrierEscape), nameof(IsSatori))]
    [InlineData(ObjectKind.Leaf, 16)]
    [InlineData(ObjectKind.ManyChildren, 16)]
    [InlineData(ObjectKind.ArrayOfStructs, 16)]
    [InlineData(ObjectKind.LargeArray, 16)]
    // These arrays take 640 KB. Once 512 KB escape, the barrier stops tracking escapes in the region.
    [InlineData(ObjectKind.LargeArray, 40)]
    public static void EscapingStoresPreserveLiveValues(ObjectKind kind, int count)
    {
        // After a GC the holder is not thread-local, thus an object escapes when stored there.
        var holder = new Holder();
        GC.Collect();

        for (int i = 0; i < Rounds; i++)
        {
            StoreAndVerify<long>(holder, kind, count);
            StoreAndVerify<double>(holder, kind, count);
            StoreAndVerify<Vector128<long>>(holder, kind, count);
            StoreAndVerify<Vector256<long>>(holder, kind, count);
            StoreAndVerify<Vector512<long>>(holder, kind, count);
        }
    }

    [ConditionalTheory(typeof(WriteBarrierEscape), nameof(IsSatori))]
    [InlineData(ObjectKind.Leaf)]
    [InlineData(ObjectKind.ManyChildren)]
    public static void EscapingExchangesStoreAndReturnCorrectValues(ObjectKind kind)
    {
        var holder = new Holder();
        GC.Collect();

        object? previous = null;
        for (int i = 0; i < Rounds; i++)
        {
            foreach (Entry entry in CreateThreadLocalEntries(kind, 16))
            {
                Assert.Same(previous, Interlocked.Exchange(ref holder.First, entry.First));
                Assert.Same(entry.First, holder.First);

                Assert.Same(entry.First, Interlocked.CompareExchange(ref holder.First, entry.Second, entry.First));
                Assert.Same(entry.Second, holder.First);
                previous = entry.Second;
            }
        }
    }

    private static void StoreAndVerify<T>(Holder holder, ObjectKind kind, int count)
        where T : struct
    {
        var values = new T[LiveValueCount];
        var results = new T[LiveValueCount];
        new Random(42).NextBytes(MemoryMarshal.AsBytes(values.AsSpan()));

        Entry[] entries = CreateThreadLocalEntries(kind, count);
        StoreWithLiveValues(holder, ref holder.Second, entries, values, results);

        Assert.True(
            MemoryMarshal.AsBytes(values.AsSpan()).SequenceEqual(MemoryMarshal.AsBytes(results.AsSpan())),
            $"The live values of type {typeof(T)} have changed.");
        Assert.Same(entries[^1].First, holder.First);
        Assert.Same(entries[^1].Second, holder.Second);
    }

    [MethodImpl(MethodImplOptions.NoInlining | MethodImplOptions.AggressiveOptimization)]
    private static void StoreWithLiveValues<T>(Holder holder, ref object? second, Entry[] entries, T[] values, T[] results)
        where T : struct
    {
        T v0 = values[0], v1 = values[1], v2 = values[2], v3 = values[3];
        T v4 = values[4], v5 = values[5], v6 = values[6], v7 = values[7];
        T v8 = values[8], v9 = values[9], v10 = values[10], v11 = values[11];
        T v12 = values[12], v13 = values[13], v14 = values[14], v15 = values[15];
        T v16 = values[16], v17 = values[17], v18 = values[18], v19 = values[19];
        T v20 = values[20], v21 = values[21], v22 = values[22], v23 = values[23];
        T v24 = values[24], v25 = values[25], v26 = values[26], v27 = values[27];
        T v28 = values[28], v29 = values[29], v30 = values[30], v31 = values[31];

        // Only write barriers are called here, unchecked and checked, thus the JIT keeps the values in registers.
        for (int i = 0; i < entries.Length; i++)
        {
            holder.First = entries[i].First;
            second = entries[i].Second;
        }

        results[0] = v0; results[1] = v1; results[2] = v2; results[3] = v3;
        results[4] = v4; results[5] = v5; results[6] = v6; results[7] = v7;
        results[8] = v8; results[9] = v9; results[10] = v10; results[11] = v11;
        results[12] = v12; results[13] = v13; results[14] = v14; results[15] = v15;
        results[16] = v16; results[17] = v17; results[18] = v18; results[19] = v19;
        results[20] = v20; results[21] = v21; results[22] = v22; results[23] = v23;
        results[24] = v24; results[25] = v25; results[26] = v26; results[27] = v27;
        results[28] = v28; results[29] = v29; results[30] = v30; results[31] = v31;
    }

    // Creates the objects in a region where the current thread tracks escapes. The GC reports such objects as gen0.
    private static Entry[] CreateThreadLocalEntries(ObjectKind kind, int count)
    {
        for (int i = 0; i < MaxRegionAttempts; i++)
        {
            // The thread may need to allocate more and faster to get such a region.
            if (GC.GetGeneration(new byte[4096]) != 0)
            {
                continue;
            }

            // If the region runs out of space, the thread continues in another one, and what is in the old one is not gen0.
            Entry[] entries = CreateEntries(kind, count);
            if (GC.GetGeneration(entries) == 0 && GC.GetGeneration(entries[^1].Second!) == 0)
            {
                return entries;
            }
        }

        throw new InvalidOperationException("Could not create thread-local objects.");
    }

    private static Entry[] CreateEntries(ObjectKind kind, int count)
    {
        var entries = new Entry[count];
        for (int i = 0; i < entries.Length; i++)
        {
            entries[i].First = CreateObject(kind);
            entries[i].Second = CreateObject(kind);
        }

        return entries;
    }

    private static object CreateObject(ObjectKind kind) => kind switch
    {
        ObjectKind.Leaf => new object(),
        ObjectKind.ManyChildren => CreateNode(),
        ObjectKind.ArrayOfStructs => CreateEntries(ObjectKind.Leaf, 20),
        ObjectKind.LargeArray => new long[1000],
        _ => throw new ArgumentOutOfRangeException(nameof(kind)),
    };

    private static Node CreateNode() => new Node
    {
        Child0 = CreateChild(), Child1 = CreateChild(), Child2 = CreateChild(), Child3 = CreateChild(),
        Child4 = CreateChild(), Child5 = CreateChild(), Child6 = CreateChild(), Child7 = CreateChild(),
        Child8 = CreateChild(), Child9 = CreateChild(), Child10 = CreateChild(), Child11 = CreateChild(),
    };

    private static Node CreateChild() => new Node { Child0 = new object() };
}
