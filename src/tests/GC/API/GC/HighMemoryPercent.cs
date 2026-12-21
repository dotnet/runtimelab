// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;

// The argument is the expected GCHighMemPercent, or "default" for the default of the stock GC:
// 90, or on machines with 80 GB or more, from 90 to 97 depending on the processor count.
internal class HighMemoryPercent
{
    public static int Main(string[] args)
    {
        IReadOnlyDictionary<string, object> configuration = GC.GetConfigurationVariables();
        if (!configuration.TryGetValue("SatoriGC", out object? satori) || satori is not true)
        {
            return 100;
        }

        if (!configuration.TryGetValue("GCHighMemPercent", out object? value) || value is not long percent)
        {
            Console.WriteLine("GCHighMemPercent is not reported.");
            return 1;
        }

        GC.Collect(2, GCCollectionMode.Forced, blocking: true);
        GCMemoryInfo info = GC.GetGCMemoryInfo();

        // The threshold is a percentage of the physical memory, which is the total available memory unless there is a heap hard limit.
        bool hasHardLimit = configuration.TryGetValue("GCHeapHardLimit", out object? limit) && limit is long hardLimit && hardLimit != 0;
        long physical = info.TotalAvailableMemoryBytes;

        bool percentMatches = args[0] == "default" ?
            (!hasHardLimit && physical < 80L * 1024 * 1024 * 1024 ? percent == 90 : percent >= 90 && percent <= 97) :
            percent == long.Parse(args[0]);

        long expected = physical * percent / 100;
        Console.WriteLine($"Setting: {percent}, total available: {physical}, threshold: {info.HighMemoryLoadThresholdBytes}, expected: {(hasHardLimit ? "not checked, a hard limit is set" : expected.ToString())}");
        return percentMatches && physical > 0 && (hasHardLimit || info.HighMemoryLoadThresholdBytes == expected) ? 100 : 1;
    }
}
