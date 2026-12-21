// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using Xunit;

// A volatile reference store whose runtime value is null or an external object goes through the write barrier
// when the value is not a compile-time constant, and must still have release semantics with respect to prior writes.
public static class WriteBarrierVolatileRelease
{
    private const int ThreadCount = 4;
    private const int IterationsPerThread = 200_000;
    private const int CounterBIndex = 32;
    private const int ChainNodeCount = 512 * 1024;
    private const int ForcedGen2Threshold = 129;
    private const int CrossRegionSpacerCount = 128 * 1024;
    private const int ExpectedTargetMagic = 0x5A70_2110;

    public static bool IsSatori =>
        GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? value) && value is true;

    public static bool IsSerialSatori =>
        IsSatori && Environment.GetEnvironmentVariable("DOTNET_gcParallel") == "0";

    public static bool IsParallelTestMode => !IsSerialSatori;

    private sealed class SharedState
    {
        public volatile object? LockState;
        public readonly int[] Counters = new int[64];
    }

    private sealed class ErrorState
    {
        public int MismatchDetected;
    }

    private sealed class Holder
    {
        public int[]? Ref;
    }

    private sealed class ChainNode
    {
        public ChainNode? Next;
        public int[]? Target1;
        public int[]? Target2;
    }

    [ConditionalTheory(typeof(WriteBarrierVolatileRelease), nameof(IsParallelTestMode))]
    [InlineData(true)]
    [InlineData(false)]
    public static void VolatileStoreOfNullOrExternalReleasesPriorWrites(bool useNullUnlockedValue)
    {
        object? unlockedValue = GetUnlockedValue(useNullUnlockedValue);
        object lockedValue = new object();
        var state = new SharedState { LockState = unlockedValue };
        var errorState = new ErrorState();
        var startBarrier = new Barrier(ThreadCount);

        var threads = new Thread[ThreadCount];
        for (int i = 0; i < ThreadCount; i++)
        {
            int threadIndex = i;
            threads[i] = new Thread(() => Worker(state, lockedValue, unlockedValue, startBarrier, errorState, threadIndex))
            {
                IsBackground = true
            };
            threads[i].Start();
        }

        for (int i = 0; i < ThreadCount; i++)
        {
            threads[i].Join();
        }

        Assert.Equal(0, Volatile.Read(ref errorState.MismatchDetected));
        Assert.Equal(ThreadCount * IterationsPerThread, state.Counters[0]);
        Assert.Equal(ThreadCount * IterationsPerThread, state.Counters[CounterBIndex]);
    }

    [MethodImpl(MethodImplOptions.NoInlining | MethodImplOptions.AggressiveOptimization)]
    private static void Worker(SharedState state, object lockedValue, object? unlockedValue, Barrier startBarrier, ErrorState errorState, int threadIndex)
    {
        startBarrier.SignalAndWait();
        int[] counters = state.Counters;

        for (int i = 0; i < IterationsPerThread; i++)
        {
            if (threadIndex == 0)
            {
                if (i == IterationsPerThread / 4)
                {
                    GC.Collect(1, GCCollectionMode.Forced, blocking: false);
                }
                else if (i == IterationsPerThread / 2)
                {
                    GC.Collect(2, GCCollectionMode.Forced, blocking: false);
                }
            }
            while (!ReferenceEquals(Interlocked.CompareExchange(ref state.LockState, lockedValue, unlockedValue), unlockedValue))
            {
                Thread.SpinWait(1);
            }

            int a = counters[0];
            int b = counters[CounterBIndex];
            if (a != b)
            {
                Volatile.Write(ref errorState.MismatchDetected, 1);
                ReleaseLock(state, unlockedValue);
                return;
            }

            int next = a + 1;
            counters[0] = next;
            counters[CounterBIndex] = next;
            ReleaseLock(state, unlockedValue);
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining | MethodImplOptions.AggressiveOptimization)]
    private static void ReleaseLock(SharedState state, object? unlockedValue)
    {
        state.LockState = unlockedValue;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object? GetUnlockedValue(bool useNull)
    {
        if (useNull)
        {
            return null;
        }

        // 32-byte string literal (22 + 3 * 2 aligned to 8): allocated on an external frozen segment in Checked builds and NativeAOT.
        return "abc";
    }

    [Fact]
    public static void CompareExchangeReturnsObservedValueOnHitAndMiss()
    {
        object first = new object();
        object second = new object();
        object? external = GetUnlockedValue(useNull: false);
        var state = new SharedState { LockState = first };

        Assert.Same(first, Interlocked.CompareExchange(ref state.LockState, second, comparand: null));
        Assert.Same(first, state.LockState);

        Assert.Same(first, Interlocked.CompareExchange(ref state.LockState, second, first));
        Assert.Same(second, state.LockState);

        Assert.Same(second, Interlocked.CompareExchange(ref state.LockState, external, first));
        Assert.Same(second, state.LockState);

        Assert.Same(second, Interlocked.CompareExchange(ref state.LockState, external, second));
        Assert.Same(external, state.LockState);

        Assert.Same(external, Interlocked.CompareExchange(ref state.LockState, value: null, external));
        Assert.Null(state.LockState);
    }

    // Verifies that heap-to-heap stores through SATORI_DYNAMIC (0 -> 1) and SATORI_DYNAMIC2 (2 -> 1)
    // dirty their cards once concurrent marking publishes state 1 live, before the preparation pause
    // installs the specialized SATORI_CONCURRENT / SATORI_CONCURRENT2 barrier.
    [ConditionalTheory(typeof(WriteBarrierVolatileRelease), nameof(IsSerialSatori))]
    [InlineData(false, false, false)]
    [InlineData(false, true, false)]
    [InlineData(true, false, false)]
    [InlineData(true, true, false)]
    [InlineData(true, true, true)]
    public static void DynamicBarrierDirtiesCardAfterLiveTransition(bool fromSkippingCards, bool crossRegion, bool tenuredTarget)
    {
        WarmupStoreHelper();

        byte[] heapAnchor = new byte[32 * 1024 * 1024];
        PrepareHeapForTransition(fromSkippingCards);

        int setupGen1Count = GC.CollectionCount(1);
        int setupGen2Count = GC.CollectionCount(2);

        GCHandle chainHandle = CreateChainHandle(out WeakReference<ChainNode> weakTail);
        GCLatencyMode previousLatencyMode = GCSettings.LatencyMode;
        try
        {
            AttachTargetsToTail(
                weakTail,
                crossRegion,
                tenuredTarget,
                out Holder sink1,
                out Holder sink2,
                out WeakReference weakTarget1,
                out WeakReference weakTarget2);

            Assert.Equal(1, GC.GetGeneration(sink1));
            Assert.Equal(1, GC.GetGeneration(sink2));
            Assert.Equal(setupGen1Count, GC.CollectionCount(1));
            Assert.Equal(setupGen2Count, GC.CollectionCount(2));

            GCSettings.LatencyMode = GCLatencyMode.LowLatency;

            int expectedCondemnedGen = fromSkippingCards ? 2 : 1;
            int expectedGenBefore = GC.CollectionCount(expectedCondemnedGen);
            int gen2Before = GC.CollectionCount(2);
            TimeSpan pauseBefore = GC.GetTotalPauseDuration();

            // With DOTNET_gcParallel=0, one non-blocking quantum publishes barrier state 1 live and scans
            // this thread's stack roots (marking sink1 and sink2 black), while the 512K-node handle-rooted
            // chain prevents HelpOnce from reaching BlockingMarkForConcurrent (which would install the
            // specialized CONCURRENT / CONCURRENT2 barrier and advance GetTotalPauseDuration).
            GC.Collect(1, GCCollectionMode.Forced, blocking: false);

            Assert.Equal(expectedGenBefore, GC.CollectionCount(expectedCondemnedGen));
            Assert.Equal(pauseBefore, GC.GetTotalPauseDuration());

            MoveTargetsToSinks(weakTail, sink1, sink2);
            WipeScratchStack();

            Assert.Equal(expectedGenBefore, GC.CollectionCount(expectedCondemnedGen));
            Assert.Equal(pauseBefore, GC.GetTotalPauseDuration());

            long deadline = Environment.TickCount64 + 30_000;
            while (GC.CollectionCount(expectedCondemnedGen) == expectedGenBefore)
            {
                Assert.True(Environment.TickCount64 < deadline, "Concurrent collection did not complete.");
                GC.Collect(1, GCCollectionMode.Forced, blocking: false);
            }

            if (fromSkippingCards)
            {
                Assert.True(GC.CollectionCount(2) > gen2Before);
            }
            else
            {
                Assert.Equal(gen2Before, GC.CollectionCount(2));
            }

            GCMemoryInfo gcInfo = GC.GetGCMemoryInfo(fromSkippingCards ? GCKind.FullBlocking : GCKind.Ephemeral);
            Assert.True(gcInfo.Concurrent);
            Assert.True(gcInfo.PauseDurations[1] > TimeSpan.Zero);

            GCSettings.LatencyMode = previousLatencyMode;
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);

            VerifySurvivedTargets(sink1, sink2, weakTarget1, weakTarget2);

            ClearSinks(sink1, sink2);
            WipeScratchStack();
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);

            Assert.False(weakTarget1.IsAlive);
            Assert.False(weakTarget2.IsAlive);
        }
        finally
        {
            GCSettings.LatencyMode = previousLatencyMode;
            if (chainHandle.IsAllocated)
            {
                chainHandle.Free();
            }

            GC.KeepAlive(heapAnchor);
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void WarmupStoreHelper()
    {
        ChainNode dummyNode = new ChainNode
        {
            Target1 = new int[] { ExpectedTargetMagic },
            Target2 = new int[] { ExpectedTargetMagic }
        };
        WeakReference<ChainNode> weakDummy = new WeakReference<ChainNode>(dummyNode);
        Holder dummySink1 = new Holder();
        Holder dummySink2 = new Holder();
        MoveTargetsToSinks(weakDummy, dummySink1, dummySink2);
        GC.KeepAlive(dummyNode);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void PrepareHeapForTransition(bool fromSkippingCards)
    {
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);

        if (!fromSkippingCards)
        {
            return;
        }

        // After > 128 gen1 collections without a gen2 collection, AdjustHeuristics sets
        // m_nextGcIsFullGc = true and installs SATORI_DYNAMIC2 (BARRIER_STATE_SKIPPING_CARDS = 2).
        int gen2Before = GC.CollectionCount(2);
        for (int i = 0; i < ForcedGen2Threshold; i++)
        {
            GC.Collect(1, GCCollectionMode.Forced, blocking: true);
        }

        Assert.Equal(gen2Before, GC.CollectionCount(2));
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static GCHandle CreateChainHandle(out WeakReference<ChainNode> weakTail)
    {
        ChainNode tail = new ChainNode();
        weakTail = new WeakReference<ChainNode>(tail);
        ChainNode head = tail;
        for (int i = 1; i < ChainNodeCount; i++)
        {
            head = new ChainNode { Next = head };
        }

        return GCHandle.Alloc(head);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void AttachTargetsToTail(
        WeakReference<ChainNode> weakTail,
        bool crossRegion,
        bool tenuredTarget,
        out Holder sink1,
        out Holder sink2,
        out WeakReference weakTarget1,
        out WeakReference weakTarget2)
    {
        Assert.True(weakTail.TryGetTarget(out ChainNode? tail));

        if (tenuredTarget)
        {
            // Arrays >= 2 MB are allocated directly into huge tenured (gen2) regions.
            int[] target1 = CreateTargetArray(512 * 1024);
            int[] target2 = CreateTargetArray(512 * 1024);
            Assert.Equal(2, GC.GetGeneration(target1));
            Assert.Equal(2, GC.GetGeneration(target2));

            sink1 = new Holder();
            sink2 = new Holder();
            tail.Target1 = target1;
            tail.Target2 = target2;
            weakTarget1 = new WeakReference(target1);
            weakTarget2 = new WeakReference(target2);
            return;
        }

        if (crossRegion)
        {
            sink1 = new Holder();
            sink2 = new Holder();
            AllocateRegionSpacer();
            int[] target1 = CreateTargetArray(4);
            int[] target2 = CreateTargetArray(4);
            tail.Target1 = target1;
            tail.Target2 = target2;
            weakTarget1 = new WeakReference(target1);
            weakTarget2 = new WeakReference(target2);
            return;
        }

        // Two consecutive (sink, target) pairs span 112 bytes, so at least one pair is guaranteed
        // to reside within the same 2 MB Satori region even if a region boundary falls between them.
        sink1 = new Holder();
        int[] sameRegionTarget1 = CreateTargetArray(4);
        sink2 = new Holder();
        int[] sameRegionTarget2 = CreateTargetArray(4);
        tail.Target1 = sameRegionTarget1;
        tail.Target2 = sameRegionTarget2;
        weakTarget1 = new WeakReference(sameRegionTarget1);
        weakTarget2 = new WeakReference(sameRegionTarget2);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int[] CreateTargetArray(int length)
    {
        int[] array = new int[length];
        array[0] = ExpectedTargetMagic;
        return array;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void AllocateRegionSpacer()
    {
        object[] spacer = new object[CrossRegionSpacerCount];
        for (int i = 0; i < spacer.Length; i++)
        {
            spacer[i] = new object();
        }

        GC.KeepAlive(spacer);
    }

    [MethodImpl(MethodImplOptions.NoInlining | MethodImplOptions.AggressiveOptimization)]
    private static void MoveTargetsToSinks(WeakReference<ChainNode> weakTail, Holder sink1, Holder sink2)
    {
        if (!weakTail.TryGetTarget(out ChainNode? tail))
        {
            throw new InvalidOperationException("Expected live tail node.");
        }

        sink1.Ref = tail.Target1;
        tail.Target1 = null;
        sink2.Ref = tail.Target2;
        tail.Target2 = null;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void VerifySurvivedTargets(Holder sink1, Holder sink2, WeakReference weakTarget1, WeakReference weakTarget2)
    {
        Assert.True(weakTarget1.IsAlive);
        Assert.True(weakTarget2.IsAlive);
        Assert.NotNull(sink1.Ref);
        Assert.NotNull(sink2.Ref);
        Assert.Same(sink1.Ref, weakTarget1.Target);
        Assert.Same(sink2.Ref, weakTarget2.Target);
        Assert.Equal(ExpectedTargetMagic, sink1.Ref[0]);
        Assert.Equal(ExpectedTargetMagic, sink2.Ref[0]);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void ClearSinks(Holder sink1, Holder sink2)
    {
        sink1.Ref = null;
        sink2.Ref = null;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void WipeScratchStack()
    {
        Span<nint> scratch = stackalloc nint[64];
        scratch.Clear();
    }
}
