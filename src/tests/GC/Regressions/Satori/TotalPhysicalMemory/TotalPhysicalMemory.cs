// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using Xunit;

// DOTNET_GCTotalPhysicalMemory sets the physical memory that the GC works with, the same as in the stock GC:
// the percentages of the hard limit and of the high memory threshold are of it, and GC.RefreshMemoryLimit
// changes nothing while it is set.
public static class TotalPhysicalMemory
{
    private const long MiB = 1024 * 1024;
    // what the project sets
    private const long PhysicalMemory = 512 * MiB;
    private const long Limit = PhysicalMemory / 2;

    [Fact]
    public static void TestEntryPoint()
    {
        if (!GC.GetConfigurationVariables().TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return;
        }

        GCMemoryInfo info = GC.GetGCMemoryInfo();
        Assert.Equal(Limit, info.TotalAvailableMemoryBytes);
        // the default threshold below 80 GB of physical memory
        Assert.Equal(PhysicalMemory * 90 / 100, info.HighMemoryLoadThresholdBytes);

        AppContext.SetData("GCHeapHardLimit", (ulong)(Limit / 2));
        GC.RefreshMemoryLimit();
        Assert.Equal(Limit, GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);
    }
}
