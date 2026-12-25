// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// A call can throw before the called method runs: its target can't be prepared, or the delegate is null.
// The exception belongs to the call, not to the instruction after it. Calls directly in front of a try region
// and at the end of one show the difference.

.assembly extern legacy library mscorlib {}
.assembly extern xunit.core {}
.assembly extern System.Console
{
  .publickeytoken = (B0 3F 5F 7F 11 D5 0A 3A )
  .ver 4:0:0:0
}
.assembly ExceptionsFromCalls {}

.class public auto ansi beforefieldinit ExceptionsFromCalls extends [mscorlib]System.Object
{
  // The method has no valid IL
  .method private static void Invalid() cil managed noinlining
  {
    .maxstack  8
    add
    ret
  }

  .method private static void Nothing() cil managed noinlining
  {
    .maxstack  8
    ret
  }

  .method private static int32 InvalidBeforeTry() cil managed noinlining
  {
    .maxstack  1
    .locals init (int32 V_0)
    .try
    {
      call       void ExceptionsFromCalls::Invalid()
      .try
      {
        call       void ExceptionsFromCalls::Nothing()
        ldc.i4.1
        stloc.0
        leave.s    INNER
      }
      catch [mscorlib]System.InvalidProgramException
      {
        pop
        ldc.i4.2
        stloc.0
        leave.s    INNER
      }
      INNER:
      leave.s    DONE
    }
    catch [mscorlib]System.InvalidProgramException
    {
      pop
      ldc.i4.s   100
      stloc.0
      leave.s    DONE
    }
    DONE:
    ldloc.0
    ret
  }

  .method private static int32 InvalidAtEndOfTry() cil managed noinlining
  {
    .maxstack  1
    .locals init (int32 V_0)
    .try
    {
      call       void ExceptionsFromCalls::Invalid()
      leave.s    DONE
    }
    catch [mscorlib]System.InvalidProgramException
    {
      pop
      ldc.i4.s   100
      stloc.0
      leave.s    DONE
    }
    DONE:
    ldloc.0
    ret
  }

  .method private static int32 NullDelegateBeforeTry(class [mscorlib]System.Action action) cil managed noinlining
  {
    .maxstack  1
    .locals init (int32 V_0)
    .try
    {
      ldarg.0
      callvirt   instance void [mscorlib]System.Action::Invoke()
      .try
      {
        call       void ExceptionsFromCalls::Nothing()
        ldc.i4.1
        stloc.0
        leave.s    INNER
      }
      catch [mscorlib]System.NullReferenceException
      {
        pop
        ldc.i4.2
        stloc.0
        leave.s    INNER
      }
      INNER:
      leave.s    DONE
    }
    catch [mscorlib]System.NullReferenceException
    {
      pop
      ldc.i4.s   100
      stloc.0
      leave.s    DONE
    }
    DONE:
    ldloc.0
    ret
  }

  .method private static int32 NullDelegateAtEndOfTry(class [mscorlib]System.Action action) cil managed noinlining
  {
    .maxstack  1
    .locals init (int32 V_0)
    .try
    {
      ldarg.0
      callvirt   instance void [mscorlib]System.Action::Invoke()
      leave.s    DONE
    }
    catch [mscorlib]System.NullReferenceException
    {
      pop
      ldc.i4.s   100
      stloc.0
      leave.s    DONE
    }
    DONE:
    ldloc.0
    ret
  }

  // Prints the results that are not 100. Returns 0 if there are none.
  .method private static int32 Check(string name, int32 result) cil managed noinlining
  {
    .maxstack  2
    ldarg.1
    ldc.i4.s   100
    beq.s      PASS
    ldarg.0
    call       void [System.Console]System.Console::Write(string)
    ldstr      ": "
    call       void [System.Console]System.Console::Write(string)
    ldarg.1
    call       void [System.Console]System.Console::WriteLine(int32)
    ldc.i4.1
    ret
    PASS:
    ldc.i4.0
    ret
  }

  .method public static int32 Main() cil managed
  {
    .custom instance void [xunit.core]Xunit.FactAttribute::.ctor() = (
        01 00 00 00
    )
    .entrypoint
    .maxstack  3
    ldstr      "InvalidBeforeTry"
    call       int32 ExceptionsFromCalls::InvalidBeforeTry()
    call       int32 ExceptionsFromCalls::Check(string, int32)
    ldstr      "InvalidAtEndOfTry"
    call       int32 ExceptionsFromCalls::InvalidAtEndOfTry()
    call       int32 ExceptionsFromCalls::Check(string, int32)
    add
    ldstr      "NullDelegateBeforeTry"
    ldnull
    call       int32 ExceptionsFromCalls::NullDelegateBeforeTry(class [mscorlib]System.Action)
    call       int32 ExceptionsFromCalls::Check(string, int32)
    add
    ldstr      "NullDelegateAtEndOfTry"
    ldnull
    call       int32 ExceptionsFromCalls::NullDelegateAtEndOfTry(class [mscorlib]System.Action)
    call       int32 ExceptionsFromCalls::Check(string, int32)
    add
    ldc.i4.s   100
    add
    ret
  }
}
