// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Diagnostics;
using System.Runtime.CompilerServices;

// The test projects list this assembly in DOTNET_InterpTieringExcludeAssemblies. It is interpreted, but not optimized.
public static class InterpreterOptimizerExcluded
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static string NameOfCaller() => new StackFrame(1).GetMethod().Name;

    // These return the name of their caller if they are inlined, otherwise their own name
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static string NotInlined() => NameOfCaller() + "!";

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    public static string NotInlinedGeneric<T>() => NameOfCaller() + "!";

    // Returns the name of this method if it is optimized, because the other method may be inlined
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static string CallInlinee() => InterpreterOptimizerInlinee.Inlinee() + "!";
}
