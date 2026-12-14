// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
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
        long totalBefore = GC.GetTotalMemory(forceFullCollection: false);
        byte[] huge = new byte[HugeArraySize];
        long totalGrowth = GC.GetTotalMemory(forceFullCollection: false) - totalBefore;
        GCMemoryInfo afterHuge = GC.GetGCMemoryInfo();
        GC.KeepAlive(huge);
        if (totalGrowth < HugeArraySize)
        {
            Console.WriteLine($"GetTotalMemory grew by {totalGrowth} bytes after allocating a {HugeArraySize} byte array.");
            return 5;
        }

        if (afterHuge.Index == beforeHuge.Index &&
            (afterHuge.HeapSizeBytes != beforeHuge.HeapSizeBytes ||
             afterHuge.GenerationInfo[2].SizeAfterBytes != beforeHuge.GenerationInfo[2].SizeAfterBytes))
        {
            Console.WriteLine($"GetGCMemoryInfo changed without a GC: heap {beforeHuge.HeapSizeBytes} -> {afterHuge.HeapSizeBytes}.");
            return 6;
        }

        if (!VerifyShape(afterHuge, "after huge allocation"))
        {
            return 7;
        }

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
