// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.Intrinsics;

// In its own assembly, because the interpreter is used for all methods of the assembly that has the method in DOTNET_Interpreter
public struct LargeStruct
{
    public long Value1;
    public long Value2;
    public long Value3;
    public long Value4;
    public object Object;
}

public delegate object StructDelegate(TargetBase target, int value, LargeStruct largeStruct, string text);
public delegate object VectorDelegate(TargetBase target, int value, LargeStruct largeStruct, Vector128<int> vector, string text);

public abstract class TargetBase
{
    public abstract object StructMethod(int value, LargeStruct largeStruct, string text);
    public abstract object VectorMethod(int value, LargeStruct largeStruct, Vector128<int> vector, string text);
}

public class Target : TargetBase
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    public override object StructMethod(int value, LargeStruct largeStruct, string text)
    {
        GC.Collect(0, GCCollectionMode.Forced, blocking: true, compacting: true);
        return IsExpected(value, largeStruct, text) ? largeStruct.Object : null;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    public override object VectorMethod(int value, LargeStruct largeStruct, Vector128<int> vector, string text)
    {
        GC.Collect(0, GCCollectionMode.Forced, blocking: true, compacting: true);
        return IsExpected(value, largeStruct, text) && vector == Vector128.Create(6, 7, 8, 9) ? largeStruct.Object : null;
    }

    private static bool IsExpected(int value, LargeStruct largeStruct, string text) =>
        value == 1 && largeStruct.Value1 == 2 && largeStruct.Value2 == 3 && largeStruct.Value3 == 4 && largeStruct.Value4 == 5 && text == "text";
}
