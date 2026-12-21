// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Threading;
using Xunit;

// A region commits the memory for its allocations in steps that double, up to 1 MiB at once. Near the hard limit the step
// may not fit when what the allocations need does. Then they commit only what they need: they do not fail, and do not run
// the GC that comes before an out-of-memory failure.
//
// The test finds where its region is by the step from 512 KiB to 1 MiB, sets the limit below the next step, and allocates
// past 1 MiB. Everything that it allocates stays alive, so its regions fill from their start, and a full region is followed
// by a region that the heap has not used.
public static class RegionCommitAtHardLimit
{
    private const long KiB = 1024;
    private const long MiB = 1024 * KiB;
    // the size of a Node on 64-bit
    private const long NodeSize = 64;
    private const long ProbeEvery = 4 * KiB;
    // A thread that allocates slowly allocates in a region that it shares with others. Allocating this much fast gets
    // the thread a region of its own.
    private const long WarmUp = 384 * KiB;
    // the rest of a region and the step in a fresh one
    private const long SearchLimit = 3 * MiB;
    private const long StepAt512KiB = 512 * KiB;
    // The step comes when the allocations get past 512 KiB of the region, less what an allocation context takes at once,
    // at most 66 KiB. This much more gets past 1 MiB, and needs at most 224 KiB more committed past it, with that and the
    // rounding to the commit granularity.
    private const long AllocateAfterStep = 640 * KiB;
    // less than the next step, 1 MiB, and enough for what the allocations need and what other threads commit meanwhile
    private const long Headroom = 512 * KiB;
    private const int MaxAttempts = 8;

    private sealed class Node
    {
        public Node? Next;
        public long A, B, C, D, E;
    }

    private static Node? s_retained;
    private static Exception? s_failure;

    [Fact]
    public static void TestEntryPoint()
    {
        if (!Environment.Is64BitProcess ||
            !GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return;
        }

        // A thread of its own starts with no allocation context or region.
        Thread thread = new Thread(Run);
        thread.Start();
        Assert.True(thread.Join(TimeSpan.FromMinutes(5)));
        if (s_failure is not null)
        {
            ExceptionDispatchInfo.Throw(s_failure);
        }
    }

    private static void Run()
    {
        try
        {
            // also compiles what sets the limit, so that it allocates little when that matters
            SetLimit(0);
            for (int attempt = 1; attempt <= MaxAttempts; attempt++)
            {
                if (TryAttempt(attempt))
                {
                    return;
                }
            }

            Assert.Fail($"the allocations did not commit a 1 MiB step of their region in {MaxAttempts} attempts");
        }
        catch (Exception failure)
        {
            s_failure = failure;
        }
    }

    // Returns false when the attempt did not see the steps of its own region.
    private static bool TryAttempt(int attempt)
    {
        // A blocking full GC: no GC is due for a while after it, and it reads the memory status with no hard limit,
        // so the allocations do not read it again for a while either.
        GC.Collect();
        Allocate(WarmUp);

        long committed = Committed();
        bool found = false;
        for (long allocated = 0; allocated < SearchLimit; allocated += ProbeEvery)
        {
            Allocate(ProbeEvery);
            long now = Committed();
            if (now - committed == StepAt512KiB)
            {
                found = true;
                break;
            }

            committed = now;
        }

        if (!found)
        {
            Console.WriteLine($"attempt {attempt}: no step from 512 KiB to 1 MiB");
            return false;
        }

        long limit = Committed() + Headroom;
        long atLimit;
        long after;
        int gen2;
        int gen2After;
        SetLimit(limit);
        try
        {
            gen2 = GC.CollectionCount(2);
            atLimit = Committed();
            Allocate(AllocateAfterStep);
            gen2After = GC.CollectionCount(2);
            after = Committed();
        }
        finally
        {
            SetLimit(0);
        }

        string state = $"attempt {attempt}: the limit is {limit}, {atLimit} bytes committed before the allocations, {after} after";
        Console.WriteLine(state);
        Assert.True(gen2After == gen2, $"{state}, gen2 GCs: {gen2} before, {gen2After} after");
        Assert.True(after <= limit, state);

        // Nothing committed: the step was in another region.
        return after > atLimit;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void Allocate(long bytes)
    {
        Node? retained = s_retained;
        for (long allocated = 0; allocated < bytes; allocated += NodeSize)
        {
            retained = new Node { Next = retained };
        }

        s_retained = retained;
    }

    private static long Committed() => GC.GetGCMemoryInfo().TotalCommittedBytes;

    // 0 is no limit.
    private static void SetLimit(long bytes)
    {
        AppContext.SetData("GCHeapHardLimit", (ulong)bytes);
        GC.RefreshMemoryLimit();
        if (bytes != 0)
        {
            Assert.Equal(bytes, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);
        }
    }
}
