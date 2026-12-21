// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using TestLibrary;
using Xunit;

// No-GC regions: no collection of any kind within the allowances, early ends, forced collections, the reserve,
// races of the start with collections, the first collection after a region, callbacks and the finalizer.
public class NoGCRegionScenarios
{
    private const int MB = 1024 * 1024;

    // Fast: deterministic scenarios for Pri-0.
    // Stress: timed race, stress, and idle-trimmer scenarios at full duration (Pri-1).
    // Quick: deterministic scenarios plus shorter timed scenarios for GC-mode variants (Pri-1).
    // All (default when unset): every scenario at full duration.
    private static readonly RunMode s_mode = Environment.GetEnvironmentVariable("NoGCRegionScenarios_Mode") switch
    {
        "Fast" => RunMode.Fast,
        "Quick" => RunMode.Quick,
        "Stress" => RunMode.Stress,
        _ => RunMode.All,
    };
    private static readonly bool s_quick = s_mode == RunMode.Quick;
    private static readonly bool s_satori = GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object satori) && satori is true;

    [ThreadStatic]
    private static object t_sink;

    [SkipOnCoreClr("This test is not compatible with GC stress.", RuntimeTestModes.AnyGCStress)]
    [ConditionalFact(typeof(PlatformDetection), nameof(PlatformDetection.IsMultithreadingSupported))]
    public static int TestEntryPoint()
    {
        if (Environment.GetEnvironmentVariable("NoGCRegionScenarios_OomChild") == "1")
        {
            RunOomAfterClearingSmallContextChild();
            return 100;
        }

        if (Environment.GetEnvironmentVariable("NoGCRegionScenarios_OomWithinAllowanceChild") == "1")
        {
            RunOomWithinAllowanceChild();
            return 100;
        }

        if (Environment.GetEnvironmentVariable("NoGCRegionScenarios_PrecommitLimitChild") == "1")
        {
            RunPrecommitLimitChild();
            return 100;
        }

        if (Environment.GetEnvironmentVariable("NoGCRegionScenarios_AcceptanceChild") == "1")
        {
            RunAcceptanceChecksChild();
            return 100;
        }

        if (Environment.GetEnvironmentVariable("NoGCRegionScenarios_QueueResizeChild") == "1")
        {
            RunQueueResizeChild();
            return 100;
        }

        var scenarios = new List<(string Name, Action Run)>();
        if (s_mode != RunMode.Stress)
        {
            scenarios.Add((nameof(NoCollectionsWithinAllowance), NoCollectionsWithinAllowance));
            scenarios.Add((nameof(PrecommittedHeadroomWarmLoopAndAcquisition), PrecommittedHeadroomWarmLoopAndAcquisition));
            scenarios.Add((nameof(TwoPauseEntryAcceptanceChecks), TwoPauseEntryAcceptanceChecks));
            scenarios.Add((nameof(HugeObjectWithinAllowance), HugeObjectWithinAllowance));
            scenarios.Add((nameof(SmallAllowanceExceeded), SmallAllowanceExceeded));
            scenarios.Add((nameof(LargeAllowanceExceeded), LargeAllowanceExceeded));
            scenarios.Add((nameof(SmallContextRefillAndRetirementWithinAllowance), SmallContextRefillAndRetirementWithinAllowance));
            if (s_satori)
            {
                // Satori-specific: the stock GC does not detect a concurrent overrun when the region ends.
                scenarios.Add((nameof(ConcurrentOverrunDetectedOnEnd), ConcurrentOverrunDetectedOnEnd));
            }
            scenarios.Add((nameof(UnusedRefillsOfOtherThreadsWithinAllowance), UnusedRefillsOfOtherThreadsWithinAllowance));
            scenarios.Add((nameof(ReserveCoversOmittedLohSplitUnderConcurrentChurn), ReserveCoversOmittedLohSplitUnderConcurrentChurn));
            if (s_satori)
            {
                // Satori-specific: the stock GC gives SOH no allowance when lohSize == totalSize, so small allocations may end the region.
                scenarios.Add((nameof(LohEqualTotalSize), LohEqualTotalSize));
            }
            scenarios.Add((nameof(ForcedCollectEndsRegion), ForcedCollectEndsRegion));
            scenarios.Add((nameof(OptimizedCollectKeepsRegion), OptimizedCollectKeepsRegion));
            scenarios.Add((nameof(LatencyModesRoundTripAcrossRegion), LatencyModesRoundTripAcrossRegion));
            scenarios.Add((nameof(ManyThreadsShareReserve), ManyThreadsShareReserve));
            scenarios.Add((nameof(NestedStartAbandonsCallback), NestedStartAbandonsCallback));
            scenarios.Add((nameof(CollectionAfterRegionKeepsGeneration), CollectionAfterRegionKeepsGeneration));
            scenarios.Add((nameof(YoungRefsIntoOldSurvive), YoungRefsIntoOldSurvive));
            if (s_satori)
            {
                // Satori-specific: finalization queue overflow ending the region, and the error path results.
                scenarios.Add((nameof(FinalizerOverflowEndsRegion), FinalizerOverflowEndsRegion));
                scenarios.Add((nameof(ErrorPathsHonorSingleRetryAndRecover), ErrorPathsHonorSingleRetryAndRecover));
            }
            scenarios.Add((nameof(OomAfterClearingSmallContextKeepsAllocatorConsistent), OomAfterClearingSmallContextKeepsAllocatorConsistent));
            scenarios.Add((nameof(OomWithinAllowanceKeepsRegion), OomWithinAllowanceKeepsRegion));
        }
        else
        {
            scenarios.Add((nameof(YoungRefsIntoOldSurvive), YoungRefsIntoOldSurvive));
        }

        if (s_mode != RunMode.Fast)
        {
            scenarios.Add((nameof(StartRacesCollections), StartRacesCollections));
            scenarios.Add((nameof(StartRacesAllocationAndTrimmer), StartRacesAllocationAndTrimmer));
            scenarios.Add((nameof(ConcurrentStress), ConcurrentStress));
            if (!s_quick)
            {
                scenarios.Add((nameof(RegionSurvivesIdleTrimmer), RegionSurvivesIdleTrimmer));
            }
        }

        foreach ((string name, Action run) in scenarios)
        {
            Stopwatch sw = Stopwatch.StartNew();
            try
            {
                run();
            }
            catch (Exception e)
            {
                Console.WriteLine($"{name} FAILED: {e}");
                return 101;
            }

            Console.WriteLine($"{name} passed in {sw.ElapsedMilliseconds} ms");
        }

        return 100;
    }

    private static int[] Counts() => new[] { GC.CollectionCount(0), GC.CollectionCount(1), GC.CollectionCount(2) };

    private static void AssertSameCounts(int[] before, int[] after, string what)
    {
        Assert.True(before[0] == after[0] && before[1] == after[1] && before[2] == after[2],
            $"{what}: the collection counts changed from {string.Join("/", before)} to {string.Join("/", after)}");
    }

    private static void StartRegion(long totalSize, long lohSize = -1)
    {
        bool started = lohSize < 0 ? GC.TryStartNoGCRegion(totalSize) : GC.TryStartNoGCRegion(totalSize, lohSize);
        if (!started)
        {
            Assert.Fail($"TryStartNoGCRegion({totalSize}, {lohSize}) failed");
        }

        GCLatencyMode mode = GCSettings.LatencyMode;
        if (mode != GCLatencyMode.NoGCRegion)
        {
            Assert.Fail($"Expected NoGCRegion, got {mode}");
        }
    }

    // Allocates about `bytes` in small arrays, and keeps one in `keepEvery` alive in `keep`, if given.
    private static void Churn(long bytes, Random rnd, List<object> keep = null, int keepEvery = 100)
    {
        long allocated = 0;
        for (int i = 1; allocated < bytes; i++)
        {
            byte[] a = new byte[rnd.Next(0, 488)];
            allocated += a.Length + 24;
            t_sink = a;
            if (keep != null && i % keepEvery == 0)
            {
                keep.Add(a);
            }
        }

        t_sink = null;
    }

    private static void RunOnThreads(int count, Action<int> body)
    {
        var threads = new Thread[count];
        for (int i = 0; i < count; i++)
        {
            int t = i;
            threads[i] = new Thread(() => body(t));
            threads[i].Start();
        }

        foreach (Thread thread in threads)
        {
            thread.Join();
        }
    }

    private static void NoCollectionsWithinAllowance()
    {
        const int Threads = 8;

        // Without a region, the same churn collects (at least thread-locally, where that is enabled).
        int[] before = Counts();
        RunOnThreads(Threads, t => Churn(16L * MB, new Random(t)));
        Console.WriteLine($"  without a region: {string.Join("/", before)} -> {string.Join("/", Counts())}");

        StartRegion(256L * MB, 64L * MB);
        before = Counts();
        var kept = new List<object>[Threads];
        RunOnThreads(Threads, t =>
        {
            var keep = new List<object>();
            Churn(16L * MB, new Random(t), keep);
            for (int i = 0; i < 4; i++)
            {
                keep.Add(new byte[100 * 1024]);
            }

            kept[t] = keep;
        });

        int[] after = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(NoCollectionsWithinAllowance));
        GC.KeepAlive(kept);
    }

    private static void HugeObjectWithinAllowance()
    {
        StartRegion(64L * MB, 48L * MB);
        int[] before = Counts();
        var keep = new List<byte[]> { new byte[16 * MB] };
        for (int i = 0; i < 6; i++)
        {
            keep.Add(new byte[4 * MB]);
        }

        int[] after = Counts();
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(HugeObjectWithinAllowance));
        GC.KeepAlive(keep);
    }

    private static void SmallAllowanceExceeded()
    {
        StartRegion(1L * MB);
        Churn(64L * MB, new Random(3));
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());

        StartRegion(16L * MB);
        GC.EndNoGCRegion();
    }

    private static void LargeAllowanceExceeded()
    {
        StartRegion(64L * MB, 1L * MB);
        var keep = new List<byte[]>();
        for (int i = 0; i < 4; i++)
        {
            keep.Add(new byte[1 * MB]);
        }

        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());
        GC.KeepAlive(keep);
    }

    private static void RunOnThread(Action body)
    {
        Exception error = null;
        var thread = new Thread(() =>
        {
            try
            {
                body();
            }
            catch (Exception e)
            {
                error = e;
            }
        });
        thread.Start();
        thread.Join();
        if (error is not null)
        {
            System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(error).Throw();
        }
    }

    // Extending or retiring an allocation context whose bytes were already charged to the region must not charge them twice,
    // or check the whole object against what is left, and shared refills must be bounded and refunded too.
    private static void SmallContextRefillAndRetirementWithinAllowance()
    {
        // Shared-region allocations: 200 * 1 KB = 200 KB within a 256 KB request, while 200 index-aligned shared refills
        // that were not refunded would charge ~300 KB.
        RunOnThread(() =>
        {
            t_sink = Array.Empty<byte>();
            StartRegion(256 * 1024);
            for (int i = 0; i < 200; i++)
            {
                t_sink = new byte[1000];
            }

            GC.EndNoGCRegion();
            t_sink = null;
        });

        // A fast-allocating thread, with a region of its own:
        //  1. objects below 32 KB (5 * 28 KB = 140 KB within 148 KB), each of which extends a context that holds part of it already;
        //  2. medium and pinned objects in [32 KB, 85 KB), charged by their size, after a small refill within 96 KB;
        //  3. advancing across the tails of 2 MB regions, so that retiring a span refunds its unused bytes.
        RunOnThread(() =>
        {
            for (int i = 0; i < 256; i++)
            {
                t_sink = new byte[24 * 1024];
            }

            StartRegion(96 * 1024);
            t_sink = new byte[16];
            t_sink = GC.AllocateArray<byte>(60_000, pinned: true);
            Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
            GC.EndNoGCRegion();

            for (int step = 0; step < 48; step++)
            {
                StartRegion(148 * 1024);
                for (int j = 0; j < 5; j++)
                {
                    t_sink = new byte[28_000];
                }

                Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
                GC.EndNoGCRegion();

                StartRegion(96 * 1024);
                t_sink = new byte[16];
                t_sink = new byte[60 * 1024];
                Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
                GC.EndNoGCRegion();
            }

            t_sink = null;
        });
    }

    // Concurrent allocations that each pass the entry check and together exceed the allowance must make EndNoGCRegion fail
    // even when no further allocation runs before EndNoGCRegion; withheld callback bytes still count toward the total allowance.
    private static void ConcurrentOverrunDetectedOnEnd()
    {
        StartRegion(8L * MB, 4L * MB);
        var keep = new byte[2][];
        using (var barrier = new Barrier(2))
        {
            RunOnThreads(2, t =>
            {
                barrier.SignalAndWait();
                keep[t] = new byte[3 * MB];
            });
        }

        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.KeepAlive(keep);

        // Crossing only the callback threshold concurrently (6 MB > 4 MB threshold, <= 8.4 MB LOH allowance) still succeeds on End,
        // and the callback runs once.
        StartRegion(10L * MB, 8L * MB);
        int callbackCount = 0;
        var callbackRan = new ManualResetEventSlim();
        GC.RegisterNoGCRegionCallback(4L * MB, () =>
        {
            Interlocked.Increment(ref callbackCount);
            callbackRan.Set();
        });
        using (var barrier = new Barrier(2))
        {
            RunOnThreads(2, t =>
            {
                barrier.SignalAndWait();
                keep[t] = new byte[3 * MB];
            });
        }

        GC.EndNoGCRegion();
        // Due whether an allocation found the threshold crossed or the end of the region did. The finalizer thread runs it.
        Assert.True(callbackRan.Wait(TimeSpan.FromSeconds(60)), "The callback did not run");
        Assert.Equal(1, Volatile.Read(ref callbackCount));
        GC.KeepAlive(keep);
    }

    // Refills that other threads hold unused are charged, but must neither end the region nor fail EndNoGCRegion while what is allocated
    // stays within the request. Each of these threads allocates one small object in the region, from an emptied allocation context, so
    // a refill of its own could take up to 64 KB: in all much more than the 5% slack of the request.
    private static void UnusedRefillsOfOtherThreadsWithinAllowance()
    {
        const int Threads = 32;
        const int Total = 2 * MB;
        const int Chunk = 8 * 1024;
        var held = new object[Threads];
        var keep = new byte[(Total - 256 * 1024) / Chunk][];
        int ready = 0, go = 0, done = 0, release = 0;
        var threads = new Thread[Threads];
        for (int i = 0; i < Threads; i++)
        {
            int t = i;
            threads[i] = new Thread(() =>
            {
                // fast enough to allocate from a region of its own, where a refill takes the most
                for (int j = 0; j < 4096; j++)
                {
                    t_sink = new byte[1000];
                }

                t_sink = null;
                Interlocked.Increment(ref ready);
                while (Volatile.Read(ref go) == 0)
                {
                    Thread.Sleep(1);
                }

                held[t] = new byte[100];
                Interlocked.Increment(ref done);
                while (Volatile.Read(ref release) == 0)
                {
                    Thread.Sleep(1);
                }
            });
            threads[i].Start();
        }

        try
        {
            while (Volatile.Read(ref ready) < Threads)
            {
                Thread.Sleep(1);
            }

            // empties the allocation contexts
            GC.Collect();
            StartRegion(Total);
            Volatile.Write(ref go, 1);
            while (Volatile.Read(ref done) < Threads)
            {
                Thread.Sleep(1);
            }

            for (int i = 0; i < keep.Length; i++)
            {
                keep[i] = new byte[Chunk - 24];
            }

            bool active = GCSettings.LatencyMode == GCLatencyMode.NoGCRegion;
            GC.EndNoGCRegion();
            Assert.True(active, "The region ended early");
        }
        finally
        {
            // also lets the threads finish if the region did not start
            Volatile.Write(ref go, 1);
            Volatile.Write(ref release, 1);
            foreach (Thread thread in threads)
            {
                thread.Join();
            }
        }

        GC.KeepAlive(held);
        GC.KeepAlive(keep);
    }

    // With lohSize omitted, the precommitted headroom covers both small and large allowances and is rechecked in the final pause
    // before Start activates the region.
    private static void ReserveCoversOmittedLohSplitUnderConcurrentChurn()
    {
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);

        bool stopChurn = false;
        var churners = new Thread[4];
        for (int i = 0; i < churners.Length; i++)
        {
            int t = i;
            churners[i] = new Thread(() =>
            {
                var rnd = new Random(100 + t);
                while (!Volatile.Read(ref stopChurn))
                {
                    // Pause before NOGC_ACTIVE so churn happens while Start precommits headroom, without spending the active allowance.
                    if (GCSettings.LatencyMode == GCLatencyMode.NoGCRegion)
                    {
                        break;
                    }

                    byte[] b = new byte[rnd.Next(64, 512)];
                    t_sink = b;
                }

                t_sink = null;
            });
            churners[i].Start();
        }

        try
        {
            StartRegion(32L * MB);
        }
        finally
        {
            Volatile.Write(ref stopChurn, true);
            foreach (Thread churner in churners)
            {
                churner.Join();
            }
        }

        int[] before = Counts();
        long committedBefore = GC.GetGCMemoryInfo().TotalCommittedBytes;
        var keep = new List<object>(300);
        Churn(24L * MB, new Random(29));
        for (int i = 0; i < 280; i++)
        {
            keep.Add(new byte[100 * 1024]);
        }

        long committedAfter = GC.GetGCMemoryInfo().TotalCommittedBytes;
        int[] after = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(ReserveCoversOmittedLohSplitUnderConcurrentChurn));
        // Only the partially-committed regions left by the 4 churners (at most 4 * 2 MB) can top up their commit;
        // without the 2x headroom verified in the final pause, 52 MB of mixed allocations on a 32 MB region would commit ~20+ MB.
        Assert.True(committedAfter - committedBefore <= 8L * MB,
            $"unexpected commit growth during region: {committedBefore} -> {committedAfter} (+{committedAfter - committedBefore})");
        GC.KeepAlive(keep);
    }

    // With lohSize == totalSize, incidental small allocations (even across an allocation context refill) do not end the region,
    // and registering a callback still works.
    private static void LohEqualTotalSize()
    {
        StartRegion(4L * MB, 4L * MB);
        using var callbackFired = new ManualResetEventSlim();
        GC.RegisterNoGCRegionCallback(2L * MB, callbackFired.Set);
        Churn(64 * 1024, new Random(17));
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        var keep = new List<byte[]>();
        for (int i = 0; i < 3; i++)
        {
            keep.Add(new byte[1 * MB]);
        }

        Assert.True(callbackFired.Wait(10_000), "LOH callback did not fire");
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        GC.KeepAlive(keep);
    }

    private static void ForcedCollectEndsRegion()
    {
        StartRegion(16L * MB);
        int gen2 = GC.CollectionCount(2);
        GC.Collect();
        Assert.True(GC.CollectionCount(2) > gen2, "GC.Collect() did not collect");
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());

        StartRegion(16L * MB);
        GC.Collect(2, GCCollectionMode.Forced, blocking: false);
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());
    }

    private static void OptimizedCollectKeepsRegion()
    {
        StartRegion(16L * MB);
        int[] before = Counts();
        GC.Collect(2, GCCollectionMode.Optimized);
        GC.Collect(1, GCCollectionMode.Optimized, blocking: false);
        int[] after = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(OptimizedCollectKeepsRegion));
    }

    private static void LatencyModesRoundTripAcrossRegion()
    {
        GCLatencyMode initial = GCSettings.LatencyMode;
        try
        {
            foreach (GCLatencyMode mode in new[] { GCLatencyMode.Batch, GCLatencyMode.Interactive, GCLatencyMode.LowLatency, GCLatencyMode.SustainedLowLatency })
            {
                GCSettings.LatencyMode = mode;
                if (!s_satori && mode == GCLatencyMode.SustainedLowLatency && GCSettings.LatencyMode != mode)
                {
                    // The stock GC ignores SustainedLowLatency when concurrent GC is disabled.
                    continue;
                }

                Assert.Equal(mode, GCSettings.LatencyMode);

                StartRegion(8L * MB);
                Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
                GC.EndNoGCRegion();
                Assert.Equal(mode, GCSettings.LatencyMode);
            }
        }
        finally
        {
            GCSettings.LatencyMode = initial;
            Assert.Equal(initial, GCSettings.LatencyMode);
        }
    }

    private static void ManyThreadsShareReserve()
    {
        StartRegion(64L * MB);
        int[] before = Counts();
        RunOnThreads(32, t => Churn(1L * MB, new Random(t)));
        int[] after = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(ManyThreadsShareReserve));
    }

    private static int s_abandonedCallbacks;

    private static void NestedStartAbandonsCallback()
    {
        StartRegion(16L * MB);
        // leaves about 4 MB of small objects before the callback is due
        GC.RegisterNoGCRegionCallback(8L * MB, () => Interlocked.Increment(ref s_abandonedCallbacks));

        // Same as the stock GC: a nested start fails and ends the region in progress.
        Assert.Throws<InvalidOperationException>(() => GC.TryStartNoGCRegion(16L * MB));
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());

        // The finalizer frees the abandoned callback without calling it.
        GC.WaitForPendingFinalizers();
        Assert.Equal(0, Volatile.Read(ref s_abandonedCallbacks));
    }

    // A region does not make the next collection a full one.
    private static void CollectionAfterRegionKeepsGeneration()
    {
        // The control: where every collection is a full one, there is nothing to check.
        GC.Collect();
        int gen2 = GC.CollectionCount(2);
        GC.Collect(1);
        if (GC.CollectionCount(2) != gen2)
        {
            return;
        }

        // Each collection decides whether the next one is a full one, so start from the state that the control started from:
        // after a full collection, the next one is not a full one unless something asks for it.
        GC.Collect();
        StartRegion(16L * MB);
        Churn(1L * MB, new Random(5));
        GC.EndNoGCRegion();

        int gen1 = GC.CollectionCount(1);
        gen2 = GC.CollectionCount(2);
        GC.Collect(1);
        Assert.True(GC.CollectionCount(1) > gen1, "no collection after the region");
        Assert.True(GC.CollectionCount(2) == gen2, "the first collection after the region was a full collection");
    }

    private sealed class Payload
    {
        public readonly long Id;
        public readonly long Check;

        public Payload(long id)
        {
            Id = id;
            Check = Checksum(id);
        }

        public static long Checksum(long id) => unchecked(id * (long)0x9E3779B97F4A7C15) ^ 0x5DEECE66DL;
    }

    private sealed class Node
    {
        public Node Next;
        public Payload Payload;
    }

    private static void AssertPayload(object o, long id, string where)
    {
        Payload p = o as Payload;
        Assert.True(p != null && p.Id == id && p.Check == Payload.Checksum(id), $"{where}: expected the payload {id}");
    }

    // Gen1 collections after a region find references from old objects to objects allocated in the region.
    private static void YoungRefsIntoOldSurvive()
    {
        const int Slots = 1 << 20;
        const int ListLength = 100_000;
        const int Threads = 4;
        const int CopyChunk = 1 << 16;

        object[] direct = new object[Slots];
        object[] copied = new object[Slots];
        var nodes = new Node[ListLength];
        Node head = null;
        for (int i = ListLength - 1; i >= 0; i--)
        {
            head = new Node { Next = head, Payload = new Payload(-i - 1) };
            nodes[i] = head;
        }

        // all of the above is old now
        GC.Collect();

        StartRegion(256L * MB);
        RunOnThreads(Threads, t =>
        {
            for (int i = t; i < Slots; i += Threads)
            {
                var p = new Payload(i);
                if (i % 16 == 0)
                {
                    Interlocked.Exchange(ref direct[i], p);
                }
                else if (i % 32 == 1)
                {
                    Interlocked.CompareExchange(ref direct[i], p, null);
                }
                else
                {
                    direct[i] = p;
                }
            }

            for (int i = t; i < ListLength; i += Threads)
            {
                Node old = nodes[i];
                old.Next = new Node { Next = old.Next, Payload = new Payload(Slots + i) };
            }

            object[] temp = new object[CopyChunk];
            int part = Slots / Threads;
            for (int start = t * part; start < (t + 1) * part; start += CopyChunk)
            {
                for (int k = 0; k < CopyChunk; k++)
                {
                    temp[k] = new Payload(2L * Slots + start + k);
                }

                Array.Copy(temp, 0, copied, start, CopyChunk);
            }

            Array.Clear(temp);
        });

        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();

        GC.Collect(1);
        var rnd = new Random(11);
        if (s_mode == RunMode.Fast)
        {
            for (int i = 0; i < 8; i++)
            {
                Churn(4L * MB, rnd);
            }
        }
        else
        {
            Stopwatch sw = Stopwatch.StartNew();
            while (sw.ElapsedMilliseconds < (s_quick ? 1000 : 3000))
            {
                Churn(4L * MB, rnd);
            }
        }

        for (int i = 0; i < 3; i++)
        {
            GC.Collect(1);
        }

        for (int i = 0; i < Slots; i++)
        {
            AssertPayload(direct[i], i, "direct");
            AssertPayload(copied[i], 2L * Slots + i, "copied");
        }

        Node node = head;
        for (int i = 0; i < ListLength; i++)
        {
            Assert.True(node != null, $"the list ends early at {i}");
            AssertPayload(node.Payload, -i - 1, "old node");
            node = node.Next;
            Assert.True(node != null, $"the list ends early after {i}");
            AssertPayload(node.Payload, Slots + i, "new node");
            node = node.Next;
        }

        Assert.True(node == null, "the list is too long");
    }

    private static readonly ManualResetEventSlim s_allowFinalizers = new ManualResetEventSlim(true);

    private sealed class Finalizable
    {
        private readonly StrongBox<int> _count;

        public Finalizable(StrongBox<int> count) => _count = count;

        ~Finalizable()
        {
            s_allowFinalizers.Wait();
            Interlocked.Increment(ref _count.Value);
        }
    }

    private static void AllocateDeadFinalizables(int count, StrongBox<int> finalized)
    {
        // On a thread that exits, so that no stack refers to them, also in the conservative mode.
        var allocator = new Thread(() =>
        {
            for (int i = 0; i < count; i++)
            {
                new Finalizable(finalized);
            }
        });
        allocator.Start();
        allocator.Join();
    }

    // Fitting in the finalization queue (resized to the release default on Checked builds) keeps the region active;
    // overflowing the queue forces a full collection to enqueue the rest, ending the region so WaitForPendingFinalizers stays complete.
    private static void FinalizerOverflowEndsRegion()
    {
        const int SmallCount = 100;
        const int OverflowCount = 10_000;

        GC.Collect();
        GC.WaitForPendingFinalizers();

        var smallBatch = new StrongBox<int>();
        s_allowFinalizers.Reset();
        try
        {
            AllocateDeadFinalizables(SmallCount, smallBatch);
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);

            StartRegion(16L * MB);
            int[] before = Counts();
            s_allowFinalizers.Set();
            GC.WaitForPendingFinalizers();
            int[] after = Counts();

            Assert.True(Volatile.Read(ref smallBatch.Value) >= SmallCount - 5, $"expected ~{SmallCount} finalized, got {smallBatch.Value}");
            Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
            GC.EndNoGCRegion();
            AssertSameCounts(before, after, nameof(FinalizerOverflowEndsRegion));
        }
        finally
        {
            s_allowFinalizers.Set();
        }

        var overflowBatch = new StrongBox<int>();
        s_allowFinalizers.Reset();
        try
        {
            AllocateDeadFinalizables(OverflowCount, overflowBatch);
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);

            StartRegion(16L * MB);
            s_allowFinalizers.Set();
            GC.WaitForPendingFinalizers();

            Assert.True(Volatile.Read(ref overflowBatch.Value) >= OverflowCount - 16, $"expected ~{OverflowCount} finalized before WaitForPendingFinalizers returned, got {overflowBatch.Value}");
            Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
            Assert.Throws<InvalidOperationException>(() => GC.EndNoGCRegion());
        }
        finally
        {
            s_allowFinalizers.Set();
        }
    }

    // While other threads keep starting collections, global and thread-local, no collection runs in a region that ends normally.
    private static void StartRacesCollections()
    {
        using var cts = new CancellationTokenSource();
        var churners = new Thread[8];
        for (int i = 0; i < churners.Length; i++)
        {
            int t = i;
            churners[i] = new Thread(() =>
            {
                var rnd = new Random(t);
                for (int n = 1; !cts.IsCancellationRequested; n++)
                {
                    Churn(256 * 1024, rnd);
                    if (n % 64 == 0)
                    {
                        GC.Collect(2, GCCollectionMode.Optimized);
                    }

                    Thread.Sleep(1);
                }
            });
            churners[i].Start();
        }

        int succeeded = 0;
        int endedEarly = 0;
        Stopwatch sw = Stopwatch.StartNew();
        for (int i = 0; sw.ElapsedMilliseconds < (s_quick ? 3000 : 8000); i++)
        {
            Assert.True(GC.TryStartNoGCRegion(64L * MB), "TryStartNoGCRegion failed");
            int[] first = Counts();
            if (i % 2 == 0)
            {
                Thread.Sleep(1);
            }
            else
            {
                Thread.Yield();
            }

            int[] second = Counts();
            try
            {
                GC.EndNoGCRegion();
            }
            catch (InvalidOperationException)
            {
                endedEarly++;
                continue;
            }

            succeeded++;
            AssertSameCounts(first, second, nameof(StartRacesCollections));
        }

        cts.Cancel();
        foreach (Thread churner in churners)
        {
            churner.Join();
        }

        Console.WriteLine($"  {succeeded} regions ended normally, {endedEarly} early");
        Assert.True(succeeded > 0, "no region ended normally");
    }

    private static int s_callbacks;

    // Regions start and end, with and without callbacks, while threads allocate objects of all sizes, force collections
    // and read the latency mode. Only the documented exceptions may happen.
    private static void ConcurrentStress()
    {
        using var cts = new CancellationTokenSource();
        var errors = new ConcurrentQueue<Exception>();
        var threads = new List<Thread>();

        void Spawn(Action body)
        {
            var thread = new Thread(() =>
            {
                try
                {
                    body();
                }
                catch (Exception e)
                {
                    errors.Enqueue(e);
                    cts.Cancel();
                }
            });
            thread.Start();
            threads.Add(thread);
        }

        for (int i = 0; i < 4; i++)
        {
            int t = i;
            Spawn(() =>
            {
                var rnd = new Random(t);
                while (!cts.IsCancellationRequested)
                {
                    Churn(128 * 1024, rnd);
                    Thread.Yield();
                }
            });
        }

        Spawn(() =>
        {
            var keep = new byte[8][];
            for (int n = 0; !cts.IsCancellationRequested; n++)
            {
                keep[n % keep.Length] = new byte[100 * 1024];
                Thread.Sleep(1);
            }
        });

        Spawn(() =>
        {
            while (!cts.IsCancellationRequested)
            {
                t_sink = new byte[8 * MB];
                Thread.Sleep(20);
            }

            t_sink = null;
        });

        Spawn(() =>
        {
            var rnd = new Random(42);
            while (!cts.IsCancellationRequested)
            {
                long size = (long)rnd.Next(1, 64) * MB;
                if (!GC.TryStartNoGCRegion(size))
                {
                    continue;
                }

                if (rnd.Next(2) == 0)
                {
                    try
                    {
                        GC.RegisterNoGCRegionCallback(rnd.Next(1, (int)size), () => Interlocked.Increment(ref s_callbacks));
                    }
                    catch (InvalidOperationException)
                    {
                        // the region has ended early, or there is not enough of it left
                    }
                }

                Thread.Sleep(rnd.Next(0, 5));
                try
                {
                    GC.EndNoGCRegion();
                }
                catch (InvalidOperationException)
                {
                    // the region has ended early
                }
            }
        });

        Spawn(() =>
        {
            var rnd = new Random(7);
            for (int n = 1; !cts.IsCancellationRequested; n++)
            {
                Thread.Sleep(rnd.Next(5, 50));
                if (n % 16 == 0)
                {
                    GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
                }
                else
                {
                    GC.Collect(rnd.Next(0, 3), rnd.Next(2) == 0 ? GCCollectionMode.Forced : GCCollectionMode.Optimized, blocking: rnd.Next(2) == 0);
                }
            }
        });

        Spawn(() =>
        {
            while (!cts.IsCancellationRequested)
            {
                GCLatencyMode mode = GCSettings.LatencyMode;
                if (mode != GCLatencyMode.NoGCRegion)
                {
                    try
                    {
                        GCSettings.LatencyMode = mode;
                    }
                    catch (InvalidOperationException)
                    {
                        // a region has started meanwhile
                    }
                }

                Thread.Sleep(0);
            }
        });

        cts.CancelAfter(s_quick ? 3000 : 8000);
        foreach (Thread thread in threads)
        {
            thread.Join();
        }

        // a region that is in progress when the threads stop
        try
        {
            GC.EndNoGCRegion();
        }
        catch (InvalidOperationException)
        {
        }

        Console.WriteLine($"  {Volatile.Read(ref s_callbacks)} callbacks");
        if (!errors.IsEmpty)
        {
            throw new AggregateException(errors);
        }
    }

    // The idle trimmer drains the region cache of a process that has not collected for a while, and a region does not collect.
    private static void RegionSurvivesIdleTrimmer()
    {
        StartRegion(256L * MB);
        int[] before = Counts();
        long committedBefore = GC.GetGCMemoryInfo().TotalCommittedBytes;

        // more than two rounds of the idle trimmer
        Thread.Sleep(12_000);
        long committedAfter = GC.GetGCMemoryInfo().TotalCommittedBytes;
        Churn(200L * MB, new Random(13));

        int[] after = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(before, after, nameof(RegionSurvivesIdleTrimmer));
        Assert.True(committedAfter >= committedBefore, $"the reserve was decommitted: {committedBefore} -> {committedAfter}");
    }

    [StructLayout(LayoutKind.Sequential, Size = 65528)]
    private struct HugeArrayElement
    {
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object AllocateHugeElementArray(int length) => new HugeArrayElement[length];

    private static void RunOomAfterClearingSmallContextChild()
    {
        StartRegion(4L * MB);
        t_sink = new byte[4096];
        t_sink = new object();
        Assert.Throws<OutOfMemoryException>(static () => t_sink = AllocateHugeElementArray(Array.MaxLength));
        t_sink = new object();
        t_sink = null;
        Assert.Throws<InvalidOperationException>(GC.EndNoGCRegion);
    }

    // When an allocation clears the thread's small allocation context (for example, to refund unused NoGC bytes)
    // and then fails with OOM without running a GC, the fast allocator's cached limit must also be cleared.
    private static void OomAfterClearingSmallContextKeepsAllocatorConsistent()
    {
        if (IntPtr.Size < 8 ||
            !OutOfProcessTest.OutOfProcessTestsSupported ||
            OperatingSystem.IsIOS() ||
            OperatingSystem.IsTvOS() ||
            OperatingSystem.IsBrowser() ||
            OperatingSystem.IsWasi())
        {
            return;
        }

        string processPath = Environment.ProcessPath;
        if (string.IsNullOrEmpty(processPath))
        {
            return;
        }

        var psi = new ProcessStartInfo(processPath)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };

        string entryArg = Environment.GetCommandLineArgs()[0];
        if (!Utilities.IsNativeAot && entryArg.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
        {
            psi.ArgumentList.Add(entryArg);
        }

        psi.Environment["NoGCRegionScenarios_OomChild"] = "1";
        psi.Environment["DOTNET_gcAllowVeryLargeObjects"] = "1";
        psi.Environment["DOTNET_GCLOHThreshold"] = "900000000000";

        ProcessTextOutput output = Process.RunAndCaptureText(psi, TimeSpan.FromMinutes(2));
        Assert.True(output.ExitStatus.ExitCode == 100,
            $"OOM child exited with {output.ExitStatus.ExitCode}.\nstdout:\n{output.StandardOutput}\nstderr:\n{output.StandardError}");
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object AllocateBytes(int length) => new byte[length];

    private static void RunOomWithinAllowanceChild()
    {
        // Granules that hold a live object alternate with free ones, which stay committed with the trimmer off.
        var held = new byte[97][];
        for (int i = 0; i < held.Length; i++)
        {
            held[i] = new byte[1900 * 1024];
        }

        for (int i = 1; i < held.Length; i += 2)
        {
            held[i] = null;
        }

        GC.Collect();
        Console.WriteLine($"  committed {GC.GetGCMemoryInfo().TotalCommittedBytes / MB} MB");

        // The free granules have room for the reserve of the region, but not for a huge object within its allowance,
        // which needs more memory than the hard limit leaves.
        StartRegion(85L * MB, 84L * MB);
        int[] before = Counts();
        bool failed = false;
        try
        {
            t_sink = AllocateBytes(83 * MB);
        }
        catch (OutOfMemoryException)
        {
            failed = true;
        }

        AssertSameCounts(before, Counts(), nameof(OomWithinAllowanceKeepsRegion));
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        Assert.True(failed, "The allocation did not run out of memory, so the scenario does not test its retry.");
        GC.EndNoGCRegion();
        GC.KeepAlive(held);
    }

    // An allocation within the allowance that fails for lack of memory throws, and the region stays:
    // the GC that would precede the retry of the allocation does not run while a region blocks collections.
    private static void OomWithinAllowanceKeepsRegion()
    {
        if (!s_satori ||
            IntPtr.Size < 8 ||
            !OutOfProcessTest.OutOfProcessTestsSupported ||
            OperatingSystem.IsIOS() ||
            OperatingSystem.IsTvOS() ||
            OperatingSystem.IsBrowser() ||
            OperatingSystem.IsWasi())
        {
            return;
        }

        string processPath = Environment.ProcessPath;
        if (string.IsNullOrEmpty(processPath))
        {
            return;
        }

        var psi = new ProcessStartInfo(processPath)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };

        string entryArg = Environment.GetCommandLineArgs()[0];
        if (!Utilities.IsNativeAot && entryArg.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
        {
            psi.ArgumentList.Add(entryArg);
        }

        psi.Environment["NoGCRegionScenarios_OomWithinAllowanceChild"] = "1";
        psi.Environment["DOTNET_GCHeapHardLimit"] = "0x10000000";
        psi.Environment["DOTNET_gcTrim"] = "0";

        ProcessTextOutput output = Process.RunAndCaptureText(psi, TimeSpan.FromMinutes(2));
        Assert.True(output.ExitStatus.ExitCode == 100,
            $"OOM child exited with {output.ExitStatus.ExitCode}.\nstdout:\n{output.StandardOutput}\nstderr:\n{output.StandardError}");
    }

    // Cold shortfall precommits warm free granules without a GC; a warm near-empty Start/End loop does no GC, no new commit,
    // and no over-cap decommit; subsequent small and large allocations format real regions directly from that warm headroom.
    private static void PrecommittedHeadroomWarmLoopAndAcquisition()
    {
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);

        long committedCold = GC.GetGCMemoryInfo().TotalCommittedBytes;
        int[] beforeCold = Counts();

        // Step through small cold shortfalls first (single-pause in-pause precommit), then up to 64 MB.
        foreach ((long total, long loh) in new[] { (4L * MB, 2L * MB), (8L * MB, 2L * MB), (16L * MB, 4L * MB), (64L * MB, 16L * MB) })
        {
            StartRegion(total, loh);
            GC.EndNoGCRegion();
        }

        long committedWarm = GC.GetGCMemoryInfo().TotalCommittedBytes;
        StartRegion(64L * MB, 16L * MB);
        GC.EndNoGCRegion();
        long committedAfterEnd = GC.GetGCMemoryInfo().TotalCommittedBytes;

        if (s_satori)
        {
            AssertSameCounts(beforeCold, Counts(), "cold shortfall Start/End");
            Assert.True(committedWarm - committedCold >= 60L * MB,
                $"expected cold shortfall to precommit >= 60 MB: {committedCold} -> {committedWarm}");
            Assert.Equal(committedWarm, committedAfterEnd);
        }

        int[] beforeWarmLoop = Counts();
        long committedBeforeLoop = GC.GetGCMemoryInfo().TotalCommittedBytes;
        for (int i = 0; i < 50; i++)
        {
            StartRegion(64L * MB, 16L * MB);
            if ((i & 7) == 0)
            {
                t_sink = new byte[128];
                t_sink = null;
            }

            GC.EndNoGCRegion();
        }

        long committedAfterLoop = GC.GetGCMemoryInfo().TotalCommittedBytes;
        if (s_satori)
        {
            AssertSameCounts(beforeWarmLoop, Counts(), "warm Start/End loop");
            Assert.Equal(committedBeforeLoop, committedAfterLoop);
        }

        StartRegion(64L * MB, 16L * MB);
        int[] beforeAcquire = Counts();
        long committedBeforeAcquire = GC.GetGCMemoryInfo().TotalCommittedBytes;
        var kept = new List<object>[4];
        RunOnThreads(kept.Length, t =>
        {
            var local = new List<object>(64);
            Churn(9L * MB, new Random(700 + t), local, keepEvery: 500);
            for (int i = 0; i < 30; i++)
            {
                local.Add(new byte[100 * 1024]);
            }

            kept[t] = local;
        });

        long committedAfterAcquire = GC.GetGCMemoryInfo().TotalCommittedBytes;
        int[] afterAcquire = Counts();
        Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
        GC.EndNoGCRegion();
        AssertSameCounts(beforeAcquire, afterAcquire, nameof(PrecommittedHeadroomWarmLoopAndAcquisition));
        if (s_satori)
        {
            // At most already-live partially committed thread regions can top up; new regions come from the warm granules.
            Assert.True(committedAfterAcquire - committedBeforeAcquire <= 4L * MB,
                $"expected warm granules to satisfy region claims without cold commit: {committedBeforeAcquire} -> {committedAfterAcquire}");
        }

        GC.KeepAlive(kept);
    }

    // Start racing concurrent small/large allocation and an active background trimmer acknowledges the trimmer stop before
    // publishing NoGCRegion and keeps the stop in force through the active region.
    private static void StartRacesAllocationAndTrimmer()
    {
        if (s_satori && !s_quick)
        {
            // Precommit ~256 MB of free granules, let the 5s commit hold expire, then run two quick Gen1 GCs so the first
            // trimmer pass marks the granules seen-free and the second pass actively pace-decommits while Start races it.
            StartRegion(128L * MB);
            GC.EndNoGCRegion();
            Thread.Sleep(5200);
            GC.Collect(1, GCCollectionMode.Forced, blocking: true);
            Thread.Sleep(50);
            GC.Collect(1, GCCollectionMode.Forced, blocking: true);
            Thread.Sleep(15);
        }

        var errors = new ConcurrentQueue<Exception>();
        int stop = 0;
        // odd while the main thread is inside an active region
        int regionEpoch = 0;

        var workers = new Thread[4];
        for (int i = 0; i < workers.Length; i++)
        {
            int t = i;
            workers[i] = new Thread(() =>
            {
                try
                {
                    var rnd = new Random(900 + t);
                    while (Volatile.Read(ref stop) == 0)
                    {
                        int epoch = Volatile.Read(ref regionEpoch);
                        if ((epoch & 1) != 0)
                        {
                            GCLatencyMode mode = GCSettings.LatencyMode;
                            // The main thread may have ended the region after the first read.
                            // The mode counts only if the epoch did not move in the meantime.
                            Interlocked.MemoryBarrier();
                            if (Volatile.Read(ref regionEpoch) == epoch)
                            {
                                Assert.Equal(GCLatencyMode.NoGCRegion, mode);
                            }
                        }

                        // Allocate outside active regions so mutators race ENTERING, shortfall precommit, and the final pause;
                        // if RestartEE ever resumed mutators before publishing NOGC_ACTIVE, 4 threads allocating 96 KB arrays
                        // would blow past the tight 4 MB LOH budget below.
                        if (GCSettings.LatencyMode == GCLatencyMode.NoGCRegion)
                        {
                            Thread.Yield();
                            continue;
                        }

                        t_sink = (rnd.Next(8) == 0) ? new byte[96 * 1024] : new byte[rnd.Next(64, 1024)];
                    }

                    t_sink = null;
                }
                catch (Exception e)
                {
                    errors.Enqueue(e);
                }
            });
            workers[i].Start();
        }

        try
        {
            int iterations = s_quick ? 12 : 25;
            for (int i = 0; i < iterations && errors.IsEmpty; i++)
            {
                if ((i & 3) == 1)
                {
                    GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
                }

                StartRegion(24L * MB, 4L * MB);
                int[] before = Counts();
                long committedAtActivation = GC.GetGCMemoryInfo().TotalCommittedBytes;
                Interlocked.Increment(ref regionEpoch);

                Churn(2L * MB, new Random(1100 + i));
                t_sink = new byte[128 * 1024];
                t_sink = null;

                long committedBeforeEnd = GC.GetGCMemoryInfo().TotalCommittedBytes;
                int[] after = Counts();
                Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);
                Interlocked.Increment(ref regionEpoch);
                GC.EndNoGCRegion();

                AssertSameCounts(before, after, $"{nameof(StartRacesAllocationAndTrimmer)} iteration {i}");
                if (s_satori)
                {
                    Assert.True(committedBeforeEnd >= committedAtActivation,
                        $"trimmer decommitted memory during active region: {committedAtActivation} -> {committedBeforeEnd}");
                }
            }
        }
        finally
        {
            if ((regionEpoch & 1) != 0)
            {
                Interlocked.Increment(ref regionEpoch);
            }

            Volatile.Write(ref stop, 1);
            foreach (Thread worker in workers)
            {
                worker.Join();
            }
        }

        if (!errors.IsEmpty)
        {
            throw new AggregateException(errors);
        }
    }

    private static void ErrorPathsHonorSingleRetryAndRecover()
    {
        if (s_satori)
        {
            Assert.False(GC.TryStartNoGCRegion(long.MaxValue));
        }
        else
        {
            Assert.Throws<ArgumentOutOfRangeException>(static () => GC.TryStartNoGCRegion(long.MaxValue));
        }
        Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

        ulong available = (ulong)GC.GetGCMemoryInfo().TotalAvailableMemoryBytes;
        if (available > 0 && available <= (ulong)(long.MaxValue - 64L * MB))
        {
            long overLimit = (long)available + 32L * MB;
            int[] before = Counts();
            Assert.False(GC.TryStartNoGCRegion(overLimit, disallowFullBlockingGC: true));
            AssertSameCounts(before, Counts(), "over physical limit with disallowFullBlockingGC");
            Assert.False(GC.TryStartNoGCRegion(overLimit, disallowFullBlockingGC: false));
            if (s_satori)
            {
                AssertSameCounts(before, Counts(), "over physical limit without disallowFullBlockingGC");
            }
        }

        if (!s_satori ||
            !OperatingSystem.IsWindows() ||
            IntPtr.Size < 8 ||
            !OutOfProcessTest.OutOfProcessTestsSupported)
        {
            return;
        }

        string processPath = Environment.ProcessPath;
        if (string.IsNullOrEmpty(processPath))
        {
            return;
        }

        var psi = new ProcessStartInfo(processPath)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };

        string entryArg = Environment.GetCommandLineArgs()[0];
        if (!Utilities.IsNativeAot && entryArg.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
        {
            psi.ArgumentList.Add(entryArg);
        }

        psi.Environment["NoGCRegionScenarios_PrecommitLimitChild"] = "1";

        ProcessTextOutput output = Process.RunAndCaptureText(psi, TimeSpan.FromMinutes(2));
        Assert.True(output.ExitStatus.ExitCode == 100,
            $"Precommit-limit child exited with {output.ExitStatus.ExitCode}.\nstdout:\n{output.StandardOutput}\nstderr:\n{output.StandardError}");
    }

    private static object s_reclaimableGarbage;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void StageReclaimableLargeArraysOnThread(int count, int bytesPerArray)
    {
        var thread = new Thread(() =>
        {
            var held = new byte[count][];
            for (int i = 0; i < held.Length; i++)
            {
                held[i] = new byte[bytesPerArray];
            }

            Volatile.Write(ref s_reclaimableGarbage, held);
        });
        thread.Start();
        thread.Join();
    }

    private static void RunPrecommitLimitChild()
    {
        if (!OperatingSystem.IsWindows())
        {
            return;
        }

        // Pre-JIT the Start/End/Collect/Allocate helpers before capping commit so JIT native allocations are already done.
        StartRegion(4L * MB, 2L * MB);
        Churn(512 * 1024, new Random(1));
        t_sink = new byte[100 * 1024];
        t_sink = null;
        GC.EndNoGCRegion();
        StageReclaimableLargeArraysOnThread(2, 100 * 1024);
        Volatile.Write(ref s_reclaimableGarbage, null);
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);

        Assert.True(K32GetProcessMemoryInfo(GetCurrentProcess(), out PROCESS_MEMORY_COUNTERS_EX pmc, (uint)Marshal.SizeOf<PROCESS_MEMORY_COUNTERS_EX>()));
        nuint baseCommit = pmc.PrivateUsage;

        IntPtr job = CreateJobObjectW(IntPtr.Zero, null);
        Assert.NotEqual(IntPtr.Zero, job);
        try
        {
            SetJobProcessCommitLimit(job, baseCommit + (nuint)(96 * MB));
            Assert.True(AssignProcessToJobObject(job, GetCurrentProcess()),
                $"AssignProcessToJobObject failed with Win32 error {Marshal.GetLastWin32Error()}");

            // Hold ~50 MB in live LOH regions so ~46 MB of commit remains under the 96 MB cap, while a (56 MB, 16 MB) region needs 60 MB of headroom.
            StageReclaimableLargeArraysOnThread(440, 100 * 1024);
            GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);

            // 1. Mid-shortfall VirtualCommit failure with disallowFullBlockingGC: 0 GCs, claims released, partial commits accounted.
            int[] beforeDisallow = Counts();
            Assert.False(GC.TryStartNoGCRegion(56L * MB, 16L * MB, disallowFullBlockingGC: true));
            AssertSameCounts(beforeDisallow, Counts(), "shortfall OOM with disallowFullBlockingGC");
            Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

            // 2. Unrecoverable shortfall with disallowFullBlockingGC == false: honors the single full-GC retry (1 Gen2, not more),
            //    and Checked VerifyGranules inside that GC validates zero leaked claims and exact commit accounting.
            int gen2BeforeFail = GC.CollectionCount(2);
            Assert.False(GC.TryStartNoGCRegion(56L * MB, 16L * MB, disallowFullBlockingGC: false));
            Assert.Equal(gen2BeforeFail + 1, GC.CollectionCount(2));
            Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

            // Trim back the partial warm granules from the failed retry, then drop the root without collecting yet.
            GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
            Volatile.Write(ref s_reclaimableGarbage, null);

            // 3. Without a GC, the ~50 MB of uncollected regions still block disallowFullBlockingGC == true (0 GCs),
            //    while disallowFullBlockingGC == false reclaims them in 1 full GC and activates the region on retry.
            int[] beforeRecoverDisallow = Counts();
            Assert.False(GC.TryStartNoGCRegion(56L * MB, 16L * MB, disallowFullBlockingGC: true));
            AssertSameCounts(beforeRecoverDisallow, Counts(), "reclaimable shortfall with disallowFullBlockingGC");

            int gen2BeforeRecover = GC.CollectionCount(2);
            Assert.True(GC.TryStartNoGCRegion(56L * MB, 16L * MB, disallowFullBlockingGC: false));
            Assert.Equal(gen2BeforeRecover + 1, GC.CollectionCount(2));
            Assert.Equal(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

            int[] duringRecovered = Counts();
            Churn(20L * MB, new Random(2));
            for (int i = 0; i < 80; i++)
            {
                t_sink = new byte[100 * 1024];
            }

            t_sink = null;
            AssertSameCounts(duringRecovered, Counts(), "allocations inside recovered region");
            GC.EndNoGCRegion();

            SetJobProcessCommitLimit(job, baseCommit + (nuint)(512 * MB));
            GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
        }
        finally
        {
            Volatile.Write(ref s_reclaimableGarbage, null);
            CloseHandle(job);
        }
    }

    private static object s_consumedDuringEntry;

    private static class TestStateSlot
    {
        public const int Pause1StepBudget = 0;
        public const int SimulatedTrimmerAckPolls = 1;
        public const int Pause2CommitSpinUs = 2;
        public const int FailColdCommits = 3;
        public const int FailPageAdds = 4;
        public const int SignalAfterOutsidePrep = 5;
        public const int OutsidePrepReached = 6;
        public const int ResumeToPause2 = 7;
        public const int Pause1SearchBudget = 8;
        public const int Pause1OsCommitBudget = 9;
        public const int Pause1CardlessGranulesOnly = 10;

        public const int QuietPrepPauses = 11;
        public const int ColdCommitsPause1 = 12;
        public const int ColdCommitsOutsidePause = 13;
        public const int ColdCommitsPause2 = 14;
        public const int PageAddsSucceeded = 15;
        public const int PageAddsFailed = 16;
        public const int TargetGranules = 17;
        public const int CachedAtFirstCount = 18;
        public const int UsableAtPause2Start = 19;
        public const int Pause2ElapsedUs = 20;
        public const int Pause1SearchChecks = 21;
        public const int Pause1CardCommitsStarted = 22;
        public const int Pause1PayloadCommitsStarted = 23;
        public const int Pause1ExpiredAt = 24;
        public const int CanDecommitCards = 25;
        public const int UsableBeforeQueueResize = 26;
        public const int UsableAfterQueueResize = 27;
        public const int Length = 28;
    }

    // Where the Pause 1 precommit stopped on its deadline (Satori::PrecommitPoint).
    private static class PrecommitPoint
    {
        public const long Search = 1;
        public const long CardSliceCommit = 2;
        public const long PayloadCommit = 3;
    }

    private static void ResetTestStateInputs(long[] state)
    {
        for (int i = 0; i <= TestStateSlot.Pause1CardlessGranulesOnly; i++)
        {
            Volatile.Write(ref state[i], 0);
        }
    }

    private static void PrepareCachedRegionsOnly()
    {
        CollectCold();
        StageReclaimableLargeArraysOnThread(60, 100 * 1024);
        Volatile.Write(ref s_reclaimableGarbage, null);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);
    }

    private static void CollectCold()
    {
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
        GC.WaitForPendingFinalizers();
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
    }

    private static void TwoPauseEntryAcceptanceChecks()
    {
        RunTestHookChild("NoGCRegionScenarios_AcceptanceChild", trim: true);
        RunTestHookChild("NoGCRegionScenarios_QueueResizeChild", trim: false);
    }

    private static void RunTestHookChild(string childVariable, bool trim)
    {
        if (!s_satori || !OutOfProcessTest.OutOfProcessTestsSupported)
        {
            return;
        }

        string processPath = Environment.ProcessPath;
        if (string.IsNullOrEmpty(processPath))
        {
            return;
        }

        var psi = new ProcessStartInfo(processPath)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };

        string entryArg = Environment.GetCommandLineArgs()[0];
        if (!Utilities.IsNativeAot && entryArg.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
        {
            psi.ArgumentList.Add(entryArg);
        }

        psi.Environment[childVariable] = "1";
        psi.Environment["DOTNET_SatoriNoGcTest"] = "1";
        psi.Environment["DOTNET_gcTrim"] = trim ? "1" : "0";
        psi.Environment["DOTNET_gcGen0"] = "1";

        ProcessTextOutput output = Process.RunAndCaptureText(psi, TimeSpan.FromMinutes(2));
        Assert.True(output.ExitStatus.ExitCode == 100,
            $"{childVariable} exited with {output.ExitStatus.ExitCode}.\nstdout:\n{output.StandardOutput}\nstderr:\n{output.StandardError}");
    }

    // Registers a pinned buffer for the test hooks of the Checked build, or returns null where there are none.
    // The runtime writes to the buffer from then on, so the caller keeps it alive.
    private static long[] RegisterTestState()
    {
        if (IntPtr.Size < 8)
        {
            return null;
        }

        long[] state = GC.AllocateArray<long>(TestStateSlot.Length, pinned: true);
        IntPtr statePtr = Marshal.UnsafeAddrOfPinnedArrayElement(state, 0);

        // Returns false on both Checked and Release builds; Checked sets TargetGranules = -1.
        Assert.False(GC.TryStartNoGCRegion(1L << 61, (long)statePtr, disallowFullBlockingGC: true));
        return state[TestStateSlot.TargetGranules] == -1 ? state : null;
    }

    // Checked builds start the finalization queue small, and the first NoGC entry of a process grows it right before it counts headroom.
    // Stage about 10 warm free granules (five 2-granule arrays, bypassing the 1-granule cache) before that entry, and make the growth
    // take one of them under a commit limit: the entry must count what is left, and activate only if that meets the target.
    // The staging GC leaves 10 usable granules most of the time, but GC internals may take one or cache another, so the checks use
    // the counts that Pause 1 records right before and after the growth. Without the trimmer, nothing decommits after the commit below
    // is measured, which would make room under the commit limit.
    private static void RunQueueResizeChild()
    {
        long[] state = RegisterTestState();
        if (state is null)
        {
            return;
        }

        CollectCold();
        StageReclaimableLargeArraysOnThread(5, 4060 * 1024);
        Volatile.Write(ref s_reclaimableGarbage, null);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);

        if (OperatingSystem.IsWindows())
        {
            // Run once what runs under the commit limit, so that compiling it does not commit memory there.
            ResetTestStateInputs(state);
            Assert.Equal(0, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(state[TestStateSlot.QuietPrepPauses] == 0, state[TestStateSlot.TargetGranules] == -1);

            Assert.True(K32GetProcessMemoryInfo(GetCurrentProcess(), out PROCESS_MEMORY_COUNTERS_EX pmc0, (uint)Marshal.SizeOf<PROCESS_MEMORY_COUNTERS_EX>()));
            nuint baseCommit0 = pmc0.PrivateUsage;
            IntPtr job0 = CreateJobObjectW(IntPtr.Zero, null);
            Assert.NotEqual(IntPtr.Zero, job0);
            try
            {
                // Cap commit below the 128 KiB that the queue commits in a cold granule, so it falls back to TryClaimWarmRegion
                // and takes a warm granule. FailColdCommits + FailPageAdds block any top-up.
                SetJobProcessCommitLimit(job0, baseCommit0 + 16 * 1024);
                Assert.True(AssignProcessToJobObject(job0, GetCurrentProcess()),
                    $"AssignProcessToJobObject failed with Win32 error {Marshal.GetLastWin32Error()}");

                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1StepBudget] = 32;
                state[TestStateSlot.FailColdCommits] = 16;
                state[TestStateSlot.FailPageAdds] = 16;
                bool started = GC.TryStartNoGCRegion(16L * MB, 8L * MB, disallowFullBlockingGC: true);
                if (started)
                {
                    GC.EndNoGCRegion();
                }

                Assert.Equal(1, state[TestStateSlot.UsableBeforeQueueResize] - state[TestStateSlot.UsableAfterQueueResize]);
                Assert.Equal(state[TestStateSlot.UsableAfterQueueResize] >= state[TestStateSlot.TargetGranules], started);
                Assert.Equal(started ? 1 : 2, state[TestStateSlot.QuietPrepPauses]);

                // Lift the commit cap: Pause 1 tops up exactly what is missing, and the grown queue takes nothing more.
                SetJobProcessCommitLimit(job0, baseCommit0 + (nuint)(2048L * MB));

                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1StepBudget] = 32;
                Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB, disallowFullBlockingGC: true));
                GC.EndNoGCRegion();
                Assert.Equal(state[TestStateSlot.UsableBeforeQueueResize], state[TestStateSlot.UsableAfterQueueResize]);
                Assert.Equal(1, state[TestStateSlot.QuietPrepPauses]);
                Assert.Equal(Math.Max(0, state[TestStateSlot.TargetGranules] - state[TestStateSlot.UsableAfterQueueResize]), state[TestStateSlot.ColdCommitsPause1]);
            }
            finally
            {
                CloseHandle(job0);
            }
        }
        else
        {
            // Without a commit limit the queue usually commits a cold granule, but it takes a warm one if that is the highest free granule.
            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 32;
            Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB));
            GC.EndNoGCRegion();
            Assert.InRange(state[TestStateSlot.UsableBeforeQueueResize] - state[TestStateSlot.UsableAfterQueueResize], 0, 1);
            Assert.Equal(1, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(Math.Max(0, state[TestStateSlot.TargetGranules] - state[TestStateSlot.UsableAfterQueueResize]), state[TestStateSlot.ColdCommitsPause1]);
        }

        GC.KeepAlive(state);
    }

    private static void RunAcceptanceChecksChild()
    {
        long[] state = RegisterTestState();
        if (state is null)
        {
            return;
        }

        // The first entry grows the finalization queue (Checked) and commits the headroom that the warm entry below starts from.
        ResetTestStateInputs(state);
        Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB));
        GC.EndNoGCRegion();

        // 1. Acknowledged warm entry: 1 preparation pause and 0 cold commits.
        ResetTestStateInputs(state);
        state[TestStateSlot.Pause1StepBudget] = 10;
        Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB));
        GC.EndNoGCRegion();
        Assert.Equal(1, state[TestStateSlot.QuietPrepPauses]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsOutsidePause]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause2]);

        // 2a. Delayed acknowledgement within Pause 1 budget, cache already meets target, no allocation:
        //     1 pause, 0 extra cold commits, no trimmer work overlapping ACTIVE.
        PrepareCachedRegionsOnly();
        ResetTestStateInputs(state);
        state[TestStateSlot.Pause1StepBudget] = 6;
        state[TestStateSlot.SimulatedTrimmerAckPolls] = 3;
        Assert.True(GC.TryStartNoGCRegion(2L * MB, 1L * MB));
        Thread.Sleep(2);
        GC.EndNoGCRegion();
        Assert.True(state[TestStateSlot.CachedAtFirstCount] >= state[TestStateSlot.TargetGranules],
            $"expected cached regions ({state[TestStateSlot.CachedAtFirstCount]}) >= target ({state[TestStateSlot.TargetGranules]})");
        Assert.Equal(1, state[TestStateSlot.QuietPrepPauses]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsOutsidePause]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause2]);

        // 2b. Delayed acknowledgement past Pause 1 budget, cache already meets target, no allocation:
        //     2 pauses, 0 extra cold commits, no trimmer work overlapping ACTIVE.
        PrepareCachedRegionsOnly();
        ResetTestStateInputs(state);
        state[TestStateSlot.Pause1StepBudget] = 2;
        state[TestStateSlot.SimulatedTrimmerAckPolls] = 5;
        Assert.True(GC.TryStartNoGCRegion(2L * MB, 1L * MB));
        Thread.Sleep(2);
        GC.EndNoGCRegion();
        Assert.True(state[TestStateSlot.CachedAtFirstCount] >= state[TestStateSlot.TargetGranules],
            $"expected cached regions ({state[TestStateSlot.CachedAtFirstCount]}) >= target ({state[TestStateSlot.TargetGranules]})");
        Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsOutsidePause]);
        Assert.Equal(0, state[TestStateSlot.ColdCommitsPause2]);

        if (GC.GetGCMemoryInfo().TotalCommittedBytes == 0)
        {
            // Coarse commit granularity (e.g. THP where granules cannot decommit): cold-deficit checks below require sparse granules.
            GC.KeepAlive(state);
            return;
        }

        // 3. Small deficit: met and activated in the first pause.
        CollectCold();
        ResetTestStateInputs(state);
        state[TestStateSlot.Pause1StepBudget] = 6;
        Assert.True(GC.TryStartNoGCRegion(2L * MB, 1L * MB));
        GC.EndNoGCRegion();
        long totalCheck3ColdCommits =
            state[TestStateSlot.ColdCommitsPause1] +
            state[TestStateSlot.ColdCommitsOutsidePause] +
            state[TestStateSlot.ColdCommitsPause2];
        if (OperatingSystem.IsWindows())
        {
            Assert.True(totalCheck3ColdCommits > 0, "CollectCold should leave granules cold on Windows");
        }

        if (totalCheck3ColdCommits > 0)
        {
            Assert.Equal(1, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(state[TestStateSlot.TargetGranules], state[TestStateSlot.ColdCommitsPause1]);
            Assert.Equal(0, state[TestStateSlot.ColdCommitsOutsidePause]);
            Assert.Equal(0, state[TestStateSlot.ColdCommitsPause2]);

            // 3b. Pause 1 deadline expiry during cold-granule search (after bitmap word 0 has no cold free granules):
            //     stops searching without starting any OS commit or reporting OOM, then finishes untimed in EE-running prep + Pause 2.
            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 128;
            Assert.True(GC.TryStartNoGCRegion(128L * MB, 64L * MB));
            GC.EndNoGCRegion();

            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1SearchBudget] = 2; // allow bitmap word 0 (all warm), expire on word 1
            int gen2Before = GC.CollectionCount(2);
            Assert.True(GC.TryStartNoGCRegion(140L * MB, 64L * MB));
            GC.EndNoGCRegion();
            Assert.Equal(PrecommitPoint.Search, state[TestStateSlot.Pause1ExpiredAt]);
            Assert.Equal(2, state[TestStateSlot.Pause1SearchChecks]);
            Assert.Equal(0, state[TestStateSlot.Pause1CardCommitsStarted]);
            Assert.Equal(0, state[TestStateSlot.Pause1PayloadCommitsStarted]);
            Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
            Assert.Equal(gen2Before, GC.CollectionCount(2));
            Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);

            // 3c. Pause 1 deadline expiry right before an OS commit stops without OOM, returns the granule still cold, and the entry
            //     finishes untimed in EE-running prep + Pause 2. A cold granule has its card slice when the slice shares an OS page with
            //     a granule outside its trim run, or with the header, or when the granule was freed partially committed and not trimmed.
            //     Where card slices are decommitted, Pause 1 takes only granules without one, so their first OS commit is the card slice
            //     and the second is the payload.
            if (state[TestStateSlot.CanDecommitCards] != 0)
            {
                // Before the card-slice commit: nothing is committed.
                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1CardlessGranulesOnly] = 1;
                state[TestStateSlot.Pause1OsCommitBudget] = 1; // expire before the 1st OS commit
                gen2Before = GC.CollectionCount(2);
                Assert.True(GC.TryStartNoGCRegion(148L * MB, 64L * MB));
                GC.EndNoGCRegion();
                Assert.Equal(PrecommitPoint.CardSliceCommit, state[TestStateSlot.Pause1ExpiredAt]);
                Assert.Equal(0, state[TestStateSlot.Pause1CardCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.Pause1PayloadCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
                Assert.Equal(gen2Before, GC.CollectionCount(2));
                Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);

                // Between the card-slice commit and the payload commit: the slice stays committed and the granule goes back cold.
                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1CardlessGranulesOnly] = 1;
                state[TestStateSlot.Pause1OsCommitBudget] = 2; // allow the 1st OS commit, expire before the 2nd
                gen2Before = GC.CollectionCount(2);
                Assert.True(GC.TryStartNoGCRegion(156L * MB, 64L * MB));
                GC.EndNoGCRegion();
                Assert.Equal(PrecommitPoint.PayloadCommit, state[TestStateSlot.Pause1ExpiredAt]);
                Assert.Equal(1, state[TestStateSlot.Pause1CardCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.Pause1PayloadCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
                Assert.Equal(gen2Before, GC.CollectionCount(2));
                Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
            }
            else
            {
                // Every granule has its card slice: the first OS commit is the payload.
                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1OsCommitBudget] = 1; // expire before the 1st OS commit
                gen2Before = GC.CollectionCount(2);
                Assert.True(GC.TryStartNoGCRegion(148L * MB, 64L * MB));
                GC.EndNoGCRegion();
                Assert.Equal(PrecommitPoint.PayloadCommit, state[TestStateSlot.Pause1ExpiredAt]);
                Assert.Equal(0, state[TestStateSlot.Pause1CardCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.Pause1PayloadCommitsStarted]);
                Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
                Assert.Equal(gen2Before, GC.CollectionCount(2));
                Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
            }

            // 4. Larger deficit: partial Pause 1 commit within soft budget, remainder prepared once while EE runs, activated in Pause 2.
            CollectCold();
            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 3; // 1 count + 2 cold commits in Pause 1, remaining 8 outside pause
            Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB));
            GC.EndNoGCRegion();
            Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(2, state[TestStateSlot.ColdCommitsPause1]);
            Assert.True(state[TestStateSlot.ColdCommitsOutsidePause] >= state[TestStateSlot.TargetGranules] - 2);
            long check4Residual = Math.Max(0, state[TestStateSlot.TargetGranules] - state[TestStateSlot.UsableAtPause2Start]);
            Assert.Equal(check4Residual, state[TestStateSlot.ColdCommitsPause2]);

            // 5. Controlled consumption before the final recount: helper consumes 3 prepared granules between outside prep and Pause 2;
            //    Pause 2 commits the exact residual even when exceeding 1 ms, with no third preparation pause.
            CollectCold();
            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 2; // 1 count + 1 cold commit in Pause 1
            state[TestStateSlot.SignalAfterOutsidePrep] = 1;
            state[TestStateSlot.Pause2CommitSpinUs] = 600; // 3 * 600 us > 1000 us (1 ms)

            var consumer = new Thread(() =>
            {
                while (Volatile.Read(ref state[TestStateSlot.OutsidePrepReached]) == 0)
                {
                    Thread.Yield();
                }

                // Each 1.5 MB LOH array requires its own 2 MB region, deterministically consuming 3 warm granules.
                var consumed = new byte[3][];
                for (int i = 0; i < consumed.Length; i++)
                {
                    consumed[i] = new byte[1500 * 1024];
                }

                Volatile.Write(ref s_consumedDuringEntry, consumed);
                Volatile.Write(ref state[TestStateSlot.ResumeToPause2], 1);
            });
            consumer.Start();
            try
            {
                Assert.True(GC.TryStartNoGCRegion(16L * MB, 8L * MB));
                GC.EndNoGCRegion();
            }
            finally
            {
                Volatile.Write(ref state[TestStateSlot.ResumeToPause2], 1);
                consumer.Join();
                Volatile.Write(ref s_consumedDuringEntry, null);
            }

            long expectedResidual = state[TestStateSlot.TargetGranules] - state[TestStateSlot.UsableAtPause2Start];
            Assert.True(expectedResidual >= 3, $"expected >= 3 consumed granules before Pause 2, got residual {expectedResidual}");
            Assert.Equal(expectedResidual, state[TestStateSlot.ColdCommitsPause2]);
            Assert.True(state[TestStateSlot.Pause2ElapsedUs] >= 1200,
                $"expected Pause 2 to succeed past 1 ms without a third pause, elapsed {state[TestStateSlot.Pause2ElapsedUs]} us");
            Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);

            // 6a & 6b. No progress possible (cold commit failure with partial warm headroom < target):
            //          respects disallowFullBlockingGC, runs at most 1 fallback full GC otherwise, and never activates short of target.
            CollectCold();
            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 10;
            Assert.True(GC.TryStartNoGCRegion(2L * MB, 1L * MB));
            GC.EndNoGCRegion();

            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 10;
            state[TestStateSlot.FailColdCommits] = 1_000_000;
            gen2Before = GC.CollectionCount(2);
            Assert.False(GC.TryStartNoGCRegion(16L * MB, 8L * MB, disallowFullBlockingGC: true));
            Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(0, GC.CollectionCount(2) - gen2Before);
            Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

            ResetTestStateInputs(state);
            state[TestStateSlot.Pause1StepBudget] = 10;
            state[TestStateSlot.FailColdCommits] = 1_000_000;
            gen2Before = GC.CollectionCount(2);
            Assert.False(GC.TryStartNoGCRegion(16L * MB, 8L * MB, disallowFullBlockingGC: false));
            Assert.Equal(4, state[TestStateSlot.QuietPrepPauses]);
            Assert.Equal(1, GC.CollectionCount(2) - gen2Before);
            Assert.NotEqual(GCLatencyMode.NoGCRegion, GCSettings.LatencyMode);

            // 6c & 4b. Page-add failure vs recovery on a request exceeding the single initial 1 GB page,
            //          plus Pause 1 budget expiration right after the initial map scan (Pause1StepBudget = 1 -> 0 Pause 1 commits).
            if (GC.GetGCMemoryInfo().TotalAvailableMemoryBytes >= 2560L * MB)
            {
                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1StepBudget] = 1;
                state[TestStateSlot.FailPageAdds] = 1_000_000;
                gen2Before = GC.CollectionCount(2);
                Assert.False(GC.TryStartNoGCRegion(560L * MB, disallowFullBlockingGC: true));
                Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
                Assert.True(state[TestStateSlot.PageAddsFailed] >= 1);
                Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
                Assert.Equal(0, GC.CollectionCount(2) - gen2Before);

                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1StepBudget] = 1;
                state[TestStateSlot.FailPageAdds] = 1_000_000;
                gen2Before = GC.CollectionCount(2);
                Assert.False(GC.TryStartNoGCRegion(560L * MB, disallowFullBlockingGC: false));
                Assert.True(state[TestStateSlot.PageAddsFailed] >= 1);
                Assert.Equal(4, state[TestStateSlot.QuietPrepPauses]);
                Assert.Equal(1, GC.CollectionCount(2) - gen2Before);

                ResetTestStateInputs(state);
                state[TestStateSlot.Pause1StepBudget] = 1;
                Assert.True(GC.TryStartNoGCRegion(560L * MB));
                GC.EndNoGCRegion();
                Assert.Equal(0, state[TestStateSlot.ColdCommitsPause1]);
                Assert.True(state[TestStateSlot.PageAddsSucceeded] >= 1);
                Assert.Equal(2, state[TestStateSlot.QuietPrepPauses]);
            }
        }

        GC.KeepAlive(state);
    }

    private static void SetJobProcessCommitLimit(IntPtr job, nuint processMemoryLimit)
    {
        const int JobObjectExtendedLimitInformation = 9;
        const uint JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x00000100;

        var info = new JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        info.ProcessMemoryLimit = processMemoryLimit;
        Assert.True(SetInformationJobObject(job, JobObjectExtendedLimitInformation, ref info, (uint)Marshal.SizeOf<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>()),
            $"SetInformationJobObject failed with Win32 error {Marshal.GetLastWin32Error()}");
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PROCESS_MEMORY_COUNTERS_EX
    {
        public uint cb;
        public uint PageFaultCount;
        public nuint PeakWorkingSetSize;
        public nuint WorkingSetSize;
        public nuint QuotaPeakPagedPoolUsage;
        public nuint QuotaPagedPoolUsage;
        public nuint QuotaPeakNonPagedPoolUsage;
        public nuint QuotaNonPagedPoolUsage;
        public nuint PagefileUsage;
        public nuint PeakPagefileUsage;
        public nuint PrivateUsage;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JOBOBJECT_BASIC_LIMIT_INFORMATION
    {
        public long PerProcessUserTimeLimit;
        public long PerJobUserTimeLimit;
        public uint LimitFlags;
        public nuint MinimumWorkingSetSize;
        public nuint MaximumWorkingSetSize;
        public uint ActiveProcessLimit;
        public nuint Affinity;
        public uint PriorityClass;
        public uint SchedulingClass;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct IO_COUNTERS
    {
        public ulong ReadOperationCount;
        public ulong WriteOperationCount;
        public ulong OtherOperationCount;
        public ulong ReadTransferCount;
        public ulong WriteTransferCount;
        public ulong OtherTransferCount;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION
    {
        public JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
        public IO_COUNTERS IoInfo;
        public nuint ProcessMemoryLimit;
        public nuint JobMemoryLimit;
        public nuint PeakProcessMemoryUsed;
        public nuint PeakJobMemoryUsed;
    }

    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentProcess();

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool K32GetProcessMemoryInfo(IntPtr process, out PROCESS_MEMORY_COUNTERS_EX ppsmemCounters, uint cb);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr CreateJobObjectW(IntPtr lpJobAttributes, string lpName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetInformationJobObject(IntPtr hJob, int jobObjectInfoClass, ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION lpJobObjectInfo, uint cbJobObjectInfoLength);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool AssignProcessToJobObject(IntPtr hJob, IntPtr hProcess);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    private enum RunMode
    {
        All,
        Fast,
        Quick,
        Stress,
    }
}
