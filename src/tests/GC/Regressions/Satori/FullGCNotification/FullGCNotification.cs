// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Threading;
using Xunit;

// Full GC notifications in Satori. (see SatoriFullGCNotification.cpp)
// FullGCNotification runs with default settings. The Gen2Only variants disable Gen1 (DOTNET_gcGen1=0),
// so that every GC is a Gen2 that the allocation budget predicts, with and without concurrent marking.
public static class FullGCNotification
{
    private const int TimeoutMs = 60_000;
    private const int AllocationStep = 64 * 1024;
    private const int GarbageSize = 1000;
    // a power of 2, so that the ring index can be masked
    private const int GarbageSlots = 4096;
    // larger than a region, thus allocated directly in Gen2
    private const int HugeSize = 4 * 1024 * 1024;

    // Garbage escapes into this ring, so that the thread-local GC cannot reclaim it and allocations spend the GC budget.
    private static readonly byte[]?[] s_garbage = new byte[GarbageSlots][];
    private static int s_garbageIndex;
    private static object? s_cache;

    public static bool IsSatori => GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? value) && value is true;

    public static bool IsGen2OnlySatori => IsSatori && Environment.GetEnvironmentVariable("DOTNET_gcGen1") == "0";

    // A conservative stack scan may keep a dropped cache alive.
    private static bool IsPreciseStackScan => Environment.GetEnvironmentVariable("DOTNET_gcConservative") is null or "0";

    [ConditionalFact(typeof(FullGCNotification), nameof(IsSatori))]
    public static void RegistrationStates()
    {
        Assert.Equal(GCNotificationStatus.NotApplicable, GC.WaitForFullGCApproach(0));
        Assert.Equal(GCNotificationStatus.NotApplicable, GC.WaitForFullGCComplete(0));
        GC.CancelFullGCNotification();

        GC.Collect();
        GC.RegisterForFullGCNotification(50, 50);
        try
        {
            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCApproach(0));
            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCComplete(0));

            // An induced Gen2 is not announced, and with no approach pending it completes nothing.
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);
            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCApproach(0));
            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCComplete(0));

            AllocateUntil(() => GC.WaitForFullGCApproach(0) == GCNotificationStatus.Succeeded, "an approaching full GC", AllocateGarbage);

            // Registering again clears the pending approach.
            GC.RegisterForFullGCNotification(50, 50);
            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCApproach(0));
        }
        finally
        {
            GC.CancelFullGCNotification();
        }

        Assert.Equal(GCNotificationStatus.NotApplicable, GC.WaitForFullGCApproach(0));
        Assert.Equal(GCNotificationStatus.NotApplicable, GC.WaitForFullGCComplete(0));
        GC.CancelFullGCNotification();
    }

    [ConditionalFact(typeof(FullGCNotification), nameof(IsGen2OnlySatori))]
    public static void ApproachPrecedesPredictedFullGC()
    {
        GC.Collect();
        GC.RegisterForFullGCNotification(99, 99);
        try
        {
            for (int round = 0; round < 3; round++)
            {
                WeakReference cache = CreateCache();
                int gen2 = GC.CollectionCount(2);
                AllocateUntil(
                    () => GC.WaitForFullGCApproach(0) == GCNotificationStatus.Succeeded,
                    $"an approaching full GC in round {round}",
                    () =>
                    {
                        AllocateGarbage();
                        Assert.True(GC.CollectionCount(2) == gen2, $"Round {round}: a full GC completed before it was announced.");
                    });

                // The approach stays signaled until its Gen2 completes.
                Assert.Equal(GCNotificationStatus.Succeeded, GC.WaitForFullGCApproach(0));

                // The approach came early enough for the cache to be dropped before the Gen2 marks anything.
                s_cache = null;
                AllocateUntil(() => GC.WaitForFullGCComplete(0) == GCNotificationStatus.Succeeded, $"the full GC to complete in round {round}", AllocateGarbage);

                // The completion stays signaled until the next approach.
                Assert.Equal(GCNotificationStatus.Succeeded, GC.WaitForFullGCComplete(0));
                Assert.True(GC.CollectionCount(2) > gen2, $"Round {round}: completion was signaled without a full GC.");
                if (IsPreciseStackScan)
                {
                    Assert.False(cache.IsAlive, $"Round {round}: the cache dropped at the approach survived the full GC.");
                }
            }
        }
        finally
        {
            GC.CancelFullGCNotification();
        }
    }

    // The usage that the documentation suggests: a listener drops caches when notified and then induces the GC itself.
    [ConditionalTheory(typeof(FullGCNotification), nameof(IsSatori))]
    [InlineData(true)]
    [InlineData(false)]
    public static void ListenerDropsCacheAndCollects(bool blocking)
    {
        GC.Collect();
        WeakReference cache = CreateCache();
        GCNotificationStatus approach = GCNotificationStatus.Failed;
        GCNotificationStatus complete = GCNotificationStatus.Failed;
        int gen2AtApproach = 0;
        int gen2AtComplete = 0;
        bool cacheAlive = true;

        GC.RegisterForFullGCNotification(99, 99);
        Thread listener = new Thread(() =>
        {
            approach = GC.WaitForFullGCApproach(TimeoutMs);
            if (approach == GCNotificationStatus.Succeeded)
            {
                s_cache = null;
                gen2AtApproach = GC.CollectionCount(2);
                GC.Collect(2, GCCollectionMode.Forced, blocking: blocking);
                complete = GC.WaitForFullGCComplete(TimeoutMs);
                gen2AtComplete = GC.CollectionCount(2);
                cacheAlive = cache.IsAlive;
            }
        })
        {
            IsBackground = true
        };

        listener.Start();
        try
        {
            AllocateUntil(() => listener.Join(0), "the listener", AllocateGarbage);
        }
        finally
        {
            GC.CancelFullGCNotification();
        }

        Assert.True(listener.Join(TimeoutMs), "The listener did not finish.");
        Assert.Equal(GCNotificationStatus.Succeeded, approach);
        Assert.Equal(GCNotificationStatus.Succeeded, complete);
        Assert.True(gen2AtComplete > gen2AtApproach, $"Gen2 count {gen2AtApproach} at the approach, {gen2AtComplete} at the completion.");
        if (IsPreciseStackScan)
        {
            Assert.False(cacheAlive, "The cache dropped at the approach survived the full GC.");
        }
    }

    // An induced concurrent Gen2 orders its start against an in-flight budget notification: either the approach is
    // published before that Gen2 starts, or it is dropped and never appears mid-Gen2.
    [ConditionalFact(typeof(FullGCNotification), nameof(IsGen2OnlySatori))]
    public static void InducedConcurrentFullGCOrdersAgainstApproach()
    {
        Node graph = CreateLiveGraph();
        using AutoResetEvent startRound = new AutoResetEvent(false);
        using AutoResetEvent roundParked = new AutoResetEvent(false);
        int state = 0; // 0: parked, 1: allocating, 2: exit

        Thread allocator = new Thread(() =>
        {
            while (true)
            {
                startRound.WaitOne();
                if (Volatile.Read(ref state) == 2)
                {
                    return;
                }

                while (Volatile.Read(ref state) == 1)
                {
                    AllocateGarbage();
                }

                roundParked.Set();
            }
        })
        {
            IsBackground = true
        };

        allocator.Start();
        try
        {
            for (int round = 0; round < 16; round++)
            {
                GC.Collect(2, GCCollectionMode.Forced, blocking: true);
                int gen2Before = GC.CollectionCount(2);
                GC.RegisterForFullGCNotification(99, 99);
                try
                {
                    Volatile.Write(ref state, 1);
                    startRound.Set();
                    Thread.SpinWait(500 << (round & 3));

                    GC.Collect(2, GCCollectionMode.Forced, blocking: false);
                    GCNotificationStatus approachAfterStart = GC.WaitForFullGCApproach(0);
                    int gen2AfterStart = GC.CollectionCount(2);

                    Volatile.Write(ref state, 0);
                    Assert.True(roundParked.WaitOne(TimeoutMs), "The allocator did not park.");

                    if (gen2AfterStart == gen2Before &&
                        GC.CollectionCount(2) == gen2Before &&
                        approachAfterStart == GCNotificationStatus.Timeout)
                    {
                        Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCApproach(0));
                        long deadline = Environment.TickCount64 + TimeoutMs;
                        while (GC.CollectionCount(2) == gen2Before)
                        {
                            Assert.True(Environment.TickCount64 < deadline, "The concurrent full GC did not complete.");
                            GC.Collect(2, GCCollectionMode.Forced, blocking: false);
                            Thread.Yield();
                        }

                        if (GC.CollectionCount(2) == gen2Before + 1)
                        {
                            Assert.Equal(GCNotificationStatus.Timeout, GC.WaitForFullGCComplete(0));
                        }
                    }
                }
                finally
                {
                    GC.CancelFullGCNotification();
                }
            }
        }
        finally
        {
            Volatile.Write(ref state, 2);
            startRound.Set();
            Assert.True(allocator.Join(TimeoutMs), "The allocator did not exit.");
            GC.KeepAlive(graph);
        }
    }

    // The waits must let GCs proceed, the GCs that end them included, while keeping roots on the waiting stacks alive.
    [ConditionalFact(typeof(FullGCNotification), nameof(IsSatori))]
    public static void BlockedWaitersDoNotBlockGC()
    {
        GCNotificationStatus approach = GCNotificationStatus.Failed;
        GCNotificationStatus complete = GCNotificationStatus.Failed;
        using ManualResetEventSlim approachReady = new ManualResetEventSlim(false);
        using ManualResetEventSlim completeReady = new ManualResetEventSlim(false);
        WeakReference approachRoot = new WeakReference(null);
        WeakReference completeRoot = new WeakReference(null);

        Thread approachWaiter = new Thread(() =>
        {
            object liveOnStack = CreateWaiterRoot(approachRoot);
            approachReady.Set();
            approach = GC.WaitForFullGCApproach(-1);
            GC.KeepAlive(liveOnStack);
        })
        {
            IsBackground = true
        };

        Thread completeWaiter = new Thread(() =>
        {
            object liveOnStack = CreateWaiterRoot(completeRoot);
            completeReady.Set();
            complete = GC.WaitForFullGCComplete(-1);
            GC.KeepAlive(liveOnStack);
        })
        {
            IsBackground = true
        };

        GC.RegisterForFullGCNotification(1, 1);
        try
        {
            approachWaiter.Start();
            completeWaiter.Start();
            Assert.True(approachReady.Wait(TimeoutMs), "The approach waiter did not start.");
            Assert.True(completeReady.Wait(TimeoutMs), "The completion waiter did not start.");
            Thread.Sleep(100);

            // Induced GCs are not announced. If a waiter blocked GCs, this would hang.
            int gen2 = GC.CollectionCount(2);
            for (int i = 0; i < 3; i++)
            {
                GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
            }

            Assert.True(GC.CollectionCount(2) >= gen2 + 3, "The induced full GCs did not complete.");
            Assert.True(approachRoot.IsAlive, "The object on the approach waiter's stack was collected during the wait.");
            Assert.True(completeRoot.IsAlive, "The object on the completion waiter's stack was collected during the wait.");
        }
        finally
        {
            GC.CancelFullGCNotification();
        }

        Assert.True(approachWaiter.Join(TimeoutMs), "Cancellation did not wake the approach waiter.");
        Assert.True(completeWaiter.Join(TimeoutMs), "Cancellation did not wake the completion waiter.");
        Assert.Equal(GCNotificationStatus.Canceled, approach);
        Assert.Equal(GCNotificationStatus.Canceled, complete);
    }

    // Huge objects are allocated directly in Gen2 and do not spend the Gen1 budget, but they can still bring a Gen2.
    // One huge allocation may cross the approach and the GC thresholds at once, so this checks only that the pair is signaled.
    [ConditionalFact(typeof(FullGCNotification), nameof(IsSatori))]
    public static void HugeAllocationsBringFullGC()
    {
        byte[]?[] huge = new byte[4][];
        int next = 0;
        Action allocateHuge = () => huge[next++ & (huge.Length - 1)] = new byte[HugeSize];

        GC.Collect();
        GC.RegisterForFullGCNotification(99, 99);
        try
        {
            int gen2 = GC.CollectionCount(2);
            AllocateUntil(() => GC.WaitForFullGCApproach(0) == GCNotificationStatus.Succeeded, "an approaching full GC", allocateHuge);
            AllocateUntil(() => GC.WaitForFullGCComplete(0) == GCNotificationStatus.Succeeded, "the full GC to complete", allocateHuge);
            Assert.True(GC.CollectionCount(2) > gen2, "Completion was signaled without a full GC.");
        }
        finally
        {
            GC.CancelFullGCNotification();
        }

        GC.KeepAlive(huge);
    }

    private static void AllocateUntil(Func<bool> done, string what, Action allocate)
    {
        long deadline = Environment.TickCount64 + TimeoutMs;
        long steps = 0;
        while (!done())
        {
            Assert.True(Environment.TickCount64 < deadline, $"Timed out waiting for {what} after {steps} allocation steps.");
            allocate();
            steps++;
        }
    }

    private static void AllocateGarbage()
    {
        for (int allocated = 0; allocated < AllocationStep; allocated += GarbageSize)
        {
            s_garbage[s_garbageIndex++ & (GarbageSlots - 1)] = new byte[GarbageSize];
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static WeakReference CreateCache()
    {
        object[] cache = new object[1024];
        for (int i = 0; i < cache.Length; i++)
        {
            cache[i] = new byte[100];
        }

        s_cache = cache;
        return new WeakReference(cache);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object CreateWaiterRoot(WeakReference tracker)
    {
        object root = new byte[100];
        tracker.Target = root;
        return root;
    }

    // Exceeds Satori's 1 MB Release concurrent-marking threshold so non-blocking Gen2 collections run concurrently.
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static Node CreateLiveGraph()
    {
        Node head = new Node();
        for (int i = 1; i < 65_536; i++)
        {
            head = new Node { Next = head };
        }

        return head;
    }

    private sealed class Node
    {
        public Node? Next;
    }
}
