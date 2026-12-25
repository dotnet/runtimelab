// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The runtime throws an exception for a call, and a method further up catches it while another thread collects garbage. In
// interpreted code, the native frames of the call are unwound after the catch. A GC during that time must not report the
// frames between the call and the catch, because the code of the catch has reused their stack.

using System;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Xunit;

public static class CollectAfterCatch
{
    private const int Iterations = 1000;

    private static volatile bool s_stop;

    [DllImport("CollectAfterCatchNoSuchLibrary")]
    private static extern int NoSuchLibrary(StringBuilder text, string value);

    [Fact]
    public static void MissingNativeLibrary() => Run<DllNotFoundException>(static s => NoSuchLibrary(new StringBuilder(s), s));

    [Fact]
    public static void MissingAssembly() => Run<System.IO.FileNotFoundException>(static s => Assembly.Load("CollectAfterCatchNoSuchAssembly").GetName().Name.Length + s.Length);

    [Fact]
    public static void ReflectionInvoke()
    {
        MethodInfo thrower = typeof(CollectAfterCatch).GetMethod(nameof(Throw), BindingFlags.NonPublic | BindingFlags.Static);
        Run<TargetInvocationException>(s => (int)thrower.Invoke(null, new object[] { s }));
    }

    private static int Throw(string s) => throw new InvalidOperationException(s);

    private static void Run<TException>(Func<string, int> call) where TException : Exception
    {
        s_stop = false;
        Thread collector = new Thread(Collect) { IsBackground = true };
        collector.Start();
        try
        {
            for (int i = 0; i < Iterations; i++)
            {
                string text = "text" + i;
                object[] kept = { text, new object() };
                Assert.Equal(typeof(TException).Name.Length + i % 16, CallAndCatch<TException>(call, text, i));
                Assert.Equal("text" + i, text);
                Assert.True(ReferenceEquals(text, kept[0]));
                Assert.Equal(typeof(object), kept[1].GetType());
            }
        }
        finally
        {
            s_stop = true;
            collector.Join();
        }
    }

    private static void Collect()
    {
        object[] kept = new object[256];
        for (int i = 0; !s_stop; i++)
        {
            kept[i % kept.Length] = new byte[100 + i % 1000];
            if (i % 200 == 0)
            {
                GC.Collect(i % 600 == 0 ? 1 : 0);
            }
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int CallAndCatch<TException>(Func<string, int> call, string text, int i) where TException : Exception
    {
        int[] numbers = new int[i % 16];
        try
        {
            return Outer(call, text);
        }
        catch (TException e)
        {
            return Use(e.GetType().Name, new string('a', i % 64), numbers, i, i * 2L, text);
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Outer(Func<string, int> call, string text)
    {
        string[] texts = { text, text + "!" };
        return Inner(call, texts[1], texts) + texts.Length;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Inner(Func<string, int> call, string text, object kept)
    {
        object box = text.Length;
        return call(text) + (int)box + kept.GetHashCode();
    }

    // Overwrites the interpreter stack of the methods that the exception went through
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Use(string name, string text, int[] numbers, int i, long l, string value)
    {
        long a = l + 1, b = l ^ 0x1234567, c = a * b, d = c + i;
        string s = string.Concat(text, value, d.ToString());
        return s.Length > 0 ? name.Length + numbers.Length : 0;
    }
}
