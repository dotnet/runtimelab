// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Reflection;
using System.Runtime.CompilerServices;
using Xunit;

public static class HeapSizeTelemetry
{
    private const int HugeArraySize = 32 * 1024 * 1024;
    private const int SmallObjectCount = 200_000;
    private const int SmallObjectSize = 64;

    private static object[]? s_retained;

    [Fact]
    public static int TestEntryPoint()
    {
        if (!GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return 100;
        }

        // This is the same internal getter polled by the gen-2-size EventCounter.
        Func<int, ulong> getGenerationSize = typeof(GC).GetMethod("GetGenerationSize", BindingFlags.Static | BindingFlags.NonPublic)!
            .CreateDelegate<Func<int, ulong>>();

        s_retained = AllocateRetained();
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);

        GCMemoryInfo info = GC.GetGCMemoryInfo();
        if (!VerifyShape(info, "after gen2"))
        {
            return 1;
        }

        long retainedBytes = (long)SmallObjectCount * SmallObjectSize;
        if (info.GenerationInfo[2].SizeAfterBytes < retainedBytes)
        {
            Console.WriteLine($"Gen2 size {info.GenerationInfo[2].SizeAfterBytes} is smaller than the retained {retainedBytes} bytes.");
            return 2;
        }

        // Releasing every other object leaves holes inside the used span of the Gen2 regions.
        for (int i = 0; i < s_retained.Length; i += 2)
        {
            s_retained[i] = null!;
        }

        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);
        info = GC.GetGCMemoryInfo();
        if (!VerifyShape(info, "after fragmenting gen2"))
        {
            return 3;
        }

        if (info.FragmentedBytes == 0 || info.GenerationInfo[2].FragmentationAfterBytes == 0)
        {
            Console.WriteLine($"Expected Gen2 fragmentation; total={info.FragmentedBytes}, gen2={info.GenerationInfo[2].FragmentationAfterBytes}.");
            return 4;
        }

        // GetGCMemoryInfo reports the last GC, while GetTotalMemory also counts allocations made since then.
        GCMemoryInfo beforeHuge = GC.GetGCMemoryInfo();
        ulong gen2Before = getGenerationSize(2);
        long totalBefore = GC.GetTotalMemory(forceFullCollection: false);
        byte[] huge = new byte[HugeArraySize];
        long totalGrowth = GC.GetTotalMemory(forceFullCollection: false) - totalBefore;
        GCMemoryInfo afterHuge = GC.GetGCMemoryInfo();
        if (totalGrowth < HugeArraySize)
        {
            Console.WriteLine($"GetTotalMemory grew by {totalGrowth} bytes after allocating a {HugeArraySize} byte array.");
            return 5;
        }

        if (afterHuge.Index != beforeHuge.Index ||
            afterHuge.HeapSizeBytes != beforeHuge.HeapSizeBytes ||
            afterHuge.GenerationInfo[2].SizeAfterBytes != beforeHuge.GenerationInfo[2].SizeAfterBytes)
        {
            Console.WriteLine($"Expected the same snapshot after allocating a huge array: GC {beforeHuge.Index} -> {afterHuge.Index}, heap {beforeHuge.HeapSizeBytes} -> {afterHuge.HeapSizeBytes}.");
            return 6;
        }

        if (!VerifyShape(afterHuge, "after huge allocation"))
        {
            return 7;
        }

        ulong gen2AfterAllocation = getGenerationSize(2);
        if (gen2AfterAllocation != gen2Before)
        {
            Console.WriteLine($"Gen2 size changed before publication: {gen2Before} -> {gen2AfterAllocation}.");
            return 8;
        }

        long lastIndex = beforeHuge.Index;
        for (int i = 0; i < 3; i++)
        {
            int generation = i < 2 ? 1 : 2;
            GC.Collect(generation, GCCollectionMode.Forced, blocking: true, compacting: false);
            GCMemoryInfo afterCollection = GC.GetGCMemoryInfo();
            GCGenerationInfo gen2 = afterCollection.GenerationInfo[2];
            if (afterCollection.Index <= lastIndex || afterCollection.Generation != generation ||
                (i == 0 && gen2.SizeBeforeBytes - (long)gen2Before < HugeArraySize) ||
                gen2.SizeAfterBytes < HugeArraySize || gen2.SizeAfterBytes >= 2L * HugeArraySize ||
                GC.GetTotalMemory(forceFullCollection: false) < HugeArraySize ||
                getGenerationSize(2) != (ulong)gen2.SizeAfterBytes)
            {
                Console.WriteLine($"Expected Gen{generation} GC {i + 1} to publish one huge array, got GC {afterCollection.Index} (Gen{afterCollection.Generation}) with Gen2 size {gen2.SizeAfterBytes} bytes.");
                return 9;
            }
            lastIndex = afterCollection.Index;

            if (!VerifyShape(afterCollection, $"after gen{generation} publication"))
            {
                return 10;
            }
        }

        GC.KeepAlive(huge);
        GC.KeepAlive(s_retained);
        return 100;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object[] AllocateRetained()
    {
        object[] retained = new object[SmallObjectCount];
        for (int i = 0; i < retained.Length; i++)
        {
            retained[i] = new byte[SmallObjectSize - 3 * IntPtr.Size];
        }

        return retained;
    }

    private static bool VerifyShape(GCMemoryInfo info, string stage)
    {
        ReadOnlySpan<GCGenerationInfo> generations = info.GenerationInfo;
        if (generations.Length != 5)
        {
            Console.WriteLine($"{stage}: expected 5 generations, got {generations.Length}.");
            return false;
        }

        // LOH and POH objects are reported in Gen2.
        for (int i = 3; i < generations.Length; i++)
        {
            GCGenerationInfo generation = generations[i];
            if (generation.SizeBeforeBytes != 0 || generation.FragmentationBeforeBytes != 0 ||
                generation.SizeAfterBytes != 0 || generation.FragmentationAfterBytes != 0)
            {
                Console.WriteLine($"{stage}: expected Gen{i} to be empty.");
                return false;
            }
        }

        long sizeSum = 0;
        long fragmentationSum = 0;
        for (int i = 0; i < generations.Length; i++)
        {
            if (generations[i].FragmentationAfterBytes > generations[i].SizeAfterBytes)
            {
                Console.WriteLine($"{stage}: Gen{i} fragmentation {generations[i].FragmentationAfterBytes} exceeds its size {generations[i].SizeAfterBytes}.");
                return false;
            }

            sizeSum += generations[i].SizeAfterBytes;
            fragmentationSum += generations[i].FragmentationAfterBytes;
        }

        if (info.HeapSizeBytes == 0 || sizeSum != info.HeapSizeBytes || fragmentationSum != info.FragmentedBytes)
        {
            Console.WriteLine($"{stage}: heap size {info.HeapSizeBytes} and fragmentation {info.FragmentedBytes} do not match the generation sums {sizeSum} and {fragmentationSum}.");
            return false;
        }

        return true;
    }
}
