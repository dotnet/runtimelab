// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Threading;
using Xunit;

public static class ConcurrentDependentHandles
{
    private const int AnchorBlockSize = 512 * 1024;
    private const int TenuredAnchorBlockCount = 48;
    private const int EphemeralAnchorBlockCount = 4;
    // Exceeds SatoriRecycler::CC_DH_ROUNDS (4) so every concurrent GC runs all
    // concurrent dependent-handle rounds and finishes the tail in the blocking pass.
    private const int ChainDepth = 5;
    private const int SkewedPartitionChains = 1536;
    private const int HelperPartitionChains = 256;
    private const int HelperBuilderThreads = 3;
    private const int UnrootedChainCount = 64;
    private const int ConcurrentIterations = 12;
    private const int TimeoutMilliseconds = 30_000;

    public static bool IsSatori =>
        GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? value) && value is true &&
        Environment.GetEnvironmentVariable("DOTNET_gcConcurrent") != "0";

    private sealed class Node
    {
        public int Id;
        public Node? Next;
    }

    private sealed class ChainBatch : IDisposable
    {
        public required Node[] Roots;
        public required DependentHandle[] RootedHandles;
        public required int[] ExpectedTerminalIds;
        public required DependentHandle[] UnrootedHandles;
        public required WeakReference[] UnrootedTerminals;

        public void Dispose()
        {
            foreach (DependentHandle handle in RootedHandles)
            {
                if (handle.IsAllocated)
                {
                    handle.Dispose();
                }
            }

            foreach (DependentHandle handle in UnrootedHandles)
            {
                if (handle.IsAllocated)
                {
                    handle.Dispose();
                }
            }
        }
    }

    [ConditionalTheory(typeof(ConcurrentDependentHandles), nameof(IsSatori))]
    [InlineData(1, false)]
    [InlineData(1, true)]
    [InlineData(2, false)]
    [InlineData(2, true)]
    public static void MultiRoundConcurrentDependentHandleChainsComplete(int generation, bool lowLatency)
    {
        GCLatencyMode previousMode = GCSettings.LatencyMode;
        try
        {
            GCSettings.LatencyMode = lowLatency ? GCLatencyMode.LowLatency : GCLatencyMode.Interactive;

            // Establish a tenured baseline large enough that m_totalLimit keeps Gen1 collections
            // from upgrading to Gen2 via m_nextGcIsFullGc, and Gen2 collections exceed concMarkThreshold.
            byte[][] tenuredAnchor = BuildByteBlocks(TenuredAnchorBlockCount);
            object?[][] tenuredCards = BuildTenuredCardArrays();
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);
            GC.Collect(2, GCCollectionMode.Forced, blocking: true);

            // Seed m_ephemeralMarkingEstimate above concMarkThreshold so Gen1 also runs concurrently in Interactive mode.
            byte[][] ephemeralAnchor = generation == 1 ? BuildByteBlocks(EphemeralAnchorBlockCount) : [];
            if (generation == 1)
            {
                GC.Collect(1, GCCollectionMode.Forced, blocking: true);
                GC.Collect(1, GCCollectionMode.Forced, blocking: true);
            }

            GCKind gcKind = generation == 1 ? GCKind.Ephemeral : GCKind.FullBlocking;
            using CancellationTokenSource cts = new();
            Thread[] mutators = StartBackgroundMutators(tenuredCards, cts.Token);
            int concurrentCollections = 0;

            try
            {
                for (int iter = 0; iter < ConcurrentIterations; iter++)
                {
                    if (generation == 1)
                    {
                        // Refresh young occupancy each iteration so anchor regions do not age into Gen2.
                        ephemeralAnchor = BuildByteBlocks(EphemeralAnchorBlockCount);
                    }

                    using ChainBatch batch = CreateBatch(iter);
                    ClearStack();

                    long beforeIndex = GC.GetGCMemoryInfo(gcKind).Index;
                    int before = GC.CollectionCount(generation);
                    WaitForConcurrentCollection(generation, before + 1);

                    GCMemoryInfo gcInfo = GC.GetGCMemoryInfo(gcKind);
                    if (gcInfo.Index > beforeIndex && gcInfo.Concurrent)
                    {
                        concurrentCollections++;
                    }

                    VerifyRootedChains(batch);

                    if (iter == ConcurrentIterations - 1)
                    {
                        GC.Collect(generation, GCCollectionMode.Forced, blocking: true);
                        VerifyUnrootedChainsCollected(batch);
                    }

                    GC.KeepAlive(batch.Roots);
                }
            }
            finally
            {
                cts.Cancel();
                foreach (Thread mutator in mutators)
                {
                    mutator.Join();
                }
            }

            GC.KeepAlive(ephemeralAnchor);
            GC.KeepAlive(tenuredAnchor);
            GC.KeepAlive(tenuredCards);
            Assert.True(concurrentCollections >= ConcurrentIterations / 2, $"Expected concurrent GCs, observed {concurrentCollections} of {ConcurrentIterations}.");
        }
        finally
        {
            GCSettings.LatencyMode = previousMode;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static byte[][] BuildByteBlocks(int count)
    {
        var blocks = new byte[count][];
        for (int i = 0; i < blocks.Length; i++)
        {
            blocks[i] = new byte[AnchorBlockSize];
        }

        return blocks;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object?[][] BuildTenuredCardArrays()
    {
        var arrays = new object?[64][];
        for (int i = 0; i < arrays.Length; i++)
        {
            arrays[i] = new object?[1024];
        }

        return arrays;
    }

    private static Thread[] StartBackgroundMutators(object?[][] tenuredCards, CancellationToken token)
    {
        int count = Math.Clamp(Environment.ProcessorCount / 4, 2, 4);
        var threads = new Thread[count];
        for (int t = 0; t < count; t++)
        {
            int threadIndex = t;
            threads[t] = new Thread(() =>
            {
                int step = 0;
                while (!token.IsCancellationRequested)
                {
                    object?[] target = tenuredCards[(threadIndex * 17 + step) & (tenuredCards.Length - 1)];
                    target[(step * 13) & (target.Length - 1)] = new Node { Id = step };
                    if ((step & 63) == 0)
                    {
                        Thread.Yield();
                    }

                    step++;
                }
            })
            {
                IsBackground = true,
                Name = $"ConcurrentDhMutator-{t}"
            };
            threads[t].Start();
        }

        return threads;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static ChainBatch CreateBatch(int iter)
    {
        int totalRootedChains = SkewedPartitionChains + HelperBuilderThreads * HelperPartitionChains;
        var roots = new Node[totalRootedChains];
        var rootedHandles = new DependentHandle[totalRootedChains * ChainDepth];
        var expectedTerminalIds = new int[totalRootedChains];

        PopulateRootedRange(roots, rootedHandles, expectedTerminalIds, 0, SkewedPartitionChains, iter);

        var builders = new Thread[HelperBuilderThreads];
        for (int b = 0; b < HelperBuilderThreads; b++)
        {
            int start = SkewedPartitionChains + b * HelperPartitionChains;
            builders[b] = new Thread(() => PopulateRootedRange(roots, rootedHandles, expectedTerminalIds, start, HelperPartitionChains, iter))
            {
                IsBackground = true
            };
            builders[b].Start();
        }

        foreach (Thread builder in builders)
        {
            builder.Join();
        }

        var unrootedHandles = new DependentHandle[UnrootedChainCount * ChainDepth];
        var unrootedTerminals = new WeakReference[UnrootedChainCount];
        PopulateUnrootedChains(unrootedHandles, unrootedTerminals, iter);

        return new ChainBatch
        {
            Roots = roots,
            RootedHandles = rootedHandles,
            ExpectedTerminalIds = expectedTerminalIds,
            UnrootedHandles = unrootedHandles,
            UnrootedTerminals = unrootedTerminals
        };
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void PopulateRootedRange(
        Node[] roots,
        DependentHandle[] handles,
        int[] expectedTerminalIds,
        int startChain,
        int chainCount,
        int iter)
    {
        for (int c = 0; c < chainCount; c++)
        {
            int chainIndex = startChain + c;
            int baseId = ((iter + 1) << 20) ^ (chainIndex * 17);
            var current = new Node { Id = baseId };
            roots[chainIndex] = current;

            int handleOffset = chainIndex * ChainDepth;
            for (int hop = 1; hop <= ChainDepth; hop++)
            {
                var next = new Node { Id = baseId + hop };
                handles[handleOffset + hop - 1] = new DependentHandle(current, next);
                current = next;
            }

            expectedTerminalIds[chainIndex] = baseId + ChainDepth;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void PopulateUnrootedChains(DependentHandle[] handles, WeakReference[] terminals, int iter)
    {
        for (int c = 0; c < UnrootedChainCount; c++)
        {
            var current = new Node { Id = -((iter + 1) * 1000 + c) };
            int handleOffset = c * ChainDepth;
            for (int hop = 1; hop <= ChainDepth; hop++)
            {
                var next = new Node { Id = current.Id - 1 };
                handles[handleOffset + hop - 1] = new DependentHandle(current, next);
                current = next;
            }

            terminals[c] = new WeakReference(current);
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void ClearStack()
    {
        Span<long> scratch = stackalloc long[64];
        scratch.Clear();
    }

    private static void WaitForConcurrentCollection(int generation, int targetCount)
    {
        long start = Environment.TickCount64;
        int spin = 0;
        // compacting: true queues a persistent request without forcing a blocking GC, so background
        // Gen1 allocations cannot starve a requested concurrent Gen2 collection.
        GC.Collect(generation, GCCollectionMode.Forced, blocking: false, compacting: true);
        while (GC.CollectionCount(generation) < targetCount)
        {
            if (Environment.TickCount64 - start > TimeoutMilliseconds)
            {
                Assert.Fail($"Timed out waiting for concurrent Gen{generation} GC (count={GC.CollectionCount(generation)}, target={targetCount}).");
            }

            if ((++spin & 63) == 0)
            {
                GC.Collect(generation, GCCollectionMode.Forced, blocking: false, compacting: true);
            }

            _ = new byte[128];
            if ((spin & 15) == 0)
            {
                Thread.Sleep(1);
            }
            else
            {
                Thread.Yield();
            }
        }
    }

    private static void VerifyRootedChains(ChainBatch batch)
    {
        for (int c = 0; c < batch.Roots.Length; c++)
        {
            object? current = batch.Roots[c];
            Assert.NotNull(current);

            int handleOffset = c * ChainDepth;
            for (int hop = 0; hop < ChainDepth; hop++)
            {
                (object? target, object? dependent) = batch.RootedHandles[handleOffset + hop].TargetAndDependent;
                Assert.Same(current, target);
                Assert.NotNull(dependent);
                current = dependent;
            }

            Node terminal = Assert.IsType<Node>(current);
            Assert.Equal(batch.ExpectedTerminalIds[c], terminal.Id);
        }
    }

    private static void VerifyUnrootedChainsCollected(ChainBatch batch)
    {
        int alive = 0;
        for (int c = 0; c < batch.UnrootedTerminals.Length; c++)
        {
            if (batch.UnrootedTerminals[c].IsAlive)
            {
                alive++;
            }
        }

        // Allow a small margin for conservative stack roots in Checked builds with interpreter enabled.
        Assert.True(alive < UnrootedChainCount / 4, $"Expected unreachable dependent-handle chains to be collected, but {alive} of {UnrootedChainCount} survived.");
    }
}
