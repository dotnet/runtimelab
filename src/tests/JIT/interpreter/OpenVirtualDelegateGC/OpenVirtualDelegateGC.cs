// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.Intrinsics;
using Xunit;

// Interpreted code calls compiled code through open virtual delegates. A GC during the call moves the object in the struct argument.
public class OpenVirtualDelegateGC
{
    private static readonly object[] s_garbage = new object[100];
    private static object s_object;

    [Fact]
    public static void TestEntryPoint()
    {
        Target target = new();
        StructDelegate structDelegate = typeof(TargetBase).GetMethod("StructMethod").CreateDelegate<StructDelegate>();
        VectorDelegate vectorDelegate = typeof(TargetBase).GetMethod("VectorMethod").CreateDelegate<VectorDelegate>();

        for (int i = 0; i < 10; i++)
        {
            object result = CallTarget(structDelegate, target, CreateStruct());
            Assert.Same(s_object, result);

            result = CallVectorTarget(vectorDelegate, target, CreateStruct());
            Assert.Same(s_object, result);
        }
    }

    // DOTNET_Interpreter has this name
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object CallTarget(StructDelegate structDelegate, Target target, LargeStruct largeStruct) =>
        structDelegate(target, 1, largeStruct, "text");

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object CallVectorTarget(VectorDelegate vectorDelegate, Target target, LargeStruct largeStruct) =>
        vectorDelegate(target, 1, largeStruct, Vector128.Create(6, 7, 8, 9), "text");

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static LargeStruct CreateStruct()
    {
        // The GC moves the object to the place of the garbage before it
        for (int i = 0; i < s_garbage.Length; i++)
            s_garbage[i] = new byte[100];

        s_object = new byte[100];
        Array.Clear(s_garbage);
        return new LargeStruct { Value1 = 2, Value2 = 3, Value3 = 4, Value4 = 5, Object = s_object };
    }
}
