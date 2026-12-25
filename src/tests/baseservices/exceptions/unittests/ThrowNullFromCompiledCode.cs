// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Compiled code throws null and interpreted code catches the NullReferenceException.

using System;
using System.Reflection.Emit;
using TestLibrary;
using Xunit;

public static class ThrowNullFromCompiledCode
{
    [ConditionalFact(typeof(Utilities), nameof(Utilities.IsReflectionEmitSupported))]
    public static void CatchInCaller()
    {
        // With DOTNET_InterpMode=1, methods of System.Private.CoreLib are compiled and this method is interpreted
        DynamicMethod method = new DynamicMethod("ThrowNull", typeof(void), null, typeof(object).Module);
        ILGenerator il = method.GetILGenerator();
        il.Emit(OpCodes.Ldnull);
        il.Emit(OpCodes.Throw);
        Action throwNull = method.CreateDelegate<Action>();

        bool caught = false;
        try
        {
            throwNull();
        }
        catch (NullReferenceException)
        {
            caught = true;
        }

        Assert.True(caught);
    }
}
