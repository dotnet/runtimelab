// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Runtime.CompilerServices;
using Xunit;

// A struct whose fields the JIT has promoted, but doesn't track, because there are too many locals (the project sets a
// low limit). At the end nothing uses the fields alone, only the struct as a whole. Other locals must not get its place
// in the frame while the loop still needs it.
public unsafe class UntrackedStructFields
{
    private struct Two
    {
        public int A, B;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static long Next(long x) => x * 31 + 7;

    [MethodImpl(MethodImplOptions.NoInlining)]
    [SkipLocalsInit]
    private static long Loop(int n)
    {
        Two t;
        int zero = 0;
        long r = 0;
        long* w = (long*)&t;
        *w = n * 0x300000005L;
        for (int i = 0; i < n; i++)
        {
            long* q = (long*)&t;
            r = r * 3 + (int)(*q >> 7);
            if (zero != 0)
            {
                r += t.A + t.B;
            }
            // The common subexpressions become locals after the promotion of the struct
            long a = Next(i), b = Next(a + 1), c = Next(b + 2), d = Next(c + 3), e = Next(d + 4), f = Next(e + 5);
            long g = Next(a ^ b), h = Next(c ^ d), k = Next(e ^ f), l = Next(g + h);
            r += (a + b) * (c + d) + (e + f) * (g + h) + (k + l) + (a ^ d) + (b ^ e) + (c ^ f);
            r ^= (a + b) + (c + d) * (e + f) - (g + h) * (k + l);
            r += (a * c) ^ (b * d) ^ (c * e) ^ (d * f) ^ (e * g) ^ (f * h);
            r -= (a * c) + (b * d) + (c * e) + (d * f) + (e * g) + (f * h);
        }
        return r;
    }

    [Fact]
    public static void StructIsStillInUse()
    {
        for (int i = 0; i < 3; i++)
        {
            Assert.Equal(1030945728240390216, Loop(20));
        }
    }
}
