// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Threading;
using Xunit;

// A huge allocation that would cross the hard limit if it committed its memory first runs a GC that releases the free memory.
// Not when a run of free memory can take the object with nothing to commit: the allocation commits nothing then,
// and the GC would release that very run. That holds also when the heap has committed all that the limit allows.
//
// The run is where an object of the same length was. A huge object takes a region of whole 2 MiB granules, and the region header
// takes the start of the first one. An object that fills its region to the end leaves a run that is committed in full. A 64 MiB array
// does not: its region has one more granule, and only the start of it is committed, for the end of the array.
public static class HugeAllocationIntoWarmRun
{
    private const int MiB = 1024 * 1024;
    private const int FillsRegion = 64 * MiB - 48 * 1024;
    private const int EndsInLastGranule = 64 * MiB;
    private const int MaxAttempts = 4;
    private static readonly TimeSpan s_timeout = TimeSpan.FromMinutes(2);

    private static volatile bool s_helperReady;
    private static volatile bool s_go;
    private static volatile bool s_cancel;
    private static int s_collectionsAfter;
    private static Exception? s_failure;

    [Theory]
    [InlineData(FillsRegion, 32)]
    [InlineData(EndsInLastGranule, 32)]
    [InlineData(FillsRegion, 0)]
    [InlineData(EndsInLastGranule, 0)]
    public static void TakesFreeRunWithoutCollecting(int length, int headroomMiB)
    {
        if (!Environment.Is64BitProcess ||
            !GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return;
        }

        // also compiles what sets the limit, so that it allocates little when that matters
        SetLimit(0);

        // Releases the free memory, so that no run that an earlier case left can take the object.
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);

        s_helperReady = false;
        s_go = false;
        s_cancel = false;
        s_failure = null;
        // in the background, so that a helper that is left waiting does not keep the process from exiting
        Thread helper = new Thread(() => AllocateAfterDropping(length)) { IsBackground = true };
        helper.Start();
        try
        {
            Assert.True(SpinWait.SpinUntil(() => s_helperReady, s_timeout), "The helper did not drop the objects in time.");
            ThrowIfHelperFailed();

            // A GC frees the regions of dead huge objects when it sweeps, and the next GC finishes the sweep.
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            GC.WaitForPendingFinalizers();

            // Less room below the limit than the object takes: it fits only in the free memory that is committed.
            long limit = SetLimitAboveCommitted(headroomMiB * (long)MiB);

            // Counts from right where the limit is in force: nothing allocates from here until the helper does. A GC in between,
            // which could release the run before the helper allocates, counts too.
            int collectionsBefore = GC.CollectionCount(2);
            s_go = true;
            Assert.True(helper.Join(s_timeout), "The helper did not allocate in time.");
            ThrowIfHelperFailed();

            // This query allocates, so it waits until the helper has counted.
            Assert.Equal(limit, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);
            Assert.Equal(collectionsBefore, s_collectionsAfter);
        }
        finally
        {
            s_cancel = true;
            SetLimit(0);
            // so that a helper that is still around cannot allocate in the next case
            helper.Join(s_timeout);
        }
    }

    private static void AllocateAfterDropping(int length)
    {
        try
        {
            // A thread checks the GC budgets and the memory as it allocates, every so many bytes. The first sleep allocates
            // the thread's statics, and would make the check that is due for the dropped objects. So the thread sleeps before
            // it drops them, and leaves that check to the measured allocation, under the limit.
            Thread.Sleep(1);
            AllocateTwoAndDrop(length);
        }
        catch (Exception failure)
        {
            s_failure = failure;
            return;
        }
        finally
        {
            // also when the drop failed: the main thread waits for this, and then looks for the failure
            s_helperReady = true;
        }

        while (!s_go)
        {
            if (s_cancel)
            {
                return;
            }

            Thread.Sleep(1);
        }

        try
        {
            byte[] huge = new byte[length];
            s_collectionsAfter = GC.CollectionCount(2);
            GC.KeepAlive(huge);
        }
        catch (Exception failure)
        {
            s_failure = failure;
        }
    }

    private static void ThrowIfHelperFailed()
    {
        if (s_failure is not null)
        {
            ExceptionDispatchInfo.Throw(s_failure);
        }
    }

    // Leaves two runs that can take the object. The small regions that threads take meanwhile come from the lowest free memory
    // that is committed: they may cut into one run, and leave the other one whole. Both objects live until both are allocated,
    // so that a GC in between cannot free the first one for the second to take its place.
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void AllocateTwoAndDrop(int length)
    {
        byte[] first = new byte[length];
        byte[] second = new byte[length];
        GC.KeepAlive(first);
        GC.KeepAlive(second);
    }

    // Sets the limit to what the heap has committed, and `headroom` more. Returns the limit.
    private static long SetLimitAboveCommitted(long headroom)
    {
        for (int attempt = 1; ; attempt++)
        {
            long limit = GC.GetGCMemoryInfo().TotalCommittedBytes + headroom;
            try
            {
                AppContext.SetData("GCHeapHardLimit", (ulong)limit);
                GC.RefreshMemoryLimit();
                return limit;
            }
            catch (InvalidOperationException) when (attempt < MaxAttempts)
            {
                // The heap committed more meanwhile, and the limit is below that.
            }
        }
    }

    // 0 is no limit.
    private static void SetLimit(long bytes)
    {
        AppContext.SetData("GCHeapHardLimit", (ulong)bytes);
        GC.RefreshMemoryLimit();
    }
}