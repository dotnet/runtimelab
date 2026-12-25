// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using Xunit;

// The runtime reuses the internal data of a collected dynamic method for the next one, which can have another signature.
// Interpreted methods call compiled dynamic methods here.
public class DynamicMethodReuse
{
    private delegate int IntFunction(int a);
    private delegate double DoubleFunction(double a);
    private delegate long LongFunction(long a, long b, long c);

    [Fact]
    public static void DifferentSignatures()
    {
        for (int i = 0; i < 10; i++)
        {
            Assert.Equal(i + 7, CallInt(i));
            Collect();
            Assert.Equal(i * 0.5, CallDouble(i));
            Collect();
            Assert.Equal((i - 3L) ^ 5, CallLong(i, 3, 5));
            Collect();
        }
    }

    private static void Collect()
    {
        for (int i = 0; i < 2; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }
    }

    // The delegates have a target, so that they call the dynamic method without a shuffle thunk.

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int CallInt(int a)
    {
        var method = new DynamicMethod("Add", typeof(int), new[] { typeof(object), typeof(int) }, typeof(DynamicMethodReuse).Module);
        ILGenerator il = method.GetILGenerator();
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldc_I4_7);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Ret);
        return ((IntFunction)method.CreateDelegate(typeof(IntFunction), "target"))(a);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static double CallDouble(double a)
    {
        var method = new DynamicMethod("Half", typeof(double), new[] { typeof(object), typeof(double) }, typeof(DynamicMethodReuse).Module);
        ILGenerator il = method.GetILGenerator();
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldc_R8, 0.5);
        il.Emit(OpCodes.Mul);
        il.Emit(OpCodes.Ret);
        return ((DoubleFunction)method.CreateDelegate(typeof(DoubleFunction), "target"))(a);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static long CallLong(long a, long b, long c)
    {
        var method = new DynamicMethod("SubXor", typeof(long), new[] { typeof(object), typeof(long), typeof(long), typeof(long) }, typeof(DynamicMethodReuse).Module);
        ILGenerator il = method.GetILGenerator();
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Ldarg_2);
        il.Emit(OpCodes.Sub);
        il.Emit(OpCodes.Ldarg_3);
        il.Emit(OpCodes.Xor);
        il.Emit(OpCodes.Ret);
        return ((LongFunction)method.CreateDelegate(typeof(LongFunction), "target"))(a, b, c);
    }
}
