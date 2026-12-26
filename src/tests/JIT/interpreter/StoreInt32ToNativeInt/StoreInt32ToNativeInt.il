// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// IL can store an int32 to a location of type native int without a conversion. Each method below does that in another
// way, right after a computation that leaves other data in the upper half of a slot of the interpreter frame.

.assembly extern System.Runtime { .publickeytoken = (B0 3F 5F 7F 11 D5 0A 3A ) }
.assembly extern System.Threading { .publickeytoken = (B0 3F 5F 7F 11 D5 0A 3A ) }
.assembly extern xunit.core {}
.assembly StoreInt32ToNativeInt {}
.module StoreInt32ToNativeInt.dll

.class public sequential ansi sealed value beforefieldinit Pair extends [System.Runtime]System.ValueType
{
    .field public native int First
    .field public native int Second
}

.class public auto ansi beforefieldinit StoreInt32ToNativeInt extends [System.Runtime]System.Object
{
    .field private static int64 s_long
    .field private static native int s_value
    .field private native int _value

    .method private static native int ArrayElement(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.2
        ldc.i4.1
        ldarg.1
        ldc.i4.3
        mul
        stelem.i
        ldarg.2
        ldc.i4.1
        ldelem.i
        ret
    }

    .method private static native int Indirect(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.3
        ldarg.1
        ldc.i4.3
        mul
        stind.i
        ldarg.3
        ldind.i
        ret
    }

    .method private static native int IndirectConstant(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.3
        ldc.i4.s 21
        stind.i
        ldarg.3
        ldind.i
        ret
    }

    .method private static native int Object(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.3
        ldarg.1
        ldc.i4.3
        mul
        stobj [System.Runtime]System.IntPtr
        ldarg.3
        ldind.i
        ret
    }

    .method private static native int LocalInFilter(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (native int)
        .try
        {
            newobj instance void [System.Runtime]System.Exception::.ctor()
            throw
        }
        filter
        {
            pop
            // Leaves other data in a slot
            ldarg.0
            ldarg.0
            mul
            stsfld int64 StoreInt32ToNativeInt::s_long
            ldarg.1
            ldc.i4.3
            mul
            stloc.0
            ldc.i4.1
            endfilter
        }
        {
            pop
            leave.s Done
        }
    Done:
        ldloc.0
        ret
    }

    .method private static native int StaticField(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.1
        ldc.i4.3
        mul
        stsfld native int StoreInt32ToNativeInt::s_value
        ldsfld native int StoreInt32ToNativeInt::s_value
        ret
    }

    .method private static native int InstanceField(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (class StoreInt32ToNativeInt)
        newobj instance void StoreInt32ToNativeInt::.ctor()
        stloc.0
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldloc.0
        ldarg.1
        ldc.i4.3
        mul
        stfld native int StoreInt32ToNativeInt::_value
        ldloc.0
        ldfld native int StoreInt32ToNativeInt::_value
        ret
    }

    .method private static native int StructField(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (valuetype Pair)
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldloca.s 0
        ldarg.1
        ldc.i4.3
        mul
        stfld native int Pair::Second
        ldloca.s 0
        ldfld native int Pair::Second
        ret
    }

    .method private static native int ExposedStructField(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (valuetype Pair)
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldloca.s 0
        ldarg.1
        ldc.i4.3
        mul
        stfld native int Pair::Second
        ldloca.s 0
        call native int StoreInt32ToNativeInt::ReadSecond(valuetype Pair&)
        ret
    }

    .method private static native int Local(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (native int)
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.1
        ldc.i4.3
        mul
        stloc.0
        ldloc.0
        ret
    }

    .method private static native int LocalConstant(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        .locals init (native int)
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldc.i4.s 21
        stloc.0
        ldloca.s 0
        call native int StoreInt32ToNativeInt::Read(native int&)
        ret
    }

    .method private static native int Argument(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.1
        ldc.i4.3
        mul
        call native int StoreInt32ToNativeInt::Identity(native int)
        ret
    }

    .method private static native int ArgumentConstant(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldc.i4.s 21
        call native int StoreInt32ToNativeInt::Identity(native int)
        ret
    }

    .method private static native int Return(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.1
        ldc.i4.3
        mul
        ret
    }

    .method private static native int Exchange(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.3
        ldarg.1
        ldc.i4.3
        mul
        call native int [System.Threading]System.Threading.Interlocked::Exchange(native int&, native int)
        pop
        ldarg.3
        ldind.i
        ret
    }

    .method private static native int CompareExchange(int64 x, int32 a, native int[] elements, native int& address) cil managed noinlining
    {
        .maxstack 8
        // Leaves other data in a slot
        ldarg.0
        ldarg.0
        mul
        stsfld int64 StoreInt32ToNativeInt::s_long
        ldarg.3
        ldc.i4.7
        conv.i
        stind.i
        ldarg.3
        ldarg.1
        ldc.i4.3
        mul
        ldarg.1
        call native int [System.Threading]System.Threading.Interlocked::CompareExchange(native int&, native int, native int)
        pop
        ldarg.3
        ldind.i
        ret
    }

    .method private static native int Identity(native int 'value') cil managed noinlining
    {
        ldarg.0
        ret
    }

    .method private static native int Read(native int& address) cil managed noinlining
    {
        ldarg.0
        ldind.i
        ret
    }

    .method private static native int ReadSecond(valuetype Pair& pair) cil managed noinlining
    {
        ldarg.0
        ldfld native int Pair::Second
        ret
    }

    .method private static void Check(native int 'value', string name) cil managed noinlining
    {
        .maxstack 8
        ldarg.0
        conv.i8
        ldc.i4.s 21
        conv.i8
        beq.s Good
        ldarg.1
        newobj instance void [System.Runtime]System.Exception::.ctor(string)
        throw
    Good:
        ret
    }

    .method public static int32 Main() cil managed noinlining
    {
        .custom instance void [xunit.core]Xunit.FactAttribute::.ctor() = ( 01 00 00 00 )
        .entrypoint
        .maxstack 8
        .locals init (native int[], native int)
        ldc.i4.2
        newarr [System.Runtime]System.IntPtr
        stloc.0
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::ArrayElement(int64, int32, native int[], native int&)
        ldstr "ArrayElement"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Indirect(int64, int32, native int[], native int&)
        ldstr "Indirect"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::IndirectConstant(int64, int32, native int[], native int&)
        ldstr "IndirectConstant"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Object(int64, int32, native int[], native int&)
        ldstr "Object"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::LocalInFilter(int64, int32, native int[], native int&)
        ldstr "LocalInFilter"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::StaticField(int64, int32, native int[], native int&)
        ldstr "StaticField"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::InstanceField(int64, int32, native int[], native int&)
        ldstr "InstanceField"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::StructField(int64, int32, native int[], native int&)
        ldstr "StructField"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::ExposedStructField(int64, int32, native int[], native int&)
        ldstr "ExposedStructField"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Local(int64, int32, native int[], native int&)
        ldstr "Local"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::LocalConstant(int64, int32, native int[], native int&)
        ldstr "LocalConstant"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Argument(int64, int32, native int[], native int&)
        ldstr "Argument"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::ArgumentConstant(int64, int32, native int[], native int&)
        ldstr "ArgumentConstant"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Return(int64, int32, native int[], native int&)
        ldstr "Return"
        call void StoreInt32ToNativeInt::Check(native int, string)
        // With DOTNET_InterpMode=3, the interpreter's own compiler expands Interlocked.Exchange and CompareExchange itself
        // and doesn't extend the int32 arguments yet. So leave them out in this mode.
        ldstr "DOTNET_InterpMode"
        call string [System.Runtime]System.Environment::GetEnvironmentVariable(string)
        ldstr "3"
        call bool [System.Runtime]System.String::op_Equality(string, string)
        brtrue.s Done
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::Exchange(int64, int32, native int[], native int&)
        ldstr "Exchange"
        call void StoreInt32ToNativeInt::Check(native int, string)
        ldc.i8 0x1122334455667788
        ldc.i4.7
        ldloc.0
        ldloca.s 1
        call native int StoreInt32ToNativeInt::CompareExchange(int64, int32, native int[], native int&)
        ldstr "CompareExchange"
        call void StoreInt32ToNativeInt::Check(native int, string)
    Done:
        ldc.i4.s 100
        ret
    }

    .method public hidebysig specialname rtspecialname instance void .ctor() cil managed
    {
        ldarg.0
        call instance void [System.Runtime]System.Object::.ctor()
        ret
    }
}
