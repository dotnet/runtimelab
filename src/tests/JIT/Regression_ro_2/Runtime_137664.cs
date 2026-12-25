// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// A synchronized generic instance method needs both the this pointer for the monitor and the generic argument.

using System;
using System.Runtime.CompilerServices;
using System.Threading;
using Xunit;

public class Runtime_137664
{
    private int _value = 42;

    [MethodImpl(MethodImplOptions.Synchronized)]
    private string Test<T>(T value, int x)
    {
        GC.Collect();
        Assert.True(Monitor.IsEntered(this));
        return typeof(T).Name + ":" + value + ":" + (_value + x);
    }

    [MethodImpl(MethodImplOptions.Synchronized)]
    private string TestFilter<T>(T value)
    {
        try
        {
            throw new Exception();
        }
        catch (Exception) when (typeof(T) == typeof(string) && _value == 42)
        {
            return typeof(T).Name + ":" + value + ":" + _value;
        }
    }

    [MethodImpl(MethodImplOptions.Synchronized)]
    private void Throw<T>(T value) => throw new InvalidOperationException(typeof(T).Name);

    [Fact]
    public static void TestEntryPoint()
    {
        var obj = new Runtime_137664();
        Assert.Equal("String:a:43", obj.Test("a", 1));
        Assert.Equal("Version:1.2:44", obj.Test(new Version(1, 2), 2));
        Assert.Equal("Int32:3:45", obj.Test(3, 3));
        Assert.Equal("String:b:42", obj.TestFilter("b"));
        Assert.Equal("String", Assert.Throws<InvalidOperationException>(() => obj.Throw("c")).Message);
        Assert.False(Monitor.IsEntered(obj));
    }
}
