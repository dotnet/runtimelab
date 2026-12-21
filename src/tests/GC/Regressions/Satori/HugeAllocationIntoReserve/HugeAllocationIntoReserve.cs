// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Threading;
using Xunit;

// A huge allocation that would take the heap into the reserve below the hard limit starts a GC before it commits the memory.
// In the low latency mode that GC is concurrent. The allocation has helped the GCs before it checks the memory, and the app
// does not allocate after it, so only a GC worker can run that GC. It has to finish anyway.
public static class HugeAllocationIntoReserve
{
    private const long MiB = 1024 * 1024;
    private const long Limit = 256 * MiB;
    // The heap keeps 5% of the hard limit in reserve, and a huge object takes a region of whole 2 MiB granules.
    private const long Reserve = Limit / 20;
    private const long Granule = 2 * MiB;
    private const int TimeoutMs = 10_000;

    [Fact]
    public static void TestEntryPoint()
    {
        if (!Environment.Is64BitProcess ||
            !GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return;
        }

        GCSettings.LatencyMode = GCLatencyMode.SustainedLowLatency;
        AfterCollection();
        AfterLimitDrop();
    }

    private static void AfterCollection()
    {
        AppContext.SetData("GCHeapHardLimit", (ulong)Limit);
        GC.RefreshMemoryLimit();
        Assert.Equal(Limit, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);

        // The GC reads the memory status for the new limit, and its workers go to sleep after it.
        // The wait is compiled before the huge allocation, so that nothing allocates after it.
        GC.Collect();
        WaitForCollection(GC.CollectionCount(1), timeoutMs: 1);
        Thread.Sleep(500);

        AllocateIntoReserve();
    }

    // The heap reads the memory status again when it has committed half of what was available at the last read. A lower limit
    // does not wait for that, and a huge allocation into the new reserve starts a GC without a GC after the refresh.
    private static void AfterLimitDrop()
    {
        // An aggressive GC releases the memory of the huge object before, and the GC after it reads the memory status
        // when there is plenty of room below the limit.
        AppContext.SetData("GCHeapHardLimit", (ulong)(4 * Limit));
        GC.RefreshMemoryLimit();
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
        GC.Collect();
        Thread.Sleep(500);

        AppContext.SetData("GCHeapHardLimit", (ulong)Limit);
        GC.RefreshMemoryLimit();
        Assert.Equal(Limit, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);

        AllocateIntoReserve();
    }

    private static void AllocateIntoReserve()
    {
        long committed = GC.GetGCMemoryInfo().TotalCommittedBytes;
        Assert.True(committed < Limit / 2, $"{committed} bytes committed before the huge allocation");

        // The region ends in the middle of the reserve: it needs more than is available above the reserve, and less than is left to the limit.
        long regionSize = (Limit - committed - Reserve / 2) / Granule * Granule;
        int collections = GC.CollectionCount(1);
        byte[] huge = new byte[regionSize - MiB];

        bool finished = WaitForCollection(collections, TimeoutMs);
        GC.KeepAlive(huge);
        Assert.True(finished, $"no GC finished in {TimeoutMs} ms after a huge allocation of {regionSize - MiB} bytes, {committed} bytes committed before it");
    }

    [MethodImpl(MethodImplOptions.NoInlining | MethodImplOptions.AggressiveOptimization)]
    private static bool WaitForCollection(int collections, int timeoutMs)
    {
        long deadline = Environment.TickCount64 + timeoutMs;
        while (GC.CollectionCount(1) == collections)
        {
            if (Environment.TickCount64 >= deadline)
            {
                return false;
            }

            Thread.Sleep(10);
        }

        return true;
    }
}
