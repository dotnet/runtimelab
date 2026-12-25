// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Linq;
using System.Runtime.CompilerServices;
using Xunit;

// Virtual calls whose results don't fit into the dispatch cache of the interpreter. The memory of replaced cache entries is
// freed by the next GC, but these calls don't cause any.
public class InterpreterDispatchCache
{
    public abstract class Base
    {
        public abstract int Increment(int x);
    }

    public class Derived<T, U> : Base
    {
        public override int Increment(int x) => x + 1;
    }

    [Fact]
    public static void MemoryIsLimited()
    {
        Type[] types = typeof(object).Assembly.GetExportedTypes()
            .Where(t => t.IsClass && !t.IsGenericType && !(t.IsAbstract && t.IsSealed)).Take(80).ToArray();
        Base[] objects = Enumerable.Range(0, 5000)
            .Select(i => (Base)Activator.CreateInstance(typeof(Derived<,>).MakeGenericType(types[i / 80], types[i % 80]))).ToArray();

        Assert.Equal(5000, CallAll(objects, 1));
        int collections = GC.CollectionCount(0);
        long before = Environment.WorkingSet;
        Assert.Equal(10_000_000, CallAll(objects, 2000));
        long growth = Environment.WorkingSet - before;
        if (GC.CollectionCount(0) == collections) // The growth was about 200 MB
            Assert.InRange(growth, long.MinValue, 50_000_000);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int CallAll(Base[] objects, int rounds)
    {
        int count = 0;
        for (int i = 0; i < rounds; i++)
        {
            foreach (Base o in objects)
                count = o.Increment(count);
        }
        return count;
    }
}
