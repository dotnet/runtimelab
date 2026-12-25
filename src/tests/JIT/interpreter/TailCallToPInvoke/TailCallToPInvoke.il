// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Tail calls to a native method that calls managed code. That fails if the thread is still in cooperative GC mode.

.assembly extern System.Runtime { .publickeytoken = (B0 3F 5F 7F 11 D5 0A 3A ) }
.assembly extern System.Runtime.InteropServices { .publickeytoken = (B0 3F 5F 7F 11 D5 0A 3A ) }
.assembly extern xunit.core {}
.assembly TailCallToPInvoke {}
.module TailCallToPInvoke.dll

// Not interpreted
.class private abstract auto ansi sealed beforefieldinit Native extends [System.Runtime]System.Object
{
    .method public static pinvokeimpl("pinvoke" cdecl) int32 callFunction(native int 'function', int32 x) cil managed preservesig {}
}

.class public auto ansi beforefieldinit TailCallToPInvoke extends [System.Runtime]System.Object
{
    .method private static int32 Double(int32 x) cil managed noinlining
    {
        .custom instance void [System.Runtime.InteropServices]System.Runtime.InteropServices.UnmanagedCallersOnlyAttribute::.ctor() = ( 01 00 00 00 )
        .maxstack 2
        ldarg.0
        ldc.i4.2
        mul
        ret
    }

    .method private static int32 Call(native int 'function', int32 x, native int target) cil managed noinlining
    {
        .maxstack 2
        ldarg.0
        ldarg.1
        call int32 Native::callFunction(native int, int32)
        ret
    }

    .method private static int32 TailCall(native int 'function', int32 x, native int target) cil managed noinlining
    {
        .maxstack 2
        ldarg.0
        ldarg.1
        tail. call int32 Native::callFunction(native int, int32)
        ret
    }

    .method private static int32 TailCalli(native int 'function', int32 x, native int target) cil managed noinlining
    {
        .maxstack 3
        ldarg.0
        ldarg.1
        ldarg.2
        tail. calli int32(native int, int32)
        ret
    }

    .method public hidebysig static int32 Main() cil managed
    {
        .custom instance void [xunit.core]Xunit.FactAttribute::.ctor() = (
            01 00 00 00
        )
        .entrypoint
        .maxstack 4
        .locals init (int32 sum)
        // The direct call comes first because it can change the target of the call stub that the method has
        ldftn int32 TailCallToPInvoke::Double(int32)
        ldc.i4.5
        ldftn int32 Native::callFunction(native int, int32)
        call int32 TailCallToPInvoke::Call(native int, int32, native int)
        stloc.0
        ldftn int32 TailCallToPInvoke::Double(int32)
        ldc.i4.s 15
        ldftn int32 Native::callFunction(native int, int32)
        call int32 TailCallToPInvoke::TailCall(native int, int32, native int)
        ldloc.0
        add
        stloc.0
        ldftn int32 TailCallToPInvoke::Double(int32)
        ldc.i4.s 30
        ldftn int32 Native::callFunction(native int, int32)
        call int32 TailCallToPInvoke::TailCalli(native int, int32, native int)
        ldloc.0
        add
        ret
    }

    .method public hidebysig specialname rtspecialname instance void .ctor() cil managed
    {
        ldarg.0
        call instance void [System.Runtime]System.Object::.ctor()
        ret
    }
}
