// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Diagnostics;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using Xunit;

// Incremental relocation moves a few sparse Gen2 regions and updates only the references that the concurrent marking recorded.
// In low latency mode regular relocation is off, thus a Gen2 GC that compacts there relocated incrementally.
// The test makes sparse Gen2 regions, refers to their survivors from other objects, statics, handles and through
// finalization, rewrites references while the GCs are concurrent, and checks every reference after every GC.
public static class IncrementalRelocation
{
    // 1 of this many nodes survives, so the regions of the nodes are sparse and have no large free spans.
    private const int NodesPerSurvivor = 8;
    private const int SurvivorCount = 64 * 1024;
    private const int FinalizableEvery = 64;
    private const int HandleEvery = 997;
    private const int RequiredCompactingGCs = 2;
    private const int MaxGCs = 64;
    private const ulong CheckMultiplier = 0x9E3779B97F4A7C15;

    private static Node[] s_survivors = Array.Empty<Node>();
    private static int[] s_peerIndex = Array.Empty<int>();
    private static int[] s_dependentIndex = Array.Empty<int>();
    private static Node? s_static;
    private static GCHandle[] s_strongHandles = Array.Empty<GCHandle>();
    private static GCHandle[] s_weakHandles = Array.Empty<GCHandle>();
    private static DependentHandle[] s_dependentHandles = Array.Empty<DependentHandle>();
    private static DependentHandle[] s_lohDependentHandles = Array.Empty<DependentHandle>();
    private static int[] s_lohDependentIndex = Array.Empty<int>();
    private static int s_finalizableCount;
    private static int s_finalizedCount;
    private static int s_finalizedWrong;

    [Fact]
    public static int TestEntryPoint()
    {
        if (!GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return 100;
        }

#if OVER_SELECTION_PROBE
        return VerifyDirectMarkPricingAndNoRoomProbe();
#else
        return VerifyIncrementalRelocation();
#endif
    }

    private static int VerifyIncrementalRelocation()
    {
        MakeSparseGen2();

        GCLatencyMode latencyMode = GCSettings.LatencyMode;
        GCSettings.LatencyMode = GCLatencyMode.SustainedLowLatency;
        int compactingGCs = 0;
        try
        {
            var random = new Random(1);
            for (int i = 0; i < MaxGCs && compactingGCs < RequiredCompactingGCs; i++)
            {
                if (!CollectConcurrently(random))
                {
                    Console.WriteLine("A concurrent Gen2 GC did not complete.");
                    return 4;
                }

                GCMemoryInfo info = GC.GetGCMemoryInfo(GCKind.FullBlocking);
                bool compacted = info.Generation == 2 && info.Compacted;
                if (compacted)
                {
                    compactingGCs++;
                }

                if (!Verify())
                {
                    return 1;
                }

                // one relocation usually takes all the sparse regions, a new sparse set gives the next one something to move.
                if (compacted && compactingGCs < RequiredCompactingGCs)
                {
                    ReleaseSurvivors();
                    MakeSparseGen2();
                }
            }
        }
        finally
        {
            GCSettings.LatencyMode = latencyMode;
        }

        if (compactingGCs < RequiredCompactingGCs)
        {
            Console.WriteLine($"Expected {RequiredCompactingGCs} Gen2 GCs that relocate incrementally, observed {compactingGCs}.");
            return 2;
        }

        // finalization trackers of the relocated finalizable objects must refer to their new locations.
        ReleaseSurvivors();
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();
        GC.WaitForPendingFinalizers();

        if (Volatile.Read(ref s_finalizedWrong) != 0 || Volatile.Read(ref s_finalizedCount) != s_finalizableCount)
        {
            Console.WriteLine($"Expected {s_finalizableCount} finalizers, observed {s_finalizedCount}, wrong {s_finalizedWrong}.");
            return 3;
        }

        return 100;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void MakeSparseGen2()
    {
        // allocated in sequence, thus the survivors are spread evenly over the regions of the nodes.
        // finalizable nodes are survivors, every FinalizableEvery-th one.
        var all = new Node[SurvivorCount * NodesPerSurvivor];
        for (int i = 0; i < all.Length; i++)
        {
            all[i] = i % (NodesPerSurvivor * FinalizableEvery) == 0 ? new FinalizableNode(i) : new Node(i);
        }

        // everything is alive here, so this only tenures the nodes.
        GC.Collect(2, GCCollectionMode.Forced, blocking: true);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true);

        s_survivors = new Node[SurvivorCount];
        s_peerIndex = new int[SurvivorCount];
        for (int i = 0; i < SurvivorCount; i++)
        {
            s_survivors[i] = all[i * NodesPerSurvivor];
            if (s_survivors[i] is FinalizableNode)
            {
                s_finalizableCount++;
            }
        }

        for (int i = 0; i < SurvivorCount; i++)
        {
            s_survivors[i].Next = s_survivors[(i + 1) % SurvivorCount];
            int peer = (int)((long)i * 7919 % SurvivorCount);
            s_survivors[i].Peer = s_survivors[peer];
            s_peerIndex[i] = peer;
        }

        s_static = s_survivors[SurvivorCount / 2];

        int handleCount = SurvivorCount / HandleEvery;
        s_strongHandles = new GCHandle[handleCount];
        s_weakHandles = new GCHandle[handleCount];
        s_dependentHandles = new DependentHandle[handleCount];
        s_dependentIndex = new int[handleCount];
        for (int i = 0; i < handleCount; i++)
        {
            s_strongHandles[i] = GCHandle.Alloc(s_survivors[i * HandleEvery], GCHandleType.Normal);
            s_weakHandles[i] = GCHandle.Alloc(s_survivors[i * HandleEvery + 1], GCHandleType.Weak);
            int depIndex = (i * HandleEvery + 3) % SurvivorCount;
            s_dependentHandles[i] = new DependentHandle(s_survivors[i * HandleEvery + 2], s_survivors[depIndex]);
            s_dependentIndex[i] = depIndex;
        }

        int lohHandleCount = Math.Min(8, handleCount);
        s_lohDependentHandles = new DependentHandle[lohHandleCount];
        s_lohDependentIndex = new int[lohHandleCount];
        for (int i = 0; i < lohHandleCount; i++)
        {
            int depIndex = (i * HandleEvery + 5) % SurvivorCount;
            s_lohDependentHandles[i] = new DependentHandle(s_survivors[i * HandleEvery + 4], CreateLohSecondary(depIndex));
            s_lohDependentIndex[i] = depIndex;
        }
    }

    private static Node[] CreateLohSecondary(int survivorIndex)
    {
        // >= 32 KB is allocated outside thread-local escape tracking, so DependentHandle.Dependent relies on
        // HndSetHandleExtraInfoRelease's release store to publish the initialized array header and elements.
        var array = new Node[4200];
        array[0] = s_survivors[0];
        array[^1] = s_survivors[survivorIndex];
        return array;
    }

    // Starts a concurrent Gen2 GC and waits for it to complete, rewriting references meanwhile.
    private static bool CollectConcurrently(Random random)
    {
        int gen2Count = GC.CollectionCount(2);
        Stopwatch stopwatch = Stopwatch.StartNew();
        while (GC.CollectionCount(2) == gen2Count)
        {
            if (stopwatch.Elapsed > TimeSpan.FromMinutes(2))
            {
                return false;
            }

            // starts the GC, or helps with it if it is already in progress.
            GC.Collect(2, GCCollectionMode.Forced, blocking: false);
            for (int j = 0; j < 16; j++)
            {
                int index = random.Next(SurvivorCount);
                int peer = random.Next(SurvivorCount);
                s_survivors[index].Peer = s_survivors[peer];
                s_peerIndex[index] = peer;

                int dhSlot = random.Next(s_dependentHandles.Length);
                int dep = random.Next(SurvivorCount);
                s_dependentHandles[dhSlot].Dependent = s_survivors[dep];
                s_dependentIndex[dhSlot] = dep;
            }

            int lohSlot = random.Next(s_lohDependentHandles.Length);
            int lohDep = random.Next(SurvivorCount);
            s_lohDependentHandles[lohSlot].Dependent = CreateLohSecondary(lohDep);
            s_lohDependentIndex[lohSlot] = lohDep;

            Thread.Sleep(1);
        }

        return true;
    }

    private static bool Verify()
    {
        for (int i = 0; i < SurvivorCount; i++)
        {
            Node node = s_survivors[i];
            if (!node.IsIntact(i * NodesPerSurvivor))
            {
                Console.WriteLine($"Survivor {i} has id {node.Id} and check {node.Check:X}.");
                return false;
            }

            if (!ReferenceEquals(node.Next, s_survivors[(i + 1) % SurvivorCount]) ||
                !ReferenceEquals(node.Peer, s_survivors[s_peerIndex[i]]))
            {
                Console.WriteLine($"Survivor {i} refers to wrong objects.");
                return false;
            }
        }

        if (!ReferenceEquals(s_static, s_survivors[SurvivorCount / 2]))
        {
            Console.WriteLine("The static field refers to a wrong object.");
            return false;
        }

        for (int i = 0; i < s_strongHandles.Length; i++)
        {
            (object? primary, object? dependent) = s_dependentHandles[i].TargetAndDependent;
            if (!ReferenceEquals(s_strongHandles[i].Target, s_survivors[i * HandleEvery]) ||
                !ReferenceEquals(s_weakHandles[i].Target, s_survivors[i * HandleEvery + 1]) ||
                !ReferenceEquals(primary, s_survivors[i * HandleEvery + 2]) ||
                !ReferenceEquals(dependent, s_survivors[s_dependentIndex[i]]))
            {
                Console.WriteLine($"Handle {i} refers to a wrong object.");
                return false;
            }
        }

        for (int i = 0; i < s_lohDependentHandles.Length; i++)
        {
            (object? primary, object? dependent) = s_lohDependentHandles[i].TargetAndDependent;
            if (!ReferenceEquals(primary, s_survivors[i * HandleEvery + 4]) ||
                dependent is not Node[] array ||
                array.Length != 4200 ||
                !ReferenceEquals(array[0], s_survivors[0]) ||
                !ReferenceEquals(array[^1], s_survivors[s_lohDependentIndex[i]]))
            {
                Console.WriteLine($"LOH dependent handle {i} refers to a wrong object.");
                return false;
            }
        }

        return true;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void ReleaseSurvivors()
    {
        for (int i = 0; i < s_strongHandles.Length; i++)
        {
            s_strongHandles[i].Free();
            s_weakHandles[i].Free();
            s_dependentHandles[i].Dispose();
        }

        for (int i = 0; i < s_lohDependentHandles.Length; i++)
        {
            s_lohDependentHandles[i].Dispose();
        }

        s_lohDependentHandles = Array.Empty<DependentHandle>();
        s_dependentHandles = Array.Empty<DependentHandle>();
        s_survivors = Array.Empty<Node>();
        s_static = null;
    }

    private class Node
    {
        public readonly long Id;
        public readonly ulong Check;
        public Node? Next;
        public Node? Peer;

        public Node(long id)
        {
            Id = id;
            Check = (ulong)id * CheckMultiplier;
        }

        public bool IsIntact(long id) => Id == id && Check == (ulong)id * CheckMultiplier;
    }

    private sealed class FinalizableNode : Node
    {
        public FinalizableNode(long id) : base(id)
        {
        }

        ~FinalizableNode()
        {
            if (!IsIntact(Id) || Id % (NodesPerSurvivor * FinalizableEvery) != 0)
            {
                Interlocked.Increment(ref s_finalizedWrong);
            }

            Interlocked.Increment(ref s_finalizedCount);
        }
    }

#if OVER_SELECTION_PROBE
    // 264-byte leaf arrays (24-byte header + 30 * 8), 1 in 7 surviving -> ~1115 survivors (~294 KB) per 2 MB region.
    // That must stay above 1/8 of a region, or the sweep demotes the sparse regions to Gen1 for reuse (IsDemotionCandidate)
    // and they never become incremental relocation sources. Debug builds hid that, since their work chunk fault
    // injection makes demoting ~1000 objects fail.
    // (264 = 8 * 33 avoids liveBytes % 1024 == 0 debug OOM fault injection in TryGetRelocationTarget, since ~1115
    // survivors per full region is far from any multiple of 128.)
    // Every survivor is held only by a strong handle or as a DependentHandle secondary (zero heap references into
    // the candidate regions). With a 330 us budget (120k units after the initial 300 us fixed estimate):
    // - If direct/dependent-handle marks are not counted, planning prices the candidate at 0 and compacts early.
    // - When counted (~326k units), the candidate exceeds 1x budget (120k) while fitting 4x over-selection (480k,
    //   ~415k at the initial 2 refs per object), so GCs #1..#16 drop it for cost and the no-room probe must still
    //   fire by GC #17..#18.
    private const int ProbeNodesPerSurvivor = 7;
    private const int ProbeLeafElements = 30;
    private const int ProbeSurvivorCount = 8 * 1024;
    private const int ProbeInterval = 16;
    private const int MaxProbeGCs = 24;

    private static object[] s_probePrimaries = Array.Empty<object>();
    private static GCHandle[] s_probeStrongHandles = Array.Empty<GCHandle>();
    private static DependentHandle[] s_probeDependentHandles = Array.Empty<DependentHandle>();

    private static int VerifyDirectMarkPricingAndNoRoomProbe()
    {
        GCLatencyMode originalMode = GCSettings.LatencyMode;
        try
        {
            GCSettings.LatencyMode = GCLatencyMode.Interactive;
            PrepareHandleHeldDenseGen2();
            ClearStackFrame();

            GCSettings.LatencyMode = GCLatencyMode.SustainedLowLatency;

            // Sweep the dead 6/7 leaves in low-latency mode so the newly sparse Gen2 regions enter the summary
            // without triggering regular Gen2 compaction.
            if (!CollectProbeGen2(swapStep: 0))
            {
                Console.WriteLine("Initial concurrent Gen2 sweep did not complete.");
                return 10;
            }

            int firstCompactingGC = -1;
            for (int gc = 1; gc <= MaxProbeGCs; gc++)
            {
                if (!CollectProbeGen2(swapStep: gc))
                {
                    Console.WriteLine($"Concurrent Gen2 #{gc} did not complete.");
                    return 11;
                }

                GCMemoryInfo info = GC.GetGCMemoryInfo(GCKind.FullBlocking);
                if (info.Generation == 2 && info.Compacted)
                {
                    firstCompactingGC = gc;
                    break;
                }
            }

            if (!VerifyProbeLeaves())
            {
                return 12;
            }

            Console.WriteLine($"First compacting Gen2 GC: {firstCompactingGC}.");
            if (firstCompactingGC < 0)
            {
                Console.WriteLine($"No-room probe never fired within {MaxProbeGCs} Gen2 GCs.");
                return 14;
            }

            if (firstCompactingGC < ProbeInterval)
            {
                Console.WriteLine($"Candidate held only by handles/dependent handles compacted too early at GC #{firstCompactingGC} (expected >= {ProbeInterval}).");
                return 13;
            }

            return 100;
        }
        finally
        {
            ReleaseProbeHandles();
            GCSettings.LatencyMode = originalMode;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void PrepareHandleHeldDenseGen2()
    {
        int half = ProbeSurvivorCount / 2;
        s_probePrimaries = new object[half];
        for (int i = 0; i < half; i++)
        {
            s_probePrimaries[i] = new object();
        }

        s_probeStrongHandles = new GCHandle[half];
        s_probeDependentHandles = new DependentHandle[half];

        // Compact any startup allocations and the primary keys into dense Gen2 regions first, so they stay
        // separate from the sparse leaf regions below.
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);

        long[][] all = new long[ProbeSurvivorCount * ProbeNodesPerSurvivor][];
        for (int i = 0; i < all.Length; i++)
        {
            long[] leaf = new long[ProbeLeafElements];
            leaf[0] = i;
            leaf[ProbeLeafElements - 1] = unchecked(i * (long)CheckMultiplier);
            all[i] = leaf;
        }

        // Tenure all leaves while every 2 MB region is 100% dense.
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);

        for (int i = 0; i < half; i++)
        {
            long[] strongLeaf = all[(i * 2) * ProbeNodesPerSurvivor];
            long[] dependentLeaf = all[(i * 2 + 1) * ProbeNodesPerSurvivor];
            s_probeStrongHandles[i] = GCHandle.Alloc(strongLeaf, GCHandleType.Normal);
            s_probeDependentHandles[i] = new DependentHandle(s_probePrimaries[i], dependentLeaf);
        }

        GC.KeepAlive(all);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void ClearStackFrame()
    {
        Span<long> scratch = stackalloc long[64];
        scratch.Clear();
    }

    private static bool CollectProbeGen2(int swapStep)
    {
        int gen2Count = GC.CollectionCount(2);
        long startMs = Environment.TickCount64;
        int cursor = swapStep & 255;
        while (GC.CollectionCount(2) == gen2Count)
        {
            if (Environment.TickCount64 - startMs > 120_000)
            {
                return false;
            }

            GC.Collect(2, GCCollectionMode.Forced, blocking: false);
            if (swapStep > 0)
            {
                // Reassign secondaries while concurrent dependent-handle rounds may be scanning.
                int slot = cursor % s_probeDependentHandles.Length;
                object? leaf = s_probeDependentHandles[slot].Dependent;
                s_probeDependentHandles[slot].Dependent = leaf;
                cursor++;
            }

            Thread.Yield();
        }

        return true;
    }

    private static bool VerifyProbeLeaves()
    {
        for (int i = 0; i < s_probeStrongHandles.Length; i++)
        {
            long expectedStrongId = (long)(i * 2) * ProbeNodesPerSurvivor;
            if (s_probeStrongHandles[i].Target is not long[] strongLeaf ||
                strongLeaf.Length != ProbeLeafElements ||
                strongLeaf[0] != expectedStrongId ||
                strongLeaf[ProbeLeafElements - 1] != unchecked(expectedStrongId * (long)CheckMultiplier))
            {
                Console.WriteLine($"Strong handle leaf {i} was corrupted.");
                return false;
            }

            long expectedDependentId = (long)(i * 2 + 1) * ProbeNodesPerSurvivor;
            (object? primary, object? dependent) = s_probeDependentHandles[i].TargetAndDependent;
            if (!ReferenceEquals(primary, s_probePrimaries[i]) ||
                dependent is not long[] dependentLeaf ||
                dependentLeaf.Length != ProbeLeafElements ||
                dependentLeaf[0] != expectedDependentId ||
                dependentLeaf[ProbeLeafElements - 1] != unchecked(expectedDependentId * (long)CheckMultiplier))
            {
                Console.WriteLine($"Dependent handle leaf {i} was corrupted.");
                return false;
            }
        }

        return true;
    }

    private static void ReleaseProbeHandles()
    {
        for (int i = 0; i < s_probeStrongHandles.Length; i++)
        {
            if (s_probeStrongHandles[i].IsAllocated)
            {
                s_probeStrongHandles[i].Free();
            }
        }

        for (int i = 0; i < s_probeDependentHandles.Length; i++)
        {
            s_probeDependentHandles[i].Dispose();
        }

        s_probeStrongHandles = Array.Empty<GCHandle>();
        s_probeDependentHandles = Array.Empty<DependentHandle>();
        s_probePrimaries = Array.Empty<object>();
    }
#endif
}
