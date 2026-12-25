// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

// The first async method that suspends in a process makes the runtime prepare the methods that save and restore the
// contexts. A garbage collection can move the contexts at that moment. The timing varies, GC stress makes it certain.
public class GCDuringFirstSuspend
{
    private class Context : SynchronizationContext { }

    private static volatile bool s_stop;
    private static readonly object[] s_older = new object[5000];

    private static async Task Wait() => await Task.Delay(20).ConfigureAwait(false);

    [Fact]
    public static void TestEntryPoint()
    {
        for (int i = 0; i < s_older.Length; i++)
        {
            s_older[i] = new object();
        }
        Context context = new Context();

        // Every collection frees an older object, so that the context moves each time
        Thread collector = new Thread(() =>
        {
            for (int i = 0; i < s_older.Length && !s_stop; i++)
            {
                s_older[i] = null;
                GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
            }
        });
        collector.Start();
        Thread.Sleep(20);

        SynchronizationContext original = SynchronizationContext.Current;
        SynchronizationContext.SetSynchronizationContext(context);
        Task task = Wait();
        s_stop = true;
        SynchronizationContext current = SynchronizationContext.Current;
        SynchronizationContext.SetSynchronizationContext(original);
        task.Wait();
        collector.Join();
        Assert.Same(context, current);
    }
}
