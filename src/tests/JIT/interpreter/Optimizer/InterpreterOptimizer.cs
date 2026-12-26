// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Numerics;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Intrinsics;
using System.Runtime.Intrinsics.Arm;
using System.Runtime.Intrinsics.X86;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

internal static class Native
{
    [DllImport("kernel32", EntryPoint = "Sleep")]
    public static extern void SleepWindows(uint milliseconds);

    [DllImport("libc", EntryPoint = "usleep")]
    public static extern int SleepUnix(uint microseconds);

    // These return the bytes at the source, rotated by one. They write the result while they read the source.
    [DllImport("pinvoke", EntryPoint = "rotateBytes3")]
    public static extern unsafe Bytes3 RotateBytes3(Bytes3* source);

    [DllImport("pinvoke", EntryPoint = "rotateBytes5")]
    public static extern unsafe Bytes5 RotateBytes5(Bytes5* source);

    [DllImport("pinvoke", EntryPoint = "rotateBytes6")]
    public static extern unsafe Bytes6 RotateBytes6(Bytes6* source);

    [DllImport("pinvoke", EntryPoint = "rotateBytes7")]
    public static extern unsafe Bytes7 RotateBytes7(Bytes7* source);

    [DllImport("pinvoke", EntryPoint = "rotateBytes24")]
    public static extern unsafe Bytes24 RotateBytes24(Bytes24* source);
}

internal struct Bytes3
{
    public byte A, B, C;
}

internal struct Bytes5
{
    public byte A, B, C, D, E;
}

internal struct Bytes6
{
    public byte A, B, C, D, E, F;
}

internal struct Bytes7
{
    public byte A, B, C, D, E, F, G;
}

internal struct Bytes24
{
    public long A, B, C;
}

// Runs with DOTNET_InterpTieredCompilation, see the project files. The methods are compiled by the interpreter's
// compiler first and by the optimizing compiler as soon as they are called or have looped often enough.
public unsafe class InterpreterOptimizer
{
    private const MethodImplOptions NoInlining = MethodImplOptions.NoInlining;
    private const MethodImplOptions AggressiveInlining = MethodImplOptions.AggressiveInlining;

    // Enough calls to reach the threshold of the project that compiles in the background
    private const int WarmUp = 200;

    private static int s_calls;
    private static int s_int;
    private static object s_object = "x";
    private static readonly int[] s_array = { 1, 2 };

    // ------------------------------------------------------------------------------------------------------------
    // Methods are really optimized: the stack trace shows that a method has been inlined

    [MethodImpl(NoInlining)]
    private static string NameOfCaller() => new StackFrame(1).GetMethod().Name;

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static string Inlined() => NameOfCaller() + "!";

    [MethodImpl(NoInlining)]
    private static string CallInlined() => Inlined() + "!";

    // Every async method contains calls to methods with a small localloc
    [MethodImpl(NoInlining)]
    private static async Task<string> CallInlinedAsync(Task task)
    {
        await task;
        return Inlined() + "!";
    }

    private static void CheckOptimized(Func<string> method, string expected)
    {
        Stopwatch time = Stopwatch.StartNew();
        string actual;
        int calls = 0;
        do
        {
            actual = method();
            if (++calls > WarmUp)
            {
                Thread.Sleep(1);
            }
        }
        while ((actual != expected) && (time.Elapsed < TimeSpan.FromMinutes(1)));
        Assert.Equal(expected, actual);
    }

    // Tells if the stack trace shows whether a method is optimized. The interpreter and the optimizing compiler are not
    // a part of every build, and the stress modes of the JIT also change which methods the optimizing compiler inlines.
    private static bool HasOptimizer()
    {
        return !TestLibrary.CoreClrConfigurationDetection.IsAnyJitStress &&
            (Environment.GetEnvironmentVariable("DOTNET_InterpTieredCompilation") != null) &&
            HasLibrary("clrinterpreter") &&
            HasLibrary("clrjit_universal_interp_" + RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant());

        static bool HasLibrary(string name)
        {
            name = OperatingSystem.IsWindows() ? name + ".dll" : OperatingSystem.IsMacOS() ? $"lib{name}.dylib" : $"lib{name}.so";
            return File.Exists(Path.Combine(Path.GetDirectoryName(typeof(object).Assembly.Location), name));
        }
    }

    [Fact]
    public static void MethodsAreOptimized()
    {
        if (HasOptimizer())
        {
            CheckOptimized(CallInlined, nameof(CallInlined) + "!!");
            CheckOptimized(() => CallInlinedAsync(Task.CompletedTask).Result, "MoveNext!!");
        }
    }

    [MethodImpl(NoInlining)]
    private static string CallExcluded() =>
        InterpreterOptimizerInlinee.Inlinee() + InterpreterOptimizerExcluded.NotInlined() + InterpreterOptimizerExcluded.NotInlinedGeneric<Outer>();

    [Fact]
    public static void ExcludedAssembliesAreNotOptimized()
    {
        if (HasOptimizer())
        {
            for (int i = 0; i < WarmUp; i++)
            {
                Assert.Equal("Inlinee!!", InterpreterOptimizerExcluded.CallInlinee());
            }

            // Methods are optimized in the order in which they get hot. When this one is done, the other would be as well.
            CheckOptimized(CallExcluded, "CallExcluded!NotInlined!NotInlinedGeneric!");
            Assert.Equal("Inlinee!!", InterpreterOptimizerExcluded.CallInlinee());
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Struct results of calls. The interpreter writes results in units of eight bytes.

    private struct Outer
    {
        public int Before;
        public ThreeInts Inner;
    }

    private struct ByteOuter
    {
        public byte Before;
        public ThreeBytes Inner;
        public int After;
    }

    private struct EndOuter
    {
        public long Before;
        public ThreeInts Inner;
        public int After;
    }

    [MethodImpl(NoInlining)]
    private static long ResultIntoParameter(Outer outer, long next)
    {
        outer.Inner = Compiled.GetThreeInts();
        return next;
    }

    [MethodImpl(NoInlining)]
    private static int ResultIntoLocal(int value)
    {
        EndOuter outer;
        outer.Before = value;
        outer.After = value;
        outer.Inner = Compiled.GetThreeInts();
        Use(ref outer);
        return outer.After + outer.Inner.C + (int)outer.Before;
    }

    [MethodImpl(NoInlining)]
    private static int SmallResultIntoLocal(byte value)
    {
        ByteOuter outer;
        outer.Before = value;
        outer.After = value;
        outer.Inner = Compiled.GetThreeBytes();
        Use(ref outer);
        return outer.Before + outer.After + outer.Inner.A + outer.Inner.C;
    }

    [MethodImpl(NoInlining)]
    private static ThreeInts ReturnResult(int value)
    {
        ThreeInts result = Compiled.GetThreeInts();
        result.B = value;
        return result;
    }

    // The JIT stores the fields of these results in separate locals

    private struct SmallFields
    {
        public byte A;
        public short B;
        public int C;
        public string D;
    }

    [MethodImpl(NoInlining)]
    private static SmallFields GetSmallFields(int value) =>
        new SmallFields { A = (byte)value, B = (short)-value, C = value, D = "x" + value };

    [MethodImpl(NoInlining)]
    private static string FieldsInLoop(int count)
    {
        SmallFields fields = default;
        int sum = 0;
        for (int i = 0; i < count; i++)
        {
            fields = GetSmallFields(fields.A + i);
            sum += fields.A * 100 + fields.B;
        }
        return sum + fields.D + fields.C;
    }

    [MethodImpl(NoInlining)]
    private static (int, string) GetPair(int value) => (value, "y" + value);

    [MethodImpl(NoInlining)]
    private static string UsePair(int value)
    {
        (int number, string text) = GetPair(value);
        GC.Collect(0);
        return text + number;
    }

    [MethodImpl(NoInlining)]
    private static string UseOneField(int value) => GetPair(value).Item2;

    [MethodImpl(NoInlining)]
    private static (int, int) GetInts(int value) => (value, value + 5);

    [MethodImpl(NoInlining)]
    private static void ThrowIfZero(int value)
    {
        if (value == 0)
        {
            throw new ArgumentException();
        }
    }

    [MethodImpl(NoInlining)]
    private static int FieldsInHandler(int value)
    {
        (int First, int Second) pair = (1, 2);
        try
        {
            pair = GetInts(value);
            pair.First++;
            ThrowIfZero(value);
            pair.Second = 7;
        }
        catch (ArgumentException)
        {
            pair.Second *= 3;
        }
        return pair.First * 100 + pair.Second;
    }

    [MethodImpl(NoInlining)]
    private static void Use<T>(ref T value) => s_calls++;

    [Fact]
    public static void StructResults()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(42, ResultIntoParameter(default, 42));
            Assert.Equal(87, ResultIntoLocal(42));
            Assert.Equal(88, SmallResultIntoLocal(42));
            ThreeInts result = ReturnResult(i);
            Assert.Equal((1, i, 3), (result.A, result.B, result.C));
            Assert.Equal("990x66", FieldsInLoop(4));
            Assert.Equal("y55", UsePair(5));
            Assert.Equal("y6", UseOneField(6));
            Assert.Equal(115, FieldsInHandler(0));
            Assert.Equal(407, FieldsInHandler(3));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Arguments: moves of arguments are combined, and arguments are computed in the slots that the callee reads

    private struct ReferenceAndInts
    {
        public object Reference;
        public int A;
        public int B;
    }

    private struct ReferenceAndFloats
    {
        public object Reference;
        public float A;
        public int B;
        public float C;
    }

    [MethodImpl(NoInlining)]
    private static int TakeStructAndAddress(ReferenceAndInts value, out int result, int x, int y)
    {
        result = x + value.A + value.B;
        return y;
    }

    [MethodImpl(NoInlining)]
    private static int PassStructAndAddress(int x, int y)
    {
        int result;
        return TakeStructAndAddress(default, out result, x, y) + result;
    }

    [MethodImpl(NoInlining)]
    private static long TakeStructAndLong(ReferenceAndInts value, long x, int y) => value.A + value.B + x + y;

    [MethodImpl(NoInlining)]
    private static long PassStructAndLong(int x, long y) => TakeStructAndLong(default, y * 3, x);

    [MethodImpl(NoInlining)]
    private static double TakeStructAndDouble(ReferenceAndFloats value, double x, int y, float z) =>
        value.A + value.B + value.C + x + y + z;

    [MethodImpl(NoInlining)]
    private static double PassStructAndDouble(int x, double y, float z) =>
        TakeStructAndDouble(new ReferenceAndFloats { A = z, B = x, C = z * 2 }, y * 3, x, z);

    // The slot has an int until the first call returns, and the reference to a string after that
    [MethodImpl(NoInlining)]
    private static string CollectAndFormat(int value)
    {
        GC.Collect();
        return value.ToString();
    }

    [MethodImpl(NoInlining)]
    private static int TakeReference(object value) => ((string)value).Length;

    [MethodImpl(NoInlining)]
    private static int PassResult(int value) => TakeReference(CollectAndFormat(value));

    [Fact]
    public static void Arguments()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(100, PassStructAndAddress(40, 60));
            Assert.Equal(16, PassStructAndLong(1, 5));
            Assert.Equal(25, PassStructAndDouble(2, 5, 1.5f));
        }
        for (int i = 0; i < 50; i++)
        {
            Assert.Equal(5, PassResult(12345));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Arguments that are aligned to 16 bytes

    private struct VectorAndInt
    {
        public Vector128<int> Vector;
        public int Value;
    }

    private interface IAligned
    {
        string Instance(int a, Vector128<int> b, string c, Int128 d, int e);
    }

    private class Aligned : IAligned
    {
        [MethodImpl(NoInlining)]
        public virtual string Instance(int a, Vector128<int> b, string c, Int128 d, int e) =>
            "instance " + Static(a, b, c, d, e);

        [MethodImpl(NoInlining)]
        public static string Static(int a, Vector128<int> b, string c, Int128 d, int e)
        {
            GC.Collect(0);
            return $"{a} {b} {c} {d} {e}";
        }

        [MethodImpl(NoInlining)]
        public static string VectorFirst(Vector128<int> a, string b, int c) => $"{a} {b} {c}";

        [MethodImpl(NoInlining)]
        public static string Structs(ReferenceAndInts a, VectorAndInt b, string c, Vector256<long> d, byte e) =>
            $"{a.A} {b.Vector} {b.Value} {c} {d} {e}";
    }

    private delegate string AlignedDelegate(int a, Vector128<int> b, string c, Int128 d, int e);
    private delegate string OpenAlignedDelegate(Aligned obj, int a, Vector128<int> b, string c, Int128 d, int e);

    [MethodImpl(NoInlining)]
    private static Vector128<int> CreateVector(int value) => Vector128.Create(value, 1, 2, 3);

    [MethodImpl(NoInlining)]
    private static string CallStatic(int x) => Aligned.Static(x, CreateVector(x), "s" + x, x * 2, x + 1);

    [MethodImpl(NoInlining)]
    private static string CallVectorFirst(int x) => Aligned.VectorFirst(CreateVector(x), "s" + x, x + 1);

    [MethodImpl(NoInlining)]
    private static string CallStructs(int x) =>
        Aligned.Structs(new ReferenceAndInts { A = x }, new VectorAndInt { Vector = CreateVector(x), Value = x + 1 },
                        "s" + x, Vector256.Create(1L, 2, 3, x), (byte)x);

    [MethodImpl(NoInlining)]
    private static string CallVirtual(Aligned obj, int x) =>
        obj.Instance(x, CreateVector(x), "s" + x, x * 2, x + 1);

    [MethodImpl(NoInlining)]
    private static string CallInterface(IAligned obj, int x) =>
        obj.Instance(x, CreateVector(x), "s" + x, x * 2, x + 1);

    [MethodImpl(NoInlining)]
    private static string CallDelegate(AlignedDelegate function, int x) =>
        function(x, CreateVector(x), "s" + x, x * 2, x + 1);

    [MethodImpl(NoInlining)]
    private static string CallOpenDelegate(OpenAlignedDelegate function, Aligned obj, int x) =>
        function(obj, x, CreateVector(x), "s" + x, x * 2, x + 1);

    [MethodImpl(NoInlining)]
    private static unsafe string CallPointer(delegate*<int, Vector128<int>, string, Int128, int, string> function, int x) =>
        function(x, CreateVector(x), "s" + x, x * 2, x + 1);

    [Fact]
    public static unsafe void AlignedArguments()
    {
        Aligned obj = new Aligned();
        AlignedDelegate openStatic = Aligned.Static;
        AlignedDelegate closedInstance = obj.Instance;
        OpenAlignedDelegate openInstance = (OpenAlignedDelegate)Delegate.CreateDelegate(
            typeof(OpenAlignedDelegate), typeof(Aligned).GetMethod(nameof(Aligned.Instance)));

        for (int i = 0; i < WarmUp; i++)
        {
            const string Expected = "7 <7, 1, 2, 3> s7 14 8";
            Assert.Equal(Expected, CallStatic(7));
            Assert.Equal("<7, 1, 2, 3> s7 8", CallVectorFirst(7));
            Assert.Equal("7 <7, 1, 2, 3> 8 s7 <1, 2, 3, 7> 7", CallStructs(7));
            Assert.Equal("instance " + Expected, CallVirtual(obj, 7));
            Assert.Equal("instance " + Expected, CallInterface(obj, 7));
            Assert.Equal(Expected, CallDelegate(openStatic, 7));
            Assert.Equal("instance " + Expected, CallDelegate(closedInstance, 7));
            Assert.Equal("instance " + Expected, CallOpenDelegate(openInstance, obj, 7));
            Assert.Equal(Expected, CallPointer(&Aligned.Static, 7));
        }
    }

    // stackalloc of a variable size, or in a loop. The memory is freed when the method returns, whatever it returns.

    [MethodImpl(NoInlining)]
    private static long StackAllocLong(int count)
    {
        long* memory = stackalloc long[count];
        long sum = 0;
        for (int i = 0; i < count; i++)
        {
            sum += memory[i]; // is zero
            memory[i] = i;
        }
        for (int i = 0; i < count; i++)
        {
            sum += memory[i];
        }
        return sum;
    }

    [MethodImpl(NoInlining)]
    private static void StackAllocVoid(int count, int[] result)
    {
        int* memory = stackalloc int[count];
        memory[count - 1] = count;
        result[0] = memory[count - 1];
    }

    [MethodImpl(NoInlining)]
    private static Bytes24 StackAllocStruct(int count)
    {
        long* memory = stackalloc long[count];
        memory[count - 1] = count;
        return new Bytes24 { A = memory[count - 1], C = memory[0] };
    }

    [MethodImpl(NoInlining)]
    private static sbyte StackAllocSmall(int count)
    {
        sbyte* memory = stackalloc sbyte[count];
        memory[count - 1] = -5;
        return memory[count - 1];
    }

    [MethodImpl(NoInlining)]
    private static int StackAllocInLoop(int count)
    {
        int sum = 0;
        for (int i = 1; i <= count; i++)
        {
            int* constant = stackalloc int[2];
            int* variable = stackalloc int[i];
            sum += constant[0] + constant[1] + variable[i - 1]; // is zero
            constant[1] = variable[i - 1] = i;
            sum += constant[1] + variable[i - 1];
        }
        return sum;
    }

    [MethodImpl(NoInlining)]
    private static int StackAllocRecursive(int depth)
    {
        int* memory = stackalloc int[depth + 1];
        memory[depth] = depth;
        int sum = (depth == 0) ? 0 : StackAllocRecursive(depth - 1);
        return sum + memory[depth];
    }

    [MethodImpl(NoInlining)]
    private static int StackAllocThrow(int count)
    {
        int* memory = stackalloc int[count];
        memory[0] = count;
        throw new InvalidOperationException(memory[0].ToString());
    }

    [MethodImpl(NoInlining)]
    private static int StackAllocCatch(int count)
    {
        int* memory = stackalloc int[count];
        memory[count - 1] = 1;
        try
        {
            StackAllocThrow(count);
        }
        catch (InvalidOperationException e)
        {
            memory[count - 1] += int.Parse(e.Message);
        }
        return memory[count - 1];
    }

    private static int StackAllocInlined(int value)
    {
        int* memory = stackalloc int[2];
        memory[0] += value;
        memory[1] += value;
        return memory[0] + memory[1];
    }

    [MethodImpl(NoInlining)]
    private static int StackAllocInlinedInLoop(int count)
    {
        int sum = 0;
        for (int i = 0; i < count; i++)
        {
            sum += StackAllocInlined(i);
        }
        return sum;
    }

    [Fact]
    public static void StackAllocations()
    {
        int[] result = new int[1];
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(4950, StackAllocLong(100));
            StackAllocVoid(9, result);
            Assert.Equal(9, result[0]);
            Bytes24 bytes = StackAllocStruct(20);
            Assert.Equal((20, 0, 0), (bytes.A, bytes.B, bytes.C));
            Assert.Equal(-5, StackAllocSmall(3));
            Assert.Equal(110, StackAllocInLoop(10));
            Assert.Equal(210, StackAllocRecursive(20));
            Assert.Equal(31, StackAllocCatch(30));
            Assert.Equal(90, StackAllocInlinedInLoop(10));
        }
    }

    // Native functions can get a buffer for their result, which must not overlap the memory that they read. Windows x64
    // uses one for structs of 3, 5, 6 and 7 bytes, too.

    private struct Holder
    {
        public byte Before;
        public Bytes3 Bytes3;
        public byte Between;
        public Bytes24 Bytes24;
    }

    [MethodImpl(NoInlining)]
    private static void SetBytes(void* bytes, int count)
    {
        for (int i = 0; i < count; i++)
        {
            ((byte*)bytes)[i] = (byte)(i + 1);
        }
    }

    [MethodImpl(NoInlining)]
    private static string ToHex(void* bytes, int count) => Convert.ToHexString(new ReadOnlySpan<byte>(bytes, count));

    [MethodImpl(NoInlining)]
    private static string RotateBytes3()
    {
        Bytes3 bytes;
        SetBytes(&bytes, 3);
        bytes = Native.RotateBytes3(&bytes);
        bytes = Native.RotateBytes3(&bytes);
        return ToHex(&bytes, 3);
    }

    [MethodImpl(NoInlining)]
    private static string RotateBytes5()
    {
        Bytes5 bytes;
        SetBytes(&bytes, 5);
        bytes = Native.RotateBytes5(&bytes);
        bytes = Native.RotateBytes5(&bytes);
        return ToHex(&bytes, 5);
    }

    [MethodImpl(NoInlining)]
    private static string RotateBytes6()
    {
        Bytes6 bytes;
        SetBytes(&bytes, 6);
        bytes = Native.RotateBytes6(&bytes);
        bytes = Native.RotateBytes6(&bytes);
        return ToHex(&bytes, 6);
    }

    [MethodImpl(NoInlining)]
    private static string RotateBytes7()
    {
        Bytes7 bytes;
        SetBytes(&bytes, 7);
        bytes = Native.RotateBytes7(&bytes);
        bytes = Native.RotateBytes7(&bytes);
        return ToHex(&bytes, 7);
    }

    [MethodImpl(NoInlining)]
    private static string RotateBytes24()
    {
        Bytes24 bytes;
        SetBytes(&bytes, 24);
        bytes = Native.RotateBytes24(&bytes);
        bytes = Native.RotateBytes24(&bytes);
        return ToHex(&bytes, 24);
    }

    [MethodImpl(NoInlining)]
    private static string RotateFields()
    {
        Holder holder = default;
        SetBytes(&holder.Bytes3, 3);
        SetBytes(&holder.Bytes24, 24);
        holder.Bytes3 = Native.RotateBytes3(&holder.Bytes3);
        holder.Bytes24 = Native.RotateBytes24(&holder.Bytes24);
        return $"{holder.Before} {ToHex(&holder.Bytes3, 3)} {holder.Between} {ToHex(&holder.Bytes24, 24)}";
    }

    [MethodImpl(NoInlining)]
    private static string RotateWithPointer()
    {
        delegate*<Bytes24*, Bytes24> rotate = &Native.RotateBytes24;
        Bytes24 bytes;
        SetBytes(&bytes, 24);
        bytes = rotate(&bytes);
        return ToHex(&bytes, 24);
    }

    [Fact]
    public static void NativeStructResults()
    {
        const string Rotated24 = "02030405060708090A0B0C0D0E0F10111213141516171801";
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal("030102", RotateBytes3());
            Assert.Equal("0304050102", RotateBytes5());
            Assert.Equal("030405060102", RotateBytes6());
            Assert.Equal("03040506070102", RotateBytes7());
            Assert.Equal("030405060708090A0B0C0D0E0F1011121314151617180102", RotateBytes24());
            Assert.Equal($"0 020301 0 {Rotated24}", RotateFields());
            Assert.Equal(Rotated24, RotateWithPointer());
        }
    }

    // The GC must know the arguments of a call while the runtime looks up its target

    private abstract class Target
    {
        public string Name;

        public abstract bool CallVirtual(string first, object second, string third);

        [MethodImpl(NoInlining)]
        protected bool Check(string first, object second, string third)
        {
            // Overwrites the memory that the objects have been moved away from
            for (int i = 0; i < 60; i++)
            {
                byte[] array = new byte[4000];
                Array.Fill(array, (byte)0xEE);
                s_object = array;
            }
            GC.Collect(0);
            return (Name[0] == 't') && (first[0] == 'a') && (((string)second)[0] == 'b') && (third[0] == 'c');
        }
    }

    private interface ITarget
    {
        bool CallInterface(string first, object second, string third);
    }

    private sealed class Target<T> : Target, ITarget
    {
        public override bool CallVirtual(string first, object second, string third) => Check(first, second, third);
        public bool CallInterface(string first, object second, string third) => Check(first, second, third);
    }

    private struct Pair<T, U>
    {
    }

    private delegate bool OpenDelegate(Target target, string first, object second, string third);

    private static readonly OpenDelegate s_openDelegate = typeof(Target).GetMethod("CallVirtual").CreateDelegate<OpenDelegate>();

    [MethodImpl(NoInlining)]
    private static string NewString(char first, int i)
    {
        s_object = new byte[200];
        return first + i.ToString();
    }

    [MethodImpl(NoInlining)]
    private static object NewTarget(Type type, int i)
    {
        s_object = new byte[300];
        Target target = (Target)Activator.CreateInstance(type);
        target.Name = NewString('t', i);
        return target;
    }

    [MethodImpl(NoInlining)]
    private static bool CallVirtual(Type type, int i) =>
        ((Target)NewTarget(type, i)).CallVirtual(NewString('a', i), NewString('b', i), NewString('c', i));

    [MethodImpl(NoInlining)]
    private static bool CallInterface(Type type, int i) =>
        ((ITarget)NewTarget(type, i)).CallInterface(NewString('a', i), NewString('b', i), NewString('c', i));

    [MethodImpl(NoInlining)]
    private static bool CallOpenDelegate(Type type, int i) =>
        s_openDelegate((Target)NewTarget(type, i), NewString('a', i), NewString('b', i), NewString('c', i));

    [Fact]
    public static void ArgumentsDuringLookup()
    {
        for (int i = 0; i < 40; i++)
        {
            Assert.True(CallVirtual(typeof(Target<int>), i));
            Assert.True(CallInterface(typeof(Target<int>), i));
            Assert.True(CallOpenDelegate(typeof(Target<int>), i));
        }

        // A limit for each type, because this thread can hardly run while the other one collects all the time
        int limit = 0;
        bool stop = false;
        Thread collector = new Thread(() =>
        {
            int count = 0;
            while (!Volatile.Read(ref stop))
            {
                if (count < Volatile.Read(ref limit))
                {
                    GC.Collect(0, GCCollectionMode.Forced, blocking: true, compacting: true);
                    count++;
                }
                Thread.Yield();
            }
        });
        collector.Start();
        try
        {
            // Only the first call of a method looks up its target
            Type[] types = { typeof(byte), typeof(short), typeof(int), typeof(long), typeof(float), typeof(double), typeof(char) };
            int i = 0;
            foreach (Type first in types)
            {
                foreach (Type second in types)
                {
                    foreach (Type third in types)
                    {
                        Type type = typeof(Pair<,>).MakeGenericType(typeof(Pair<,>).MakeGenericType(first, second), third);
                        type = typeof(Target<>).MakeGenericType(type);
                        Volatile.Write(ref limit, (i + 1) * 10);
                        Assert.True((i++ % 3) switch
                        {
                            0 => CallVirtual(type, i),
                            1 => CallInterface(type, i),
                            _ => CallOpenDelegate(type, i),
                        });
                    }
                }
            }
        }
        finally
        {
            Volatile.Write(ref stop, true);
            collector.Join();
        }
    }

    // Vector<T> can be larger than its two fields

    private struct VectorAndInt<T>
    {
        public Vector<T> Vector;
        public int Int;
    }

    [MethodImpl(NoInlining)]
    private static void CopyThroughLocals<T>(ref T source, ref T destination)
    {
        T first = source;
        s_calls++;
        T second = first;
        s_calls++;
        destination = second;
    }

    [MethodImpl(NoInlining)]
    private static T CopyInCatch<T>(T value, T other)
    {
        T local = value;
        try
        {
            GetLength(null);
        }
        catch (NullReferenceException)
        {
            return local;
        }
        return other;
    }

    [MethodImpl(NoInlining)]
    private static int GetLength(string value) => value.Length;

    [MethodImpl(NoInlining)]
    private static T PassAndReturn<T>(int before, T value, long after) => value;

    [Fact]
    public static void VectorCopies()
    {
        double[] doubles = new double[Vector<double>.Count];
        for (int i = 0; i < doubles.Length; i++)
        {
            doubles[i] = i + 1.5;
        }
        Vector<double> vector = new Vector<double>(doubles);
        VectorAndInt<double> vectorAndInt = new VectorAndInt<double> { Vector = vector, Int = 42 };

        for (int i = 0; i < WarmUp; i++)
        {
            Vector<double> copy = default;
            CopyThroughLocals(ref vector, ref copy);
            Assert.Equal(vector, copy);
            Assert.Equal(vector, PassAndReturn(1, vector, 2));

            VectorAndInt<double> copyWithInt = default;
            CopyThroughLocals(ref vectorAndInt, ref copyWithInt);
            Assert.Equal((vector, 42), (copyWithInt.Vector, copyWithInt.Int));

            Vector<float> narrow = Vector.Narrow(vector, vector);
            for (int j = 0; j < doubles.Length; j++)
            {
                Assert.Equal((float)doubles[j], narrow[j]);
                Assert.Equal((float)doubles[j], narrow[j + doubles.Length]);
            }
        }
        for (int i = 0; i < 20; i++)
        {
            Assert.Equal(vector, CopyInCatch(vector, default));
        }
    }

    // The result of members that depend on the hardware does not change when a method is optimized

    [MethodImpl(NoInlining)]
    private static string GetHardwareSupport() =>
        $"{Vector.IsHardwareAccelerated} {Vector128.IsHardwareAccelerated} {X86Base.IsSupported} {ArmBase.IsSupported}";

    [MethodImpl(NoInlining)]
    private static double MaxNative(double x, double y) => double.MaxNative(x, y);

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static double MaxNativeNotOptimized(double x, double y) => double.MaxNative(x, y);

    [MethodImpl(NoInlining)]
    private static float MinNative(float x, float y) => float.MinNative(x, y);

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static float MinNativeNotOptimized(float x, float y) => float.MinNative(x, y);

    [MethodImpl(NoInlining)]
    private static int ConvertToInt32Native(double x) => double.ConvertToIntegerNative<int>(x);

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static int ConvertToInt32NativeNotOptimized(double x) => double.ConvertToIntegerNative<int>(x);

    [MethodImpl(NoInlining)]
    private static float Sum(Vector64<float> x) => Vector64.Sum(x);

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static float SumNotOptimized(Vector64<float> x) => Vector64.Sum(x);

    [MethodImpl(NoInlining)]
    private static float SumOfFour(float x) => Vector128.Sum(Vector128.Create(x));

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static float SumOfFourNotOptimized(float x) => Vector128.Sum(Vector128.Create(x));

    [Fact]
    public static void HardwareSupport()
    {
        Type[] types = { typeof(Vector), typeof(Vector128), typeof(X86Base), typeof(ArmBase) };
        string expected = string.Join(' ', Array.ConvertAll(types, type =>
            (type.GetProperty("IsHardwareAccelerated") ?? type.GetProperty("IsSupported")).GetValue(null)));
        long max = BitConverter.DoubleToInt64Bits(MaxNativeNotOptimized(0.0, -0.0));
        int min = BitConverter.SingleToInt32Bits(MinNativeNotOptimized(-0.0f, 0.0f));
        int converted = ConvertToInt32NativeNotOptimized(double.NaN);
        int sum = BitConverter.SingleToInt32Bits(SumNotOptimized(Vector64.Create(-0.0f)));
        int sumOfFour = BitConverter.SingleToInt32Bits(SumOfFourNotOptimized(-0.0f));
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(expected, GetHardwareSupport());
            Assert.Equal(max, BitConverter.DoubleToInt64Bits(MaxNative(0.0, -0.0)));
            Assert.Equal(min, BitConverter.SingleToInt32Bits(MinNative(-0.0f, 0.0f)));
            Assert.Equal(converted, ConvertToInt32Native(double.NaN));
            Assert.Equal(sum, BitConverter.SingleToInt32Bits(Sum(Vector64.Create(-0.0f))));
            Assert.Equal(sumOfFour, BitConverter.SingleToInt32Bits(SumOfFour(-0.0f)));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Null references. The JIT folds field offsets into the addresses of loads and stores.

    [StructLayout(LayoutKind.Sequential, Size = 4000)]
    private struct Padding { }

    private class Fields
    {
        public long Long;
        public int Int;
        public byte Byte;
        public double Double;
        public object Object;
        public string String;
        public ThreeInts ThreeInts;
        public (object, long, int) Tuple;
        public volatile int Volatile;
        public Padding Padding;
        public int Far;
    }

    [MethodImpl(NoInlining)] private static void ClearStruct(Fields f) => f.ThreeInts = default;
    [MethodImpl(NoInlining)] private static void ClearStructWithReference(Fields f) => f.Tuple = default;
    [MethodImpl(NoInlining)] private static void CopyStructFrom(Fields f) => new Fields().ThreeInts = f.ThreeInts;
    [MethodImpl(NoInlining)] private static void CopyStructTo(Fields f) => f.Tuple = (s_object, 1, 2);
    [MethodImpl(NoInlining)] private static void CallResultTo(Fields f) => f.ThreeInts = Compiled.GetThreeInts();
    [MethodImpl(NoInlining)] private static int LoadFar(Fields f) => f.Far;
    [MethodImpl(NoInlining)] private static void StoreFar(Fields f) => f.Far = 1;
    [MethodImpl(NoInlining)] private static int LoadVolatile(Fields f) => f.Volatile;
    [MethodImpl(NoInlining)] private static void StoreVolatile(Fields f) => f.Volatile = 1;
    [MethodImpl(NoInlining)] private static double LoadDouble(Fields f) => f.Double;
    [MethodImpl(NoInlining)] private static void StoreReference(Fields f) => f.Object = s_object;
    [MethodImpl(NoInlining)] private static void IncrementInt(Fields f) => Interlocked.Increment(ref f.Int);
    [MethodImpl(NoInlining)] private static void ExchangeByte(Fields f) => Interlocked.Exchange(ref f.Byte, 1);
    [MethodImpl(NoInlining)] private static void ExchangeReference(Fields f) => Interlocked.Exchange(ref f.String, "x");
    [MethodImpl(NoInlining)] private static void CompareExchangeLong(Fields f) => Interlocked.CompareExchange(ref f.Long, 1, 2);
    [MethodImpl(NoInlining)] private static int VirtualCall(object o) => o.GetHashCode();
    [MethodImpl(NoInlining)] private static int ArrayElement(int[] a) => a[1];
    [MethodImpl(NoInlining)] private static int LoadConstantAddress() => *(int*)0;
    [MethodImpl(NoInlining)] private static void StoreConstantAddress() => *(long*)8 = 1;

    [Fact]
    public static void NullReferences()
    {
        Action<Fields>[] actions =
        {
            ClearStruct, ClearStructWithReference, CopyStructFrom, CopyStructTo, CallResultTo, f => LoadFar(f), StoreFar,
            f => LoadVolatile(f), StoreVolatile, f => LoadDouble(f), StoreReference, IncrementInt, ExchangeByte,
            ExchangeReference, CompareExchangeLong,
        };
        Fields valid = new Fields();
        for (int i = 0; i < WarmUp; i++)
        {
            foreach (Action<Fields> action in actions)
            {
                action(valid);
            }
        }
        for (int i = 0; i < 3; i++)
        {
            foreach (Action<Fields> action in actions)
            {
                Assert.Throws<NullReferenceException>(() => action(null));
            }
            Assert.Throws<NullReferenceException>(() => { VirtualCall(null); });
            Assert.Throws<NullReferenceException>(() => { ArrayElement(null); });
            Assert.Throws<NullReferenceException>(() => { LoadConstantAddress(); });
            Assert.Throws<NullReferenceException>(() => { StoreConstantAddress(); });
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Remainder of floating-point numbers

    [MethodImpl(NoInlining)]
    private static string Remainders(float a, double b, int c, double[] results)
    {
        float f = (float)b;
        results[0] = a % f;
        results[1] = b % 2.5;
        results[2] = a % b;
        results[3] = b % a;
        results[4] = a % c;
        results[5] = 100f % a;
        results[6] = a % 0f;
        results[7] = -7.5f % 2f + a % 1f;
        return InterpreterOptimizerInlinee.Inlinee();
    }

    [Fact]
    public static void FloatingPointRemainders()
    {
        double[] results = new double[8];
        string Check(float a, double b, int c, params double[] expected)
        {
            string caller = Remainders(a, b, c, results);
            for (int i = 0; i < results.Length; i++)
            {
                // The bits, because of -0.0
                Assert.Equal(BitConverter.DoubleToInt64Bits(expected[i]), BitConverter.DoubleToInt64Bits(double.IsNaN(results[i]) ? double.NaN : results[i]));
            }
            return caller;
        }
        string Run()
        {
            Check(-7.5f, 2, 4, -1.5, 2, -1.5, 2, -3.5, 2.5, double.NaN, -2);
            Check(5.25f, -10.5, -3, 5.25, -0.5, 5.25, -0.0, 2.25, 0.25, double.NaN, -1.25);
            Check(-4, 2, 2, -0.0, 2, -0.0, 2, -0.0, 0, double.NaN, -1.5);
            Check(3, 0, 0, double.NaN, 0, double.NaN, 0, double.NaN, 1, double.NaN, -1.5);
            Check(1.5f, double.PositiveInfinity, 1, 1.5, double.NaN, 1.5, double.NaN, 0.5, 1, double.NaN, -1);
            return Check(float.NaN, double.NaN, 1, double.NaN, double.NaN, double.NaN, double.NaN, double.NaN, double.NaN, double.NaN, double.NaN);
        }

        for (int i = 0; i < WarmUp; i++)
        {
            Run();
        }
        if (HasOptimizer())
        {
            CheckOptimized(Run, "Remainders!");
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Fields of array elements: they share the address of the element

    private struct Item
    {
        public int A;
        public float B;
        public string C;
        public long D;
    }

    [MethodImpl(NoInlining)]
    private static string UseItems(Item[] items, Span<Item> span, int[] numbers, int[] others, int start, int count)
    {
        long sum = 0;
        for (int i = start; i < items.Length; i++)
        {
            items[i].A += numbers[i] * others[i];
            sum += items[i].A * items[i].D;
            if ((i & 1) == 0)
            {
                items[i].C = new string('x', i + 1);
                GC.Collect(0);
            }
            items[i].B = items[i].C.Length + 0.5f;
            sum += span[i + 1].A - span[i + 1].D;
            others[i] = numbers[i] + 1;
        }
        // The index doesn't change and is only valid if the loop runs
        for (int i = 0; i < count; i++)
        {
            items[start + count].D++;
            sum += items[start + count].D + items[start + count].C.Length;
        }
        return $"{sum} {items[^1].A} {items[^1].B} {items[^1].C}";
    }

    [Fact]
    public static void FieldsOfElements()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Item[] items = new Item[4];
            for (int k = 0; k < items.Length; k++)
            {
                items[k] = new Item { A = k, B = k, C = "c" + k, D = 10 * k };
            }
            Item[] copy = items.AsSpan().ToArray();
            int[] others = { 1, 2, 3, 4 };
            int[] numbers = { 5, 6, 7, 8 };
            Assert.Equal("1689 35 2.5 c3", UseItems(items, new Item[5], numbers, others, 0, 2));
            Assert.Equal("6 7 8 9", string.Join(' ', others));
            Assert.Equal("5 13 23 35 xxx 22", $"{items[0].A} {items[1].A} {items[2].A} {items[3].A} {items[2].C} {items[2].D}");

            Assert.Equal("0 3 3 c3", UseItems(copy, default, numbers, others, 4, 0));
            Assert.Equal("0 3 3 c3", UseItems(copy, default, numbers, others, int.MaxValue, 0));
            Assert.Throws<IndexOutOfRangeException>(() => { UseItems(copy, default, numbers, others, 4, 1); });
            Assert.Throws<IndexOutOfRangeException>(() => { UseItems(copy, new Item[4], numbers, others, 3, 0); });
            Assert.Throws<IndexOutOfRangeException>(() => { UseItems(copy, new Item[5], numbers, others, -1, 0); });
            Assert.Throws<NullReferenceException>(() => { UseItems(null, new Item[5], numbers, others, 0, 0); });
            Assert.Throws<NullReferenceException>(() => { UseItems(copy, new Item[5], numbers, null, 0, 0); });
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Methods that are too large for full optimization

    private static void LargeMethodStep(ref int a, ref int b, int value)
    {
        if ((a & 1) != 0)
        {
            a += b + value;
        }
        else
        {
            b = a ^ value;
            a >>= 1;
        }
    }

    // static string Large(int[] state, int count) {
    //     int a = state[0], b = state[1];
    //     for (int i = 0; i < count; i++) switch (i * 7 % cases) { case 0: LargeMethodStep(ref a, ref b, 0); break; ... }
    //     state[0] = a; state[1] = b;
    //     return InterpreterOptimizerInlinee.Inlinee(); }
    // with LargeMethodStep written out in each case.
    private static Func<int[], int, string> CreateLargeMethod(int cases)
    {
        AssemblyBuilder assembly = AssemblyBuilder.DefineDynamicAssembly(new AssemblyName("LargeMethod"), AssemblyBuilderAccess.Run);
        // The name of the type matches DOTNET_Interpreter in the project files
        TypeBuilder type = assembly.DefineDynamicModule("M").DefineType("InterpreterOptimizerLargeMethod", TypeAttributes.Public);
        ILGenerator il = type.DefineMethod("Large", MethodAttributes.Public | MethodAttributes.Static, typeof(string), new[] { typeof(int[]), typeof(int) }).GetILGenerator();
        LocalBuilder[] state = { il.DeclareLocal(typeof(int)), il.DeclareLocal(typeof(int)) };
        LocalBuilder i = il.DeclareLocal(typeof(int));
        Label start = il.DefineLabel();
        Label next = il.DefineLabel();
        Label end = il.DefineLabel();
        Label[] targets = new Label[cases];
        for (int k = 0; k < cases; k++)
        {
            targets[k] = il.DefineLabel();
        }

        for (int k = 0; k < 2; k++)
        {
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldc_I4, k);
            il.Emit(OpCodes.Ldelem_I4);
            il.Emit(OpCodes.Stloc, state[k]);
        }
        il.MarkLabel(start);
        il.Emit(OpCodes.Ldloc, i);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Bge, end);
        il.Emit(OpCodes.Ldloc, i);
        il.Emit(OpCodes.Ldc_I4_7);
        il.Emit(OpCodes.Mul);
        il.Emit(OpCodes.Ldc_I4, cases);
        il.Emit(OpCodes.Rem);
        il.Emit(OpCodes.Switch, targets);
        il.Emit(OpCodes.Br, next);
        for (int k = 0; k < cases; k++)
        {
            Label isEven = il.DefineLabel();
            il.MarkLabel(targets[k]);
            il.Emit(OpCodes.Ldloc, state[0]);
            il.Emit(OpCodes.Ldc_I4_1);
            il.Emit(OpCodes.And);
            il.Emit(OpCodes.Brfalse, isEven);
            il.Emit(OpCodes.Ldloc, state[0]);
            il.Emit(OpCodes.Ldloc, state[1]);
            il.Emit(OpCodes.Ldc_I4, k);
            il.Emit(OpCodes.Add);
            il.Emit(OpCodes.Add);
            il.Emit(OpCodes.Stloc, state[0]);
            il.Emit(OpCodes.Br, next);
            il.MarkLabel(isEven);
            il.Emit(OpCodes.Ldloc, state[0]);
            il.Emit(OpCodes.Ldc_I4, k);
            il.Emit(OpCodes.Xor);
            il.Emit(OpCodes.Stloc, state[1]);
            il.Emit(OpCodes.Ldloc, state[0]);
            il.Emit(OpCodes.Ldc_I4_1);
            il.Emit(OpCodes.Shr);
            il.Emit(OpCodes.Stloc, state[0]);
            il.Emit(OpCodes.Br, next);
        }
        il.MarkLabel(next);
        il.Emit(OpCodes.Ldloc, i);
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc, i);
        il.Emit(OpCodes.Br, start);
        il.MarkLabel(end);
        for (int k = 0; k < 2; k++)
        {
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldc_I4, k);
            il.Emit(OpCodes.Ldloc, state[k]);
            il.Emit(OpCodes.Stelem_I4);
        }
        il.Emit(OpCodes.Call, typeof(InterpreterOptimizerInlinee).GetMethod("Inlinee"));
        il.Emit(OpCodes.Ret);
        return type.CreateType().GetMethod("Large").CreateDelegate<Func<int[], int, string>>();
    }

    [Fact]
    public static void LargeMethods()
    {
        // The first one is over the limits for full optimization, the second one is too large for any
        foreach (int cases in new[] { 1500, 5000 })
        {
            Func<int[], int, string> large = CreateLargeMethod(cases);
            int[] state = { 1, 2 };
            int a = 1;
            int b = 2;
            string Run()
            {
                string caller = large(state, 100);
                for (int i = 0; i < 100; i++)
                {
                    LargeMethodStep(ref a, ref b, i * 7 % cases);
                }
                Assert.Equal(a, state[0]);
                Assert.Equal(b, state[1]);
                return caller;
            }

            for (int i = 0; i < WarmUp; i++)
            {
                Run();
            }
            if (HasOptimizer() && (cases == 1500))
            {
                CheckOptimized(Run, "Large!");
            }
        }
    }

    // ref start + baseOffset + (index * 8 + indexOffset) + offsets[0] + offsets[1] + ...
    // The many locals make the method too large for any optimization, so the constants are not folded.
    private delegate long ReadElement(ref long start, uint index);

    private static ReadElement CreateUnfoldedAddress(long baseOffset, long indexOffset, params long[] offsets)
    {
        AssemblyBuilder assembly = AssemblyBuilder.DefineDynamicAssembly(new AssemblyName("UnfoldedAddress"), AssemblyBuilderAccess.Run);
        // The name of the type matches DOTNET_Interpreter in the project files
        TypeBuilder type = assembly.DefineDynamicModule("M").DefineType("InterpreterOptimizerUnfoldedAddress", TypeAttributes.Public);
        ILGenerator il = type.DefineMethod("Read", MethodAttributes.Public | MethodAttributes.Static, typeof(long), new[] { typeof(long).MakeByRefType(), typeof(uint) }).GetILGenerator();
        for (int i = 0; i < 10001; i++)
        {
            il.DeclareLocal(typeof(int));
        }

        void AddOffset(long offset)
        {
            il.Emit(OpCodes.Ldc_I8, offset);
            il.Emit(OpCodes.Conv_I);
            il.Emit(OpCodes.Add);
        }

        il.Emit(OpCodes.Ldarg_0);
        AddOffset(baseOffset);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Conv_U8);
        il.Emit(OpCodes.Ldc_I4_3);
        il.Emit(OpCodes.Shl);
        il.Emit(OpCodes.Ldc_I8, indexOffset);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Conv_I);
        il.Emit(OpCodes.Add);
        foreach (long offset in offsets)
        {
            AddOffset(offset);
        }
        il.Emit(OpCodes.Ldind_I8);
        il.Emit(OpCodes.Ret);
        return type.CreateType().GetMethod("Read").CreateDelegate<ReadElement>();
    }

    [Fact]
    public static void UnfoldedAddresses()
    {
        long[] values = new long[32];
        for (int i = 0; i < values.Length; i++)
        {
            values[i] = i * 3 + 1000;
        }
        foreach (long[] offsets in new[] { new long[] { }, new long[] { 8, 16 }, new long[] { 8, 16, 0 }, new long[] { 8, 16, 24, 32 }, new long[] { 8, 16, 24, 32, -8, 0, 40 } })
        {
            long index = 3 + 8 / 8 + 16 / 8;
            foreach (long offset in offsets)
            {
                index += offset / 8;
            }
            ReadElement read = CreateUnfoldedAddress(8, 16, offsets);
            for (int i = 0; i < WarmUp; i++)
            {
                Assert.Equal(values[index], read(ref values[0], 3));
            }
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // The size of the frame has a limit, because it contains the locals of inlined methods that are never called

    [InlineArray(10_000)]
    private struct LargeStruct
    {
        public byte First;
    }

    [MethodImpl(NoInlining)]
    private static int ReadLargeStruct(ref LargeStruct s) => s.First;

    [MethodImpl(AggressiveInlining)]
    private static int UseLargeStruct(int value)
    {
        LargeStruct s = default;
        s.First = (byte)value;
        return ReadLargeStruct(ref s);
    }

    [MethodImpl(NoInlining)]
    private static int CountRecursively(int count) => (count > 0) ? 1 + CountRecursively(count - 1) : (count == 0) ? 0 : UseLargeStruct(count);

    [Fact]
    public static void RecursionWithLargeStructs()
    {
        if (!HasOptimizer())
        {
            return; // the JIT has no such limit
        }
        for (int i = 0; i < 20; i++)
        {
            Assert.Equal(2000, CountRecursively(2000));
        }
        Thread.Sleep(100); // for a compilation in the background
        Assert.Equal(2000, CountRecursively(2000));
    }

    [StructLayout(LayoutKind.Explicit, Size = 60_000_000)]
    private struct HugeStruct
    {
        [FieldOffset(0)]
        public long Value;
    }

    [MethodImpl(NoInlining)]
    private static long ReadHugeStruct(ref HugeStruct s) => s.Value;

    [MethodImpl(AggressiveInlining)]
    private static long UseHugeStructs(long value)
    {
        Unsafe.SkipInit(out HugeStruct a);
        Unsafe.SkipInit(out HugeStruct b);
        Unsafe.SkipInit(out HugeStruct c);
        Unsafe.SkipInit(out HugeStruct d);
        Unsafe.SkipInit(out HugeStruct e);
        a.Value = b.Value = c.Value = d.Value = e.Value = value;
        return ReadHugeStruct(ref a) + ReadHugeStruct(ref b) + ReadHugeStruct(ref c) + ReadHugeStruct(ref d) + ReadHugeStruct(ref e);
    }

    // The second call would overflow the stack, but it never happens. A frame that contains the locals of that method
    // would be too large as well, so this method must stay as it is.
    [MethodImpl(NoInlining)]
    private static long NeverUseHugeStructs(long value) => (value >= 0) ? value * 3 : UseHugeStructs(value);

    [Fact]
    public static void HugeFrames()
    {
        if (!HasOptimizer())
        {
            return; // the JIT has no such limit
        }
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(i * 3L, NeverUseHugeStructs(i));
        }
        Thread.Sleep(100); // for a compilation in the background
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(i * 3L, NeverUseHugeStructs(i));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Memory order of volatile accesses

    private class Message
    {
        public int Data;
        public volatile int Ready;
    }

    [MethodImpl(NoInlining)]
    private static void Send(Message message, int value)
    {
        message.Data = value;
        message.Ready = value;
    }

    [MethodImpl(NoInlining)]
    private static bool IsStale(Message message)
    {
        int ready = message.Ready;
        return message.Data < ready;
    }

    [Fact]
    public static void VolatileAccesses()
    {
        const int Count = 200_000;
        Message message = new Message();
        bool stale = false;
        Thread reader = new Thread(() =>
        {
            while (message.Ready != Count)
            {
                stale |= IsStale(message);
            }
        });
        reader.Start();
        for (int i = 1; i <= Count; i++)
        {
            Send(message, i);
        }
        reader.Join();
        Assert.False(stale);
    }

    // ------------------------------------------------------------------------------------------------------------
    // Conversions and integer operations. Compiled code provides the expected results.

    [MethodImpl(NoInlining)]
    private static int SumOfCasts(double d) =>
        unchecked((sbyte)d * 16777213 + (byte)d * 65521 + (short)d * 251 + (ushort)d);

    [MethodImpl(NoInlining)]
    private static int SumOfCasts(float f) =>
        unchecked((sbyte)f * 16777213 + (byte)f * 65521 + (short)f * 251 + (ushort)f);

    [MethodImpl(NoInlining)]
    private static long SumOfWideCasts(double d) =>
        unchecked((int)d * 31L + (uint)d * 17L + (long)d * 13L + (long)(ulong)d);

    // The optimizer finds out that the operands are constants after it has expanded the conversions
    [MethodImpl(NoInlining)]
    private static long CastsOfConstants(int count)
    {
        float f = 300.7f;
        double d = -200.5;
        long sum = 0;
        for (int i = 0; i < count; i++)
        {
            sum += unchecked((sbyte)f + (byte)f + (short)f + (ushort)f + (sbyte)d + (byte)d + (short)d + (ushort)d);
        }
        return sum + (long)(f + d);
    }

    [Fact]
    public static void FloatingPointConversions()
    {
        double[] values =
        {
            0, -0.0, 1.5, -1.5, 127.9, 128.1, -128.9, 255.5, 256, 300.7, -200.5, 32767.9, 32768.5, -32769, 65535.9, 65536,
            1e10, -1e10, 4e9, 1e19, 1e30, -1e30, double.NaN, double.PositiveInfinity, double.NegativeInfinity,
        };
        for (int i = 0; i < WarmUp; i++)
        {
            double d = values[i % values.Length];
            Assert.Equal(Compiled.SumOfCasts(d), SumOfCasts(d));
            Assert.Equal(Compiled.SumOfCasts((float)d), SumOfCasts((float)d));
            Assert.Equal(Compiled.SumOfWideCasts(d), SumOfWideCasts(d));
            Assert.Equal(Compiled.SumOfAllCasts(300.7f, -200.5) * 3 + 100, CastsOfConstants(3));
        }
    }

    [MethodImpl(NoInlining)] private static double Max(double x, double y) => Math.Max(x, y);
    [MethodImpl(NoInlining)] private static double Min(double x, double y) => Math.Min(x, y);
    [MethodImpl(NoInlining)] private static float Max(float x, float y) => Math.Max(x, y);
    [MethodImpl(NoInlining)] private static float Min(float x, float y) => Math.Min(x, y);

    private static void CheckMinAndMax(double x, double y, double min, double max)
    {
        if (double.IsNaN(x) || double.IsNaN(y))
        {
            Assert.True(double.IsNaN(min) && double.IsNaN(max));
            return;
        }
        // Negative zero is less than zero
        bool less = (x < y) || (x == y && double.IsNegative(x));
        Assert.Equal(BitConverter.DoubleToInt64Bits(less ? x : y), BitConverter.DoubleToInt64Bits(min));
        Assert.Equal(BitConverter.DoubleToInt64Bits(less ? y : x), BitConverter.DoubleToInt64Bits(max));
    }

    [Fact]
    public static void MinAndMax()
    {
        double[] values = { 0.0, -0.0, 1.5, -1.5, double.NaN, double.PositiveInfinity, double.NegativeInfinity, double.Epsilon, 1e300 };
        for (int i = 0; i < 4 * WarmUp; i++)
        {
            double x = values[i % values.Length], y = values[i / values.Length % values.Length];
            CheckMinAndMax(x, y, Min(x, y), Max(x, y));
            CheckMinAndMax((float)x, (float)y, Min((float)x, (float)y), Max((float)x, (float)y));
        }
    }

    [MethodImpl(NoInlining)] private static int PopCount(ulong x) => BitOperations.PopCount(x) * 1000 + BitOperations.PopCount((uint)x);
    [MethodImpl(NoInlining)] private static int LeadingZeros(ulong x) => BitOperations.LeadingZeroCount(x) * 1000 + BitOperations.LeadingZeroCount((uint)x);
    [MethodImpl(NoInlining)] private static int TrailingZeros(ulong x) => BitOperations.TrailingZeroCount(x) * 1000 + BitOperations.TrailingZeroCount((uint)x);

    [Fact]
    public static void BitOperationIntrinsics()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            ulong x = i == 0 ? 0 : (i % 3 == 0 ? 1UL << (i & 63) : (ulong)i * 0x9E3779B97F4A7C15);
            int ones = 0, onesLow = 0, leading = 64, leadingLow = 32, trailing = 64, trailingLow = 32;
            for (int bit = 0; bit < 64; bit++)
            {
                if ((x >> bit & 1) == 0)
                {
                    continue;
                }
                ones++;
                leading = 63 - bit;
                trailing = Math.Min(trailing, bit);
                if (bit < 32)
                {
                    onesLow++;
                    leadingLow = 31 - bit;
                    trailingLow = Math.Min(trailingLow, bit);
                }
            }
            Assert.Equal(ones * 1000 + onesLow, PopCount(x));
            Assert.Equal(leading * 1000 + leadingLow, LeadingZeros(x));
            Assert.Equal(trailing * 1000 + trailingLow, TrailingZeros(x));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Values of 64 bits where most opcodes read 32: array indexes, and the switches that the JIT makes of comparisons

    [MethodImpl(NoInlining)]
    private static int LoadAt(int[] array, long index) => array[index];

    [MethodImpl(NoInlining)]
    private static void StoreAt(string[] array, long index, string value) => array[index] = value;

    [MethodImpl(NoInlining)]
    private static int LoadAtBoth(int[] array, nint index) => array[index] * 10 + array[index ^ 1];

    [MethodImpl(NoInlining)]
    private static int LoadAtConstant(int[] array) => array[0x1_0000_0001];

    [MethodImpl(NoInlining)]
    private static bool IsOneOf(ulong value)
    {
        if (value == 1 || value == 3 || value == 4 || value == 7 || value == 9)
        {
            return true;
        }
        return false;
    }

    [MethodImpl(NoInlining)]
    private static int CountOneOf(long[] values)
    {
        int count = 0;
        foreach (long value in values)
        {
            if (value == 12 || value == 14 || value == 15 || value == 18)
            {
                continue;
            }
            count++;
        }
        return count;
    }

    [Fact]
    public static void IndexesAndSwitchesOf64Bits()
    {
        const long High = 0x1_0000_0000;
        int[] array = { 5, 7, 11 };
        string[] strings = { "a", "b" };
        long[] values = { 12, 13, 14, High + 12, 15, 18, 19, High + 18, -High + 14 };
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(7, LoadAt(array, 1));
            Assert.Equal(75, LoadAtBoth(array, 1));
            StoreAt(strings, 1, "c");
            Assert.Equal("c", strings[1]);
            Assert.True(IsOneOf(7));
            Assert.False(IsOneOf(8));
            Assert.Equal(5, CountOneOf(values));
        }

        foreach (long index in new[] { 3, -1, High, High + 1, 7 * High + 2, -High, long.MinValue, long.MinValue + 1, long.MaxValue })
        {
            Assert.Throws<IndexOutOfRangeException>(() => { LoadAt(array, index); });
            Assert.Throws<IndexOutOfRangeException>(() => { LoadAtBoth(array, (nint)index); });
            Assert.Throws<IndexOutOfRangeException>(() => { StoreAt(strings, index, "d"); });
        }
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Throws<IndexOutOfRangeException>(() => { LoadAtConstant(array); });
        }
        Assert.Equal("a c", string.Join(" ", strings));

        foreach (ulong value in new ulong[] { 1, 3, 4, 7, 9 })
        {
            Assert.True(IsOneOf(value));
            Assert.False(IsOneOf(value + (ulong)High));
            Assert.False(IsOneOf(value + (1ul << 63)));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Control flow

    [MethodImpl(NoInlining)]
    private static void Throw(int x)
    {
        s_calls++;
        if (x == 1)
        {
            throw new DivideByZeroException();
        }
        if (x == 2)
        {
            throw new OverflowException();
        }
    }

    [MethodImpl(NoInlining)]
    private static int NestedCatches(int x)
    {
        int result = 0;
        try
        {
            Throw(x);
            try
            {
                Throw(x + 1);
            }
            catch (DivideByZeroException)
            {
                result += 1;
            }
        }
        catch (OverflowException)
        {
            result += 10;
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int DeadStructBetweenTries(int x)
    {
        try
        {
            Throw(0);
        }
        catch (Exception)
        {
        }
        (int, long) unused = default;
        try
        {
            Throw(0);
        }
        catch (Exception)
        {
        }
        return x + unused.Item1;
    }

    [MethodImpl(NoInlining)]
    private static int CatchInLoop(int count)
    {
        int result = 0;
        for (int i = 0; i < count; i++)
        {
            try
            {
                try
                {
                    Throw(i % 3);
                    result += 1;
                }
                catch (DivideByZeroException)
                {
                    result += 100;
                }
                finally
                {
                    result += 10000;
                }
            }
            catch (OverflowException)
            {
                result += 1000000;
            }
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int SwitchWithDominantCase(int[] values)
    {
        int result = 0;
        foreach (int value in values)
        {
            switch (value)
            {
                case 0: result += 1; break;
                case 1: result += 10; break;
                case 2: result += 100; break;
                case 3: result += 1000; break;
                case 4: result += 10000; break;
                case 5: result -= 1; break;
                default: result += 100000; break;
            }
        }
        return result;
    }

    // The cases of these switches have no effect, but the optimizer finds out only after it has expanded them. The operand
    // still has to be evaluated.

    private static int s_evaluated;

    [MethodImpl(NoInlining)]
    private static int Evaluate(int x)
    {
        s_evaluated++;
        return x;
    }

    [MethodImpl(NoInlining)]
    private static int SwitchWithUnusedCases(int x)
    {
        int unused;
        switch (Evaluate(x))
        {
            case 0: unused = 5; break;
            case 1: unused = 7; break;
            case 2: unused = 9; break;
            default: unused = 11; break;
        }
        int zero = 0;
        for (int i = 0; i < x; i++)
        {
            zero = 0 * i;
        }
        return unused * zero;
    }

    [MethodImpl(NoInlining)]
    private static int BranchWithUnusedCases(int x)
    {
        int unused = (Evaluate(x) == 1) ? 5 : 7;
        int zero = 0;
        for (int i = 0; i < x; i++)
        {
            zero = 0 * i;
        }
        return unused * zero;
    }

    [MethodImpl(NoInlining)]
    private static int DivisionWithUnusedCases(int x, int y)
    {
        int unused;
        switch (x / y)
        {
            case 0: unused = 5; break;
            case 1: unused = 7; break;
            case 2: unused = 9; break;
            default: unused = 11; break;
        }
        int zero = 0;
        for (int i = 0; i < x; i++)
        {
            zero = 0 * i;
        }
        return unused * zero;
    }

    [Fact]
    public static void UnusedCases()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            s_evaluated = 0;
            Assert.Equal(0, SwitchWithUnusedCases(i % 4));
            Assert.Equal(0, BranchWithUnusedCases(i % 4));
            Assert.Equal(2, s_evaluated);
            Assert.Equal(0, DivisionWithUnusedCases(i % 4, 1));
            Assert.Throws<DivideByZeroException>(() => DivisionWithUnusedCases(3, 0));
        }
    }

    [Fact]
    public static void ControlFlow()
    {
        int[] values = new int[300];
        for (int i = 0; i < values.Length; i++)
        {
            values[i] = i % 10 == 0 ? i / 10 % 7 : 3;
        }
        int expected = 270 * 1000 + 5 * 1 + 5 * 10 + 4 * 100 + 4 * 1000 + 4 * 10000 - 4 + 4 * 100000;
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(1, NestedCatches(0));
            Assert.Equal(10, NestedCatches(2));
            Assert.Equal(10, NestedCatches(1 + s_array[0]));
            Assert.Throws<DivideByZeroException>(() => { NestedCatches(1); });
            Assert.Equal(5, DeadStructBetweenTries(5));
            Assert.Equal(3 * (1 + 100 + 30000 + 1000000), CatchInLoop(9));
            Assert.Equal(expected, SwitchWithDominantCase(values));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // An abort of the thread is raised again where a catch returns to, and must not reach the handlers of the code
    // that follows

    private static volatile bool s_canAbort;
    private static string s_trace;

    [MethodImpl(NoInlining)]
    private static void WaitForAbort(bool wait)
    {
        s_canAbort = wait;
        while (wait)
        {
            s_int++;
        }
    }

    [MethodImpl(NoInlining)]
    private static void AbortInLoop(bool wait)
    {
        int count = 0;
        try
        {
            while (true)
            {
                try
                {
                    WaitForAbort(wait);
                    if (!wait)
                    {
                        break;
                    }
                }
                catch (ThreadAbortException)
                {
                    s_trace += "inner ";
                    if (++count == 3)
                    {
                        break;
                    }
                }
            }
        }
        catch (ThreadAbortException)
        {
            s_trace += "outer ";
        }
    }

    [MethodImpl(NoInlining)]
    private static void AbortBeforeKeepAlive(bool wait, object o)
    {
        try
        {
            try
            {
                WaitForAbort(wait);
                s_int = 0;
            }
            catch (ThreadAbortException)
            {
                s_trace += "inner ";
            }
            GC.KeepAlive(o); // generates no code
        }
        catch (ThreadAbortException)
        {
            s_trace += "outer ";
        }
    }

    private static string TraceOfAbort(Action action)
    {
        s_trace = "";
        s_canAbort = false;
        using var source = new CancellationTokenSource();
        Thread thread = new Thread(() =>
        {
            while (!s_canAbort)
            {
                Thread.Sleep(1);
            }
            source.Cancel();
        });
        thread.Start();
#pragma warning disable SYSLIB0046 // the only way to abort a thread
        Assert.Throws<OperationCanceledException>(() => ControlledExecution.Run(action, source.Token));
#pragma warning restore SYSLIB0046
        thread.Join();
        return s_trace;
    }

    [Fact]
    public static void ThreadAborts()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            AbortInLoop(false);
            AbortBeforeKeepAlive(false, null);
        }
        Thread.Sleep(200); // the methods are being optimized

        Assert.Equal("inner outer ", TraceOfAbort(() => AbortInLoop(true)));
        Assert.Equal("inner outer ", TraceOfAbort(() => AbortBeforeKeepAlive(true, "x")));
    }

    // ------------------------------------------------------------------------------------------------------------
    // Delegates, which the JIT can allocate in the frame

    [MethodImpl(NoInlining)]
    private static int LocalClosures(int count)
    {
        int sum = 0;
        for (int i = 0; i < count; i++)
        {
            int captured = i;
            Func<int, int> add = x => x + captured;
            sum += add(i);
        }
        return sum;
    }

    [MethodImpl(NoInlining)]
    private static int EscapingClosure(int value)
    {
        Func<int, int> add = x => x + value;
        GC.Collect(0);
        return add(1) + Compiled.Call(add, 2);
    }

    [Fact]
    public static void Delegates()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(90, LocalClosures(10));
            Assert.Equal(2 * i + 3, EscapingClosure(i));
        }
    }

    private delegate EightLongs StructTarget(ref int calls, EightLongs value, object text);

    [MethodImpl(NoInlining)]
    private static int CallTargets(Func<int, string, int> targets, int number, string text) => targets(number, text);

    [MethodImpl(NoInlining)]
    private static long CallTargets(StructTarget targets, ref int calls, EightLongs value, object text) => targets(ref calls, value, text).A;

    // The loop over the targets is an IL stub
    [Fact]
    public static void MulticastDelegates()
    {
        var called = new List<int>();
        Func<int, string, int> targets = null;
        StructTarget structTargets = null;
        for (int j = 0; j < 5; j++)
        {
            int target = j;
            targets += (number, text) =>
            {
                called.Add(target + text.Length);
                if (number == target)
                {
                    GC.Collect(0);
                }
                return number >= 0 || target != 2 ? number * 10 + target : throw new InvalidOperationException();
            };
            structTargets += (ref int calls, EightLongs value, object text) =>
            {
                calls += ((string)text).Length;
                value.A += target;
                return value;
            };
        }
        for (int i = 0; i < WarmUp; i++)
        {
            called.Clear();
            Assert.Equal(i * 10 + 4, CallTargets(targets, i, new string('a', i % 3)));
            Assert.Equal(new[] { i % 3, i % 3 + 1, i % 3 + 2, i % 3 + 3, i % 3 + 4 }, called.ToArray());

            called.Clear();
            Assert.Throws<InvalidOperationException>(() => CallTargets(targets, -1, ""));
            Assert.Equal(new[] { 0, 1, 2 }, called.ToArray());

            int calls = i;
            Assert.Equal(i + 4, CallTargets(structTargets, ref calls, new EightLongs { A = i }, "ab"));
            Assert.Equal(i + 10, calls);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Virtual calls on boxed structs

    private interface IBoxed
    {
        int Next();
        int Add(int number, long other);
        string Describe(object prefix);
        EightLongs Large(EightLongs value);
        T Same<T>(T value, out Type type);
        string Default() => "default " + Next();
    }

    private struct Boxed : IBoxed
    {
        private object _name;
        private int _count;

        public Boxed(string name) => _name = name;

        // The object can move while its method runs
        public int Next()
        {
            if (++_count % 16 == 0)
            {
                GC.Collect();
            }
            return _name.ToString().Length + _count;
        }

        public int Add(int number, long other) => _count += number + (int)other;
        public string Describe(object prefix) => $"{prefix}{_name}{_count}";
        public EightLongs Large(EightLongs value) => new EightLongs { A = value.A + _count, H = value.H };
        public T Same<T>(T value, out Type type)
        {
            type = typeof(T);
            _count++;
            return value;
        }
        public override string ToString() => "Boxed " + _count;
        public override int GetHashCode() => _count;
        public override bool Equals(object other) => other is Boxed boxed && boxed._count == _count;
    }

    // Needs the exact type if T is a class
    private struct Boxed<T> : IBoxed
    {
        private int _count;
        private T _value;

        public Boxed(T value) => _value = value;

        public int Next()
        {
            if (++_count % 16 == 0)
            {
                GC.Collect();
            }
            return typeof(T).Name.Length + _count;
        }

        public int Add(int number, long other) => _count += number + (int)other + typeof(T).Name.Length;
        public string Describe(object prefix) => $"{prefix}{typeof(T).Name}{_count}";
        public EightLongs Large(EightLongs value) => new EightLongs { A = value.A + _count, H = value.H + typeof(T).Name.Length };
        public TArg Same<TArg>(TArg value, out Type type)
        {
            type = typeof(Dictionary<T, TArg>);
            _count++;
            return value;
        }
        public override string ToString() => typeof(T[]).Name + _count;
        public override int GetHashCode() => _count + typeof(T).Name.Length;
        public override bool Equals(object other) => other is Boxed<T> boxed && boxed._count == _count;
    }

    [MethodImpl(NoInlining)]
    private static string CallBoxed(IBoxed boxed, int number)
    {
        EightLongs large = boxed.Large(new EightLongs { A = number, H = 7 });
        string result = $"{boxed.Next()} {boxed.Add(number, 2)} {boxed.Describe("-")} {large.A} {large.H} ";
        result += $"{boxed.Same("s", out Type type1)} {type1} {boxed.Same(number, out Type type2)} {type2} {boxed.Default()} ";
        object other = boxed;
        return result + $"{other} {other.GetHashCode()} {other.Equals(boxed)} {other.Equals("")}";
    }

    [MethodImpl(NoInlining)]
    private static int Enumerate<T>(IEnumerator<T> values)
    {
        int count = 0;
        while (values.MoveNext())
        {
            count += values.Current.ToString().Length;
        }
        values.Dispose();
        return count;
    }

    [Fact]
    public static void VirtualCallsOnBoxedStructs()
    {
        var words = new List<string> { "a", "bc" };
        var numbers = new List<int> { 1, 23, 456 };
        for (int i = 0; i < WarmUp; i++)
        {
            string boxed = CallBoxed(new Boxed("name"), i);
            int c = i + 3;
            Assert.Equal($"5 {c} -name{c} {i} 7 s System.String {i} System.Int32 default {c + 7} Boxed {c + 3} {c + 3} True False", boxed);

            string withClass = CallBoxed(new Boxed<string>("x"), i);
            c = i + 9;
            Assert.Equal($"7 {c} -String{c} {i} 13 s {typeof(Dictionary<string, string>)} {i} {typeof(Dictionary<string, int>)} default {c + 9} String[]{c + 3} {c + 9} True False", withClass);

            string withStruct = CallBoxed(new Boxed<int>(1), i);
            c = i + 8;
            Assert.Equal($"6 {c} -Int32{c} {i} 12 s {typeof(Dictionary<int, string>)} {i} {typeof(Dictionary<int, int>)} default {c + 8} Int32[]{c + 3} {c + 8} True False", withStruct);

            // The enumerators are structs, and their methods can be compiled code
            Assert.Equal(3, Enumerate(((IEnumerable<string>)words).GetEnumerator()));
            Assert.Equal(6, Enumerate(((IEnumerable<int>)numbers).GetEnumerator()));
        }

        // The struct in the object changes
        IBoxed counter = new Boxed("");
        IBoxed genericCounter = new Boxed<object>(null);
        for (int i = 1; i <= WarmUp; i++)
        {
            Assert.Equal(i, counter.Next());
            Assert.Equal(i + "Object".Length, genericCounter.Next());
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Array elements of all kinds

    private struct OneFloat
    {
        public float X;
    }

    private struct OneReference
    {
        public string X;
    }

    private sealed class Source
    {
        public float F;
        public int[] Array;
    }

    [MethodImpl(NoInlining)]
    private static long CopyElement<T>(T[] array, int from, long to) where T : IEquatable<T>
    {
        ref T element = ref array[to];
        element = array[from];
        array[from] = default;
        T copy = array[to];
        return copy.Equals(element) && (array.Length > to) ? array.Length : -1;
    }

    [MethodImpl(NoInlining)]
    private static string CopyElements(int[,] table, OneFloat[] floats, OneReference[] references, object[] objects, int i)
    {
        table[i, i + 1] = table[i + 1, i] + 1;
        floats[i].X = floats[i + 1].X * 2;
        references[i] = references[i + 1];
        references[i + 1].X += "!";
        objects[i] = references[i].X;
        return $"{table[i, i + 1]} {floats[i].X} {references[i].X} {references[i + 1].X} {objects[i]}";
    }

    // The index is checked before the value is computed, except for primitive types
    [MethodImpl(NoInlining)]
    private static void StoreField(OneFloat[] array, int i, Source source) => array[i].X = source.F;

    [MethodImpl(NoInlining)]
    private static void StoreLength(OneFloat[] array, int i, Source source) => array[i].X = source.Array.Length;

    [MethodImpl(NoInlining)]
    private static void StoreIndirect(OneFloat[] array, int i, float* source) => array[i].X = *source;

    [MethodImpl(NoInlining)]
    private static void StoreObject(object[] array, int i, object value) => array[i] = value;

    [Fact]
    public static void ArrayElements()
    {
        Source noArray = new Source();
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(3, CopyElement(new sbyte[] { -1, 2, 3 }, 0, 2));
            Assert.Equal(3, CopyElement(new ushort[] { 65535, 2, 3 }, 0, 2));
            Assert.Equal(3, CopyElement(new int[] { -1, 2, 3 }, 0, 2));
            Assert.Equal(3, CopyElement(new long[] { -1, 2, 3 }, 0, 2));
            Assert.Equal(3, CopyElement(new double[] { -1, 2, 3 }, 0, 2));
            Assert.Equal(3, CopyElement(new string[] { "a", "b", "c" }, 0, 2));
            Assert.Equal(3, CopyElement(new Guid[] { new Guid(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11), default, default }, 0, 2));
            Assert.Throws<IndexOutOfRangeException>(() => { CopyElement(new int[3], 0, 3); });
            Assert.Throws<IndexOutOfRangeException>(() => { CopyElement(new int[3], -1, 1); });
            Assert.Throws<IndexOutOfRangeException>(() => { CopyElement(new Guid[3], 0, 1L << 32); });
            Assert.Throws<NullReferenceException>(() => { CopyElement((long[])null, 0, 1); });

            OneFloat[] floats = { default, new OneFloat { X = 1.25f } };
            OneReference[] references = { default, new OneReference { X = "r" } };
            object[] objects = new string[2];
            Assert.Equal("6 2.5 r r! r", CopyElements(new int[,] { { 1, 2 }, { 5, 6 } }, floats, references, objects, 0));
            Assert.Throws<ArrayTypeMismatchException>(() => { StoreObject(objects, 0, i); });
            Assert.Throws<IndexOutOfRangeException>(() => { StoreObject(objects, 2, i); });

            Assert.Throws<IndexOutOfRangeException>(() => { StoreField(floats, 2, null); });
            Assert.Throws<IndexOutOfRangeException>(() => { StoreLength(floats, 2, noArray); });
            Assert.Throws<IndexOutOfRangeException>(() => { StoreIndirect(floats, 2, null); });
            Assert.Throws<NullReferenceException>(() => { StoreField(floats, 1, null); });
            Assert.Throws<NullReferenceException>(() => { StoreLength(floats, 1, noArray); });
            Assert.Throws<NullReferenceException>(() => { StoreIndirect(floats, 1, null); });
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Native methods without marshalling. A GC does not have to wait for them, whether the bytecode of the caller is
    // optimized or not, and also if they are called through a pointer. Their stubs are compiled, not interpreted.

    [MethodImpl(NoInlining)]
    private static void SleepNative(uint milliseconds)
    {
        if (OperatingSystem.IsWindows())
        {
            Native.SleepWindows(milliseconds);
        }
        else
        {
            Native.SleepUnix(milliseconds * 1000);
        }
    }

    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static void SleepNativeNotOptimized(uint milliseconds)
    {
        if (OperatingSystem.IsWindows())
        {
            Native.SleepWindows(milliseconds);
        }
        else
        {
            Native.SleepUnix(milliseconds * 1000);
        }
    }

    [MethodImpl(NoInlining)]
    private static void SleepNativePointer(uint milliseconds)
    {
        if (OperatingSystem.IsWindows())
        {
            delegate*<uint, void> sleep = &Native.SleepWindows;
            sleep(milliseconds);
        }
        else
        {
            delegate*<uint, int> sleep = &Native.SleepUnix;
            sleep(milliseconds * 1000);
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public static void NativeMethods(bool usePointer)
    {
        for (int i = 0; i < WarmUp; i++)
        {
            SleepNative(0);
            SleepNativePointer(0);
        }
        Thread.Sleep(200); // the methods are being optimized

        bool finishedBeforeNative = false;
        for (int i = 0; (i < 10) && !finishedBeforeNative; i++) // the thread may be late on a busy machine
        {
            int state = 0;
            Thread thread = new Thread(() =>
            {
                SleepNativeNotOptimized(0);
                Volatile.Write(ref state, 1);
                if (usePointer)
                {
                    SleepNativePointer(500);
                }
                else
                {
                    SleepNative(500);
                }
                Volatile.Write(ref state, 2);
            });
            thread.Start();
            while (Volatile.Read(ref state) == 0)
            {
                Thread.Sleep(1);
            }
            Thread.Sleep(50);
            GC.Collect();
            finishedBeforeNative = Volatile.Read(ref state) == 1;
            thread.Join();
        }
        Assert.True(finishedBeforeNative, "A GC had to wait for a native method");
    }

    // Each instantiation becomes hot on its own
    [MethodImpl(NoInlining)]
    private static int BecomesHot<T>() => sizeof(T);

    [MethodImpl(NoInlining)]
    private static void CallsWithSystemError<T>()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Marshal.SetLastSystemError(i + 1);
            BecomesHot<T>();
            Assert.Equal(i + 1, Marshal.GetLastSystemError());
        }
    }

    [Fact]
    public static void LastSystemError()
    {
        CallsWithSystemError<byte>();
        CallsWithSystemError<short>();
        CallsWithSystemError<int>();
        CallsWithSystemError<long>();
        CallsWithSystemError<Guid>();
    }

    // ------------------------------------------------------------------------------------------------------------
    // Stack traces: IL offsets are needed to find source lines

    [MethodImpl(NoInlining)]
    private static int ThrowInMiddle(int x)
    {
        s_int = x;
        Throw(0);
        if (x == 1)
        {
            throw new InvalidOperationException();
        }
        s_int += 2;
        Throw(x - 1);
        return s_int;
    }

    [Fact]
    public static void StackTraces()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(2, ThrowInMiddle(0));
        }
        int first = GetILOffset(Assert.Throws<InvalidOperationException>(() => { ThrowInMiddle(1); }));
        int second = GetILOffset(Assert.Throws<DivideByZeroException>(() => { ThrowInMiddle(2); }));
        Assert.True(first > 0);
        Assert.True(second > first);
    }

    private static int GetILOffset(Exception e, string method = nameof(ThrowInMiddle))
    {
        foreach (StackFrame frame in new StackTrace(e).GetFrames())
        {
            if (frame.GetMethod()?.Name == method)
            {
                return frame.GetILOffset();
            }
        }
        return -1;
    }

    // ------------------------------------------------------------------------------------------------------------
    // Garbage collection

    private struct WithReferences
    {
        public int[] Array;
        public int Value;
        public string String;
    }

    [MethodImpl(NoInlining)]
    private static WithReferences Create(int i)
    {
        object garbage = new byte[100];
        if (i % 16 == 0)
        {
            GC.Collect(0);
        }
        GC.KeepAlive(garbage);
        return new WithReferences { Array = new[] { i }, Value = i, String = i.ToString() };
    }

    [MethodImpl(NoInlining)]
    private static long References(int count)
    {
        WithReferences[] all = new WithReferences[8];
        long sum = 0;
        for (int i = 0; i < count; i++)
        {
            all[i & 7] = Create(i);
            WithReferences copy = all[i * 3 & 7];
            ref WithReferences inPlace = ref all[i * 5 & 7];
            Span<int> span = new int[16];
            Create(i);
            span = span.Slice(i & 7);
            span[0] = i;
            if (copy.String != null)
            {
                sum += copy.Array[0] + copy.Value + copy.String.Length + span[0];
            }
            Create(i);
            inPlace.Value++;
        }
        return sum;
    }

    [Fact]
    public static void GarbageCollection()
    {
        long expected = References(400);
        for (int i = 0; i < 5; i++)
        {
            Assert.Equal(expected, References(400));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Replacing the bytecode while methods run

    [MethodImpl(NoInlining)]
    private static int Recursive(int n) => n < 2 ? n : Recursive(n - 1) + Recursive(n - 2);

    [MethodImpl(NoInlining)]
    private static T Generic<T>(T value, int count)
    {
        T[] values = new T[count];
        for (int i = 0; i < count; i++)
        {
            values[i] = value;
        }
        return values[count - 1];
    }

    [Fact]
    public static void ManyThreads()
    {
        RunOnThreads(8, id =>
        {
            for (int i = 0; i < 50; i++)
            {
                Assert.Equal(144, Recursive(12));
                Assert.Equal(id, Generic(id, 10));
                Assert.Equal("s" + id, Generic("s" + id, 10));
                Assert.Equal((id, "t"), Generic((id, "t"), 10));
            }
        });
    }

    // Class constructors that need each other, on several threads. To avoid a deadlock, two threads can then compile the
    // same method at the same time.
    private static class First<T>
    {
        public static readonly int Value;

        [MethodImpl(NoInlining)]
        static First() => Value = 1 + Count() + Second<T>.Count();

        [MethodImpl(NoInlining)]
        public static int Count() => Second<T>.Value > 0 ? 10 : 20;
    }

    private static class Second<T>
    {
        public static readonly int Value;

        [MethodImpl(NoInlining)]
        static Second() => Value = 1 + Count() + First<T>.Count();

        [MethodImpl(NoInlining)]
        public static int Count() => First<T>.Value > 0 ? 10 : 20;
    }

    [MethodImpl(NoInlining)]
    private static void UseClassConstructors<T>(int level, bool swap)
    {
        if (level > 0)
        {
            UseClassConstructors<(T, byte)>(level - 1, !swap);
            UseClassConstructors<(T, short)>(level - 1, swap);
        }
        int value = swap ? First<T>.Value + Second<T>.Value : Second<T>.Value + First<T>.Value;
        Assert.InRange(value, 22, 82);
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(20, First<T>.Count() + Second<T>.Count());
        }
    }

    [Fact]
    public static void ClassConstructors()
    {
        RunOnThreads(8, id => UseClassConstructors<int>(4, id % 2 == 0));
    }

    private static int s_synchronizedCalls;
    private int _synchronizedCalls;

    [MethodImpl(MethodImplOptions.Synchronized | NoInlining)]
    private static int SynchronizedStatic(int divisor)
    {
        int result = ++s_synchronizedCalls;
        return result + 1 / divisor;
    }

    [MethodImpl(MethodImplOptions.Synchronized | NoInlining)]
    private int SynchronizedInstance(int divisor)
    {
        int result = ++_synchronizedCalls;
        return result + 1 / divisor;
    }

    [Fact]
    public static void SynchronizedMethods()
    {
        const int Threads = 4;
        const int Calls = 1000;
        InterpreterOptimizer instance = new();
        s_synchronizedCalls = 0;
        RunOnThreads(Threads, id =>
        {
            for (int i = 0; i < Calls; i++)
            {
                // An exception has to release the lock as well
                int divisor = (i % 100 == 99) ? 0 : 2;
                try
                {
                    Assert.True(SynchronizedStatic(divisor) > 0);
                    Assert.True(instance.SynchronizedInstance(divisor) > 0);
                }
                catch (DivideByZeroException)
                {
                    Assert.Throws<DivideByZeroException>(() => { instance.SynchronizedInstance(divisor); });
                }
            }
        });
        Assert.Equal(Threads * Calls, s_synchronizedCalls);
        Assert.Equal(Threads * Calls, instance._synchronizedCalls);
    }

    private static void RunOnThreads(int count, Action<int> action)
    {
        Thread[] threads = new Thread[count];
        Exception failure = null;
        using Barrier start = new(count);
        for (int t = 0; t < count; t++)
        {
            int id = t;
            threads[t] = new Thread(() =>
            {
                start.SignalAndWait();
                try
                {
                    action(id);
                }
                catch (Exception e)
                {
                    failure = e;
                }
            });
            threads[t].Start();
        }
        foreach (Thread thread in threads)
        {
            thread.Join();
        }
        Assert.Null(failure);
    }

    [MethodImpl(NoInlining)]
    private static WeakReference RunCollectible(int id)
    {
        AssemblyBuilder assembly = AssemblyBuilder.DefineDynamicAssembly(new AssemblyName("Collectible" + id), AssemblyBuilderAccess.RunAndCollect);
        // The name of the type matches DOTNET_Interpreter in the project files
        TypeBuilder type = assembly.DefineDynamicModule("M").DefineType("InterpreterOptimizerCollectible", TypeAttributes.Public);
        ILGenerator il = type.DefineMethod("Sum", MethodAttributes.Public | MethodAttributes.Static, typeof(int), new[] { typeof(int) }).GetILGenerator();
        Label loop = il.DefineLabel();
        il.DeclareLocal(typeof(int));
        il.MarkLabel(loop);
        il.Emit(OpCodes.Ldloc_0);
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Add);
        il.Emit(OpCodes.Stloc_0);
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldc_I4_1);
        il.Emit(OpCodes.Sub);
        il.Emit(OpCodes.Starg_S, (byte)0);
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Brtrue, loop);
        il.Emit(OpCodes.Ldloc_0);
        il.Emit(OpCodes.Ret);
        Type created = type.CreateType();
        Func<int, int> sum = created.GetMethod("Sum").CreateDelegate<Func<int, int>>();
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(55, sum(10));
        }
        return new WeakReference(created);
    }

    [Fact]
    public static void CollectibleAssemblies()
    {
        for (int id = 0; id < 5; id++)
        {
            WeakReference type = RunCollectible(id);
            for (int i = 0; type.IsAlive && (i < 100); i++)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
                Thread.Sleep(i / 10);
            }
            Assert.False(type.IsAlive);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Exceptions from a call that is the last instruction of a try region, or directly in front of one

    [StructLayout(LayoutKind.Explicit)]
    private struct InvalidLayout
    {
        [FieldOffset(0)] public object Reference;
        [FieldOffset(0)] public int Number;
    }

    // Can't be compiled: throws a TypeLoadException when it is called
    [MethodImpl(NoInlining)]
    private static void UseInvalidLayout()
    {
        InvalidLayout value = default;
        s_int = value.Number;
    }

    // Keeps a try region that would be removed if nothing in it could throw
    [MethodImpl(NoInlining)]
    private static void Count() => s_calls++;

    // Each of these methods has only one call in its outer try region, so that the call is the last instruction of the
    // region or directly in front of the inner one.

    [MethodImpl(NoInlining)]
    private static int InvokeAtEndOfTry(Action action)
    {
        int result = 3;
        try
        {
            action();
        }
        catch (NullReferenceException)
        {
            result = 1;
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int CallAtEndOfTry()
    {
        int result = 3;
        try
        {
            UseInvalidLayout();
        }
        catch (TypeLoadException)
        {
            result = 1;
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int InvokeBeforeTry(Action action)
    {
        int result = 3;
        try
        {
            action();
            try
            {
                Count();
            }
            catch (NullReferenceException)
            {
                result = 2;
            }
        }
        catch (NullReferenceException)
        {
            result = 1;
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int CallBeforeTry()
    {
        int result = 3;
        try
        {
            UseInvalidLayout();
            try
            {
                Count();
            }
            catch (TypeLoadException)
            {
                result = 2;
            }
        }
        catch (TypeLoadException)
        {
            result = 1;
        }
        return result;
    }

    // The second exception is thrown by the first instruction of a try region
    [MethodImpl(NoInlining)]
    private static int ThrowAtStartOfTryAfterCall(int[] array)
    {
        int result = 0;
        try
        {
            UseInvalidLayout();
        }
        catch (TypeLoadException)
        {
            result = 1;
        }
        try
        {
            s_int = array.Length;
        }
        catch (NullReferenceException)
        {
            result += 2;
        }
        return result;
    }

    [Fact]
    public static void ExceptionsOfCallsNextToTryRegions()
    {
        Action count = Count;
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(3, InvokeAtEndOfTry(count));
            Assert.Equal(1, InvokeAtEndOfTry(null));
            Assert.Equal(1, CallAtEndOfTry());
            Assert.Equal(3, InvokeBeforeTry(count));
            Assert.Equal(1, InvokeBeforeTry(null));
            Assert.Equal(1, CallBeforeTry());
            Assert.Equal(1, ThrowAtStartOfTryAfterCall(s_array));
            Assert.Equal(3, ThrowAtStartOfTryAfterCall(null));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Handlers that end with a call that doesn't return. An exception from the call replaces the first one.

    [MethodImpl(NoInlining)]
    private static void ThrowFirst() => throw new InvalidOperationException();

    // Not NoInlining: the JIT finds out that the method doesn't return when it tries to inline it
    private static void ThrowSecond() => throw new ApplicationException();

    // Ends the process if a handler catches its own exception
    [MethodImpl(NoInlining)]
    private static void CountHandler()
    {
        if (++s_calls > 10)
        {
            Environment.FailFast("The handler runs again and again");
        }
    }

    [MethodImpl(NoInlining)]
    private static void ThrowAtEndOfFinally()
    {
        try
        {
            ThrowFirst();
        }
        finally
        {
            CountHandler();
            ThrowSecond();
        }
    }

    [MethodImpl(NoInlining)]
    private static void ThrowAtEndOfFinallyBeforeTry()
    {
        try
        {
            ThrowFirst();
        }
        finally
        {
            CountHandler();
            ThrowSecond();
        }
        try
        {
            CountHandler();
        }
        finally
        {
            CountHandler();
        }
    }

    [MethodImpl(NoInlining)]
    private static void ThrowAtEndOfNestedFinally()
    {
        try
        {
            try
            {
                ThrowFirst();
            }
            finally
            {
                CountHandler();
                ThrowSecond();
            }
        }
        finally
        {
            CountHandler();
        }
    }

    [MethodImpl(NoInlining)]
    private static void ThrowAtEndOfCatch()
    {
        try
        {
            ThrowFirst();
        }
        catch (Exception)
        {
            CountHandler();
            ThrowSecond();
        }
    }

    private struct ThrowingDispose : IDisposable
    {
        public void Dispose()
        {
            CountHandler();
            ThrowSecond();
        }
    }

    [MethodImpl(NoInlining)]
    private static void ThrowInDispose()
    {
        using (new ThrowingDispose())
        {
            ThrowFirst();
        }
    }

    [Fact]
    public static void HandlersThatEndWithThrowingCall()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Check(ThrowAtEndOfFinally, 1);
            Check(ThrowAtEndOfFinallyBeforeTry, 1);
            Check(ThrowAtEndOfNestedFinally, 2);
            Check(ThrowAtEndOfCatch, 1);
            Check(ThrowInDispose, 1);
        }

        static void Check(Action action, int handlers)
        {
            s_calls = 0;
            Assert.Throws<ApplicationException>(action);
            Assert.Equal(handlers, s_calls);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // A filter runs in a frame of its own, but uses the locals of the method.

    private struct FilterFields
    {
        public int A;
        public short B;
        public string C;
        public long D;
    }

    [MethodImpl(NoInlining)]
    private static void ThrowNumber(int number) => throw new ArgumentOutOfRangeException("p" + number);

    private static int NumberOf(Exception e) => int.Parse(((ArgumentException)e).ParamName.AsSpan(1));

    [MethodImpl(NoInlining)]
    private static bool AreEqual(int left, int right) => left == right;

    [MethodImpl(NoInlining)]
    private static bool Increment(ref int value) => ++value > 0;

    [MethodImpl(NoInlining)]
    private static bool ThrowInFilter() => throw new InvalidOperationException();

    [MethodImpl(NoInlining)]
    private static FilterFields GetFilterFields(int value) =>
        new FilterFields { A = value, B = (short)-value, C = "c" + value, D = value * 2L };

    [MethodImpl(NoInlining)]
    private static bool HasFields(FilterFields fields, in FilterFields same) =>
        (fields.A == same.A) && (fields.B == same.B) && (fields.C == same.C) && (fields.D == same.D);

    [MethodImpl(NoInlining)]
    private static object AllocateAndCollect(object result)
    {
        GC.Collect(0);
        for (int i = 0; i < 10; i++)
        {
            new string('x', i + 1);
        }
        return result;
    }

    [MethodImpl(NoInlining)]
    private static object AllocateTracked(WeakReference reference)
    {
        object obj = new object();
        reference.Target = obj;
        return obj;
    }

    [MethodImpl(NoInlining)]
    private static bool IsAliveAfterCollect(WeakReference reference)
    {
        GC.Collect(0);
        return reference.IsAlive;
    }

    [MethodImpl(NoInlining)]
    private static bool KeepAlive(object obj, bool result)
    {
        GC.KeepAlive(obj);
        return result;
    }

    [MethodImpl(NoInlining)]
    private static int FilterSelects(int number)
    {
        try
        {
            ThrowNumber(number);
        }
        catch (ArgumentException e) when (NumberOf(e) == 1)
        {
            return 10;
        }
        catch (ArgumentException e) when (NumberOf(e) > 2)
        {
            return 20;
        }
        catch
        {
            return 30;
        }
        return 0;
    }

    [MethodImpl(NoInlining)]
    private static string FilterLocals(int number, sbyte s, ushort u, long l, float f, double d)
    {
        int exposed = number;
        int sum = number * 2;
        short small = (short)(number - 9);
        try
        {
            sum++;
            ThrowNumber(number);
        }
        catch (ArgumentException e) when (AreEqual(sum += NumberOf(e), number * 3 + 1) && Increment(ref exposed) && (s == -3) &&
                                          (u == 65000) && (l == 1L << 40) && (f == 2.5f) && (d == 1.5) && (small++ == number - 9))
        {
            return $"{sum} {exposed} {small}";
        }
        catch when (AreEqual(exposed, number + 1))
        {
            return $"second {sum} {exposed} {small}";
        }
        return "wrong";
    }

    [MethodImpl(NoInlining)]
    private static string FilterStructs(int number)
    {
        FilterFields first = GetFilterFields(number);
        FilterFields second = default;
        try
        {
            ThrowNumber(number);
        }
        catch when ((second = GetFilterFields(number + 1)).C == "c" + (number + 1) && HasFields(first, first) && !HasFields(first, second) &&
                    (first = second).D == number * 2 + 2)
        {
            return $"{first.A} {first.B} {first.C} {second.D}";
        }
        return "wrong";
    }

    private struct SmallFilterFields
    {
        public short A;
        public byte B;
        public int C;
    }

    [MethodImpl(NoInlining)]
    private static SmallFilterFields GetSmallFilterFields(int value) =>
        new SmallFilterFields { A = (short)-value, B = (byte)-value, C = value * 3 };

    // The fields of the struct are separate locals.
    [MethodImpl(NoInlining)]
    private static string FilterStructFields(int number)
    {
        SmallFilterFields fields = default;
        try
        {
            ThrowNumber(number);
        }
        catch when ((fields = GetSmallFilterFields(number)).C == number * 3 && fields.A == -number)
        {
            return $"{fields.A} {fields.B} {fields.C}";
        }
        return "wrong";
    }

    [MethodImpl(NoInlining)]
    private static int FilterThrows(int number)
    {
        int stored = 0;
        try
        {
            ThrowNumber(number);
        }
        catch when ((stored = number) == number && ThrowInFilter())
        {
            return -1;
        }
        catch (ArgumentException)
        {
            return stored; // the store before the exception is visible
        }
        return -2;
    }

    [MethodImpl(NoInlining)]
    private static string FilterReferences(bool condition)
    {
        string local = "local" + condition;
        try
        {
            ThrowNumber(1);
        }
        catch (Exception e) when (string.Concat(new string('a', 3), condition ? AllocateAndCollect("b") : AllocateAndCollect("c"),
                                                AllocateAndCollect(local)) == (condition ? "aaab" : "aaac") + local)
        {
            return local + NumberOf(e);
        }
        return "wrong";
    }

    [MethodImpl(NoInlining)]
    private static bool FilterTemporary(bool condition)
    {
        WeakReference reference = new WeakReference(null);
        try
        {
            ThrowNumber(1);
        }
        catch when (KeepAlive(condition ? AllocateTracked(reference) : null, IsAliveAfterCollect(reference)))
        {
            return true;
        }
        catch
        {
        }
        return false;
    }

    [MethodImpl(NoInlining)]
    private static string FilterAfterCalls(int depth)
    {
        // The frames of the calls are still there while the filters run. Their finally clauses run after them.
        string local = "d" + depth;
        try
        {
            try
            {
                if (depth == 0)
                {
                    ThrowNumber(3);
                }
                return FilterAfterCalls(depth - 1);
            }
            finally
            {
                s_calls += (local == "d" + depth) ? 1 : 1000;
            }
        }
        catch (Exception e) when (NumberOf(e) == depth)
        {
            return local;
        }
    }

    // Methods with a try region can't be inlined into a filter, even if the call is in a method that is.
    [MethodImpl(AggressiveInlining)]
    private static int StoreInFinally(int value)
    {
        try
        {
            s_calls += value;
        }
        finally
        {
            s_calls += value * 10;
        }
        return value;
    }

    [MethodImpl(AggressiveInlining)]
    private static int CallStoreInFinally(int value) => StoreInFinally(value) + 1;

    [MethodImpl(AggressiveInlining)]
    private static int CallTwice(int value) => CallStoreInFinally(value) + CallStoreInFinally(value * 100);

    private static readonly object s_filterLock = new object();

    [MethodImpl(AggressiveInlining)]
    private static int LengthWithLock(string value)
    {
        lock (s_filterLock)
        {
            return value.Length;
        }
    }

    [MethodImpl(AggressiveInlining)]
    private static int CallLengthWithLock(string value) => LengthWithLock(value) + 1;

    [MethodImpl(AggressiveInlining)]
    private static int InlinedFilter(int number)
    {
        try
        {
            ThrowNumber(number);
        }
        catch when (CallTwice(number) == number * 101 + 2)
        {
            return number;
        }
        return -1;
    }

    [MethodImpl(NoInlining)]
    private static int FilterInlinesCalls(int number, string value)
    {
        try
        {
            ThrowNumber(number);
        }
        catch when (CallTwice(number) == 0 || CallLengthWithLock(value) != 4)
        {
            return -1;
        }
        catch when (CallLengthWithLock(value) == 4)
        {
            return InlinedFilter(number + 1);
        }
        return -2;
    }

    private static class FilterGeneric<T>
    {
        [MethodImpl(NoInlining)]
        private static string NameOf<U>() => typeof(U).Name;

        [MethodImpl(NoInlining)]
        public static string Test<U>()
        {
            try
            {
                ThrowNumber(1);
            }
            catch when (NameOf<U[]>() == "String[]" && NameOf<T>() == "Object")
            {
                return NameOf<T>() + NameOf<U>();
            }
            catch (Exception e) when (e is T)
            {
                return "is " + NameOf<T>();
            }
            return "";
        }
    }

    [Fact]
    public static void ExceptionFilters()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(10, FilterSelects(1));
            Assert.Equal(30, FilterSelects(2));
            Assert.Equal(20, FilterSelects(3));
            Assert.Equal("22 8 -1", FilterLocals(7, -3, 65000, 1L << 40, 2.5f, 1.5));
            Assert.Equal("second 22 8 -2", FilterLocals(7, 3, 65000, 1L << 40, 2.5f, 1.5));
            Assert.Equal("6 -6 c6 12", FilterStructs(5));
            Assert.Equal("-9 247 27", FilterStructFields(9));
            Assert.Equal(4, FilterThrows(4));
            Assert.Equal("localTrue1", FilterReferences(true));
            Assert.Equal("localFalse1", FilterReferences(false));
            Assert.True(FilterTemporary(true));
            s_calls = 0;
            Assert.Equal("d3", FilterAfterCalls(6));
            Assert.Equal(7, s_calls);
            s_calls = 0;
            Assert.Equal(3, FilterInlinesCalls(2, "abc"));
            Assert.Equal((2 + 3) * 101 * 11, s_calls);
            Assert.False(Monitor.IsEntered(s_filterLock));
            Assert.Equal("ObjectString", FilterGeneric<object>.Test<string>());
            Assert.Equal("is ArgumentException", FilterGeneric<ArgumentException>.Test<object>());
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Optimized methods have larger frames, because they contain the locals of inlined methods. Recursion still has
    // to get deep.

    private sealed class Nested
    {
        public Nested Inner;
        public string Name = "x";
        public List<int> Values = new List<int> { 1, 2 };
    }

    [MethodImpl(NoInlining)]
    private static void WriteNested(Nested nested, StringBuilder text)
    {
        if (nested == null)
        {
            return;
        }
        foreach (int value in nested.Values)
        {
            text.Append(value);
            text.Append(',');
        }
        var pair = new KeyValuePair<string, Nested>(nested.Name, nested);
        if (pair.Value != null)
        {
            text.Append(pair.Key);
        }
        WriteNested(nested.Inner, text);
        text.Append('}');
    }

    private static Func<int, int> s_countDown;

    [MethodImpl(NoInlining)]
    private static int CountDown(int count) => count == 0 ? 0 : s_countDown(count - 1) + 1;

    private static Nested CreateNested(int depth)
    {
        Nested nested = null;
        for (int i = 0; i < depth; i++)
        {
            nested = new Nested { Inner = nested };
        }
        return nested;
    }

    [Fact]
    public static void DeepRecursion()
    {
        const int Depth = 5000;
        Exception exception = null;
        var thread = new Thread(() =>
        {
            try
            {
                s_countDown = CountDown;
                Nested shallow = CreateNested(3);
                for (int i = 0; i < WarmUp; i++)
                {
                    var text = new StringBuilder();
                    WriteNested(shallow, text);
                    Assert.Equal("1,2,x1,2,x1,2,x}}}", text.ToString());
                    Assert.Equal(3, CountDown(3));
                }

                Nested deep = CreateNested(Depth);
                for (int i = 0; i < 10; i++)
                {
                    Thread.Sleep(20); // the methods are being optimized
                    var text = new StringBuilder();
                    WriteNested(deep, text);
                    Assert.Equal(Depth * 6, text.Length);
                    Assert.Equal(Depth, CountDown(Depth));
                }
            }
            catch (Exception e)
            {
                exception = e;
            }
        }, 16 * 1024 * 1024);
        thread.Start();
        thread.Join();
        Assert.Null(exception);
    }

    private struct EightLongs
    {
        public long A, B, C, D, E, F, G, H;
    }

    private static Func<int, int> s_untilInsufficientDelegate;

    [MethodImpl(NoInlining)]
    private static int UntilInsufficient(int depth)
    {
        return RuntimeHelpers.TryEnsureSufficientExecutionStack() ? UntilInsufficient(depth + 1) : depth;
    }

    [MethodImpl(NoInlining)]
    private static long UntilInsufficient(int depth, EightLongs value)
    {
        EightLongs copy = value;
        copy.A++;
        return RuntimeHelpers.TryEnsureSufficientExecutionStack() ? UntilInsufficient(depth + 1, copy) : value.A;
    }

    [MethodImpl(NoInlining)]
    private static int UntilInsufficientDelegate(int depth)
    {
        return RuntimeHelpers.TryEnsureSufficientExecutionStack() ? s_untilInsufficientDelegate(depth + 1) : depth;
    }

    // Array.Exists is compiled code that calls the lambda
    [MethodImpl(NoInlining)]
    private static int UntilInsufficientExists(int depth)
    {
        int deepest = depth;
        if (RuntimeHelpers.TryEnsureSufficientExecutionStack())
        {
            Array.Exists(new[] { depth + 1 }, next => (deepest = UntilInsufficientExists(next)) > 0);
        }
        return deepest;
    }

    // Optimization would make a copy of the finally block for the normal path
    [MethodImpl(NoInlining | MethodImplOptions.NoOptimization)]
    private static int UntilInsufficientFinally(int depth)
    {
        bool sufficient = false;
        try
        {
            sufficient = RuntimeHelpers.TryEnsureSufficientExecutionStack();
        }
        finally
        {
            Touch();
        }
        return sufficient ? UntilInsufficientFinally(depth + 1) : depth;
    }

    [MethodImpl(NoInlining)]
    private static void Touch()
    {
    }

    [MethodImpl(NoInlining)]
    private static int UntilInsufficientThrows(int depth)
    {
        RuntimeHelpers.EnsureSufficientExecutionStack();
        return UntilInsufficientThrows(depth + 1) + 1;
    }

    private static void RepeatDeepRecursion()
    {
        for (int round = 0; round < 10; round++)
        {
            long depth = (round % 5) switch
            {
                0 => UntilInsufficient(0),
                1 => UntilInsufficient(0, default),
                2 => s_untilInsufficientDelegate(0),
                3 => UntilInsufficientExists(0),
                _ => UntilInsufficientFinally(0)
            };
            Assert.True(depth > 10);
            Assert.True(RuntimeHelpers.TryEnsureSufficientExecutionStack());
        }
    }

    private static void RepeatDeepRecursionWithException()
    {
        for (int round = 0; round < 3; round++)
        {
            Assert.Throws<InsufficientExecutionStackException>(() => UntilInsufficientThrows(0));
            Assert.True(RuntimeHelpers.TryEnsureSufficientExecutionStack());
        }
    }

    private static void RunOnThread(Action action, int maxStackSize)
    {
        Exception exception = null;
        var thread = new Thread(() =>
        {
            try
            {
                action();
            }
            catch (Exception e)
            {
                exception = e;
            }
        }, maxStackSize);
        thread.Start();
        thread.Join();
        Assert.Null(exception);
    }

    // The stack that a deep recursion has used is available again after it has returned
    [Fact]
    public static void RepeatedDeepRecursion()
    {
        s_untilInsufficientDelegate = UntilInsufficientDelegate;
        RunOnThread(RepeatDeepRecursion, 512 * 1024);
        // Unwinding many frames is slow in a Checked runtime
        RunOnThread(RepeatDeepRecursionWithException, 256 * 1024);
        Task.Run(RepeatDeepRecursion).GetAwaiter().GetResult();
    }

    [DllImport("msvcrt", EntryPoint = "qsort", CallingConvention = CallingConvention.Cdecl)]
    private static extern unsafe void SortWindows(int* values, nuint count, nuint size, delegate* unmanaged[Cdecl]<int*, int*, int> compare);

    [DllImport("libc", EntryPoint = "qsort", CallingConvention = CallingConvention.Cdecl)]
    private static extern unsafe void SortUnix(int* values, nuint count, nuint size, delegate* unmanaged[Cdecl]<int*, int*, int> compare);

    private unsafe delegate void SortFunction(int* values, nuint count, nuint size, delegate* unmanaged[Cdecl]<int*, int*, int> compare);

    private static SortFunction s_sort;

    [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
    private static unsafe int CompareInts(int* x, int* y) => x->CompareTo(*y);

    [MethodImpl(NoInlining)]
    private static unsafe int SortAtEachDepth(int depth)
    {
        int* values = stackalloc int[] { 3, 1, 2 };
        s_sort(values, 3, sizeof(int), &CompareInts);
        int sorted = values[0] == 1 && values[1] == 2 && values[2] == 3 ? 1 : 0;
        return depth == 0 ? sorted : SortAtEachDepth(depth - 1) + sorted;
    }

    // A delegate for a native function, called at every depth of a recursion
    [Fact]
    public static unsafe void NativeDelegateInDeepRecursion()
    {
        int* values = stackalloc int[] { 2, 1 };
        if (OperatingSystem.IsWindows())
        {
            SortWindows(values, 2, sizeof(int), &CompareInts);
            s_sort = SortWindows;
        }
        else
        {
            SortUnix(values, 2, sizeof(int), &CompareInts);
            s_sort = SortUnix;
        }
        Assert.Equal(1, values[0]);
        Assert.Equal(3001, SortAtEachDepth(3000));
    }

    // ------------------------------------------------------------------------------------------------------------
    // Locals that are not in use at the same time share slots of the frame

    private struct RefAndLong
    {
        public object O;
        public long L;
        public string S;
    }

    private static RefAndLong MakeRefAndLong(object o, long l) => new RefAndLong { O = o, L = l, S = l.ToString() };

    private static long SumAndCollect(RefAndLong value, int i)
    {
        RefAndLong copy = value;
        copy.L += i;
        if (i % 50 == 0)
        {
            GC.Collect();
        }
        return copy.L + copy.S.Length + ((int[])copy.O)[0];
    }

    private static int MiddleOf(ReadOnlySpan<int> values)
    {
        ref readonly int middle = ref values[values.Length / 2];
        return middle;
    }

    // Many locals of different kinds, most of them of inlined methods, one after the other
    [MethodImpl(NoInlining)]
    private static long LocalsOneAfterTheOther(int i, int[] array)
    {
        long result = 0;
        result += SumAndCollect(MakeRefAndLong(new[] { i }, i), i);
        string text = "a" + i;
        result += text.Length;
        double half = i / 2.0;
        result += (long)half;
        result += MiddleOf(array.AsSpan(1));
        result += SumAndCollect(MakeRefAndLong(new[] { i + 1 }, i + 1), i);
        for (int j = 0; j < 3; j++)
        {
            // Live from one iteration to the next: only `result`
            object boxed = j + i;
            RefAndLong inLoop = MakeRefAndLong(new[] { j }, j);
            result += (int)boxed + SumAndCollect(inLoop, i);
        }
        long last = MiddleOf(array.AsSpan(2));
        object lastBoxed = last;
        return result + (long)lastBoxed;
    }

    // `kept` and `sum` are live into the handlers, so nothing may be stored to their slots in the try regions
    [MethodImpl(NoInlining)]
    private static string LocalsAndHandlers(int i, int[] array)
    {
        string kept = "k" + i;
        long sum = i;
        try
        {
            RefAndLong first = MakeRefAndLong(array, i);
            sum += SumAndCollect(first, i);
            try
            {
                string other = "o" + sum;
                sum += other.Length;
                sum += array[i % (array.Length + 1)]; // throws for some
                object boxed = sum;
                sum = (long)boxed + 1;
            }
            finally
            {
                string inFinally = kept + sum;
                sum += inFinally.Length;
            }
            RefAndLong second = MakeRefAndLong(array, i + 1);
            sum += SumAndCollect(second, i);
        }
        catch (IndexOutOfRangeException e) when (IsShorter(kept, 1000 + (int)sum % 7))
        {
            string message = e.GetType().Name + kept;
            sum += message.Length;
        }
        return kept + sum;
    }

    private static bool IsShorter(string s, int length)
    {
        string copy = s + "x";
        return copy.Length < length;
    }

    private sealed class NestedNode
    {
        public NestedNode Inner;
        public int Value;
        public string Name = "n";
        public List<int> Items = new List<int>();
    }

    // Tier 0 needs little stack for this because the methods that are called have returned at the time of the recursion.
    // Once they are inlined, their locals must not take part in the frame for good.
    private static void WriteNodes(NestedNode node, StringBuilder text)
    {
        if (node == null)
        {
            return;
        }
        text.Append(node.Value).Append(',');
        foreach (int item in node.Items)
        {
            text.Append(item);
            text.Append(';');
        }
        KeyValuePair<string, NestedNode> pair = new KeyValuePair<string, NestedNode>(node.Name, node);
        if (pair.Value != null)
        {
            text.Append(pair.Key);
        }
        WriteNodes(node.Inner, text);
        text.Append('}');
    }

    [Fact]
    public static void LocalsShareSlots()
    {
        int[] array = { 1, 2, 3, 4, 5, 6 };
        for (int i = 0; i < WarmUp; i++)
        {
            int digits = i.ToString().Length;
            int digitsNext = (i + 1).ToString().Length;
            // Two values with their array and their text, the text and half of the number, two elements, and the loop
            long expected = (3 * i + digits) + (1 + digits) + (i / 2) + 4 + (3 * i + 2 + digitsNext) + (6 * i + 12) + 5;
            Assert.Equal(expected, LocalsOneAfterTheOther(i, array));

            long sum = 3 * i + digits + 1;
            sum += 1 + sum.ToString().Length;
            bool throws = i % 7 == 6;
            sum += throws ? 0 : array[i % 7] + 1;
            sum += 1 + digits + sum.ToString().Length;
            sum += throws ? nameof(IndexOutOfRangeException).Length + 1 + digits : 2 * i + 1 + digitsNext + 1;
            Assert.Equal("k" + i + sum, LocalsAndHandlers(i, array));
        }

        NestedNode node = null;
        for (int i = 0; i < 2000; i++)
        {
            node = new NestedNode { Value = i, Inner = node };
            node.Items.Add(i);
        }
        string nested = null;
        for (int i = 0; i < 5; i++)
        {
            StringBuilder text = new StringBuilder();
            WriteNodes(node, text);
            nested ??= text.ToString();
            Assert.Equal(nested, text.ToString());
        }
        Assert.StartsWith("1999,1999;n1998,1998;n", nested);
        Assert.EndsWith("0,0;n" + new string('}', 2000), nested);
    }

    // ------------------------------------------------------------------------------------------------------------
    // The source and the target of a copy become one local if they never hold different values that are still needed

    private struct Point3
    {
        public float X, Y, Z;
        public Point3(float x, float y, float z) { X = x; Y = y; Z = z; }
    }

    private struct ByteAndObject
    {
        public byte B;
        public object O;
        public int I;
    }

    // Both values are needed after the copy, so `a` and `b` can't become one local.
    [MethodImpl(NoInlining)]
    private static long SwapInLoop(long a, long b, int count)
    {
        for (int i = 0; i < count; i++)
        {
            long old = a;
            a = b;
            b = old + b;
        }
        return a * 1000 + b;
    }

    [MethodImpl(NoInlining)]
    private static int OldValueOfIncrement(int[] array)
    {
        int index = 0;
        int result = 0;
        while (index < array.Length)
        {
            int old = index++;
            result = result * 3 + array[old] * index;
        }
        return result;
    }

    // Only one byte of the slot is written for a small field, but all of the slot of a small local is read.
    [MethodImpl(NoInlining)]
    private static int SmallFieldToLocal(byte[] values, int index)
    {
        // Their slots are used again, and all bytes of them are set.
        int negative1 = index * -3;
        int negative2 = negative1 - 5;
        int result = negative1 / negative2 + (negative1 ^ negative2);
        return result * 1000 + SumOfValues(values[index], values[index + 1]);
    }

    private static int SumOfValues(byte? first, byte? second)
    {
        byte a = first is byte value1 && first.HasValue ? value1 : (byte)0;
        byte b = second is byte value2 && second.HasValue ? value2 : (byte)0;
        return a + b;
    }

    // The handler needs the value from before the copy.
    [MethodImpl(NoInlining)]
    private static int CopyInTry(int before, int[] array, int index)
    {
        int kept = before;
        try
        {
            int next = array[0] * 2;
            int sum = array[index];
            kept = next;
            next = sum * 3;
            sum += array[index + 1];
            kept = next;
            array[0] = sum;
        }
        catch (IndexOutOfRangeException)
        {
            return kept;
        }
        return -kept;
    }

    // The locals can be the fields of the parameter, until the parameter changes.
    [MethodImpl(NoInlining)]
    private static float FieldsOfParameter(Point3 p, float f)
    {
        float x = p.X;
        float y = p.Y;
        float z = p.Z;
        float sum = x * y + y * z + z * x;
        p.Y = f;
        p.X = sum;
        return sum + x + y * 10 + p.X * 100 + p.Y * 1000 + p.Z + z;
    }

    [MethodImpl(NoInlining)]
    private static float SumOf(Point3 p) => p.X + p.Y * 10 + p.Z * 100;

    // The field is still needed when the local changes.
    [MethodImpl(NoInlining)]
    private static float ChangedCopyOfField(Point3 p, int count)
    {
        float x = p.X;
        for (int i = 0; i < count; i++)
        {
            x *= 2;
        }
        return x + SumOf(p) * 1000;
    }

    [MethodImpl(NoInlining)]
    private static Point3 Combine(Point3 a, Point3 b)
    {
        float x = a.X * b.X;
        float y = a.Y + b.X;
        float z = a.Z - b.Y * x;
        Point3 result = default;
        result.X = x;
        x += y;
        result.Y = y;
        y -= z;
        result.Z = z;
        z = x * y;
        return z > 0 ? result : new Point3(z, y, x);
    }

    [MethodImpl(NoInlining)]
    private static Point3 CombineInLoop(int count)
    {
        Point3 current = new Point3(1, 2, 3);
        Point3 last = default;
        for (int i = 0; i < count; i++)
        {
            Point3 next = Combine(current, new Point3(1, i, 2));
            last = current;
            current = next;
        }
        return new Point3(last.X + current.X * 2, last.Y + current.Y * 2, last.Z + current.Z * 2);
    }

    // The struct and the locals hold references, and a GC runs while only one of them is in use.
    [MethodImpl(NoInlining)]
    private static string ReferencesInFields(string text, int i)
    {
        ByteAndObject first = new ByteAndObject { O = text + i, I = i };
        object o = first.O;
        if (i % 50 == 0)
        {
            GC.Collect();
        }
        ByteAndObject second = first;
        second.O = o + "x";
        string result = (string)second.O + first.O;
        o = result.Length;
        first.O = o;
        return result + first.O + second.I;
    }

    [Fact]
    public static void CopiesBetweenLocals()
    {
        int[] array = { 5, 7, 11, 13 };
        byte[] bytes = { 1, 200, 30 };
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(55089, SwapInLoop(0, 1, 10));
            Assert.Equal(((5 * 3 + 14) * 3 + 33) * 3 + 52, OldValueOfIncrement(array));
            Assert.Equal((-3 ^ -8) * 1000 + 200 + 30, SmallFieldToLocal(bytes, 1));
            array[0] = 5;
            Assert.Equal(-7 * 3, CopyInTry(i, array, 1));
            Assert.Equal(7 + 11, array[0]);
            Assert.Equal(2 * (7 + 11), CopyInTry(i, array, 3));
            Assert.Equal(i, CopyInTry(i, array, 4));
            array[0] = 5;
            Assert.Equal(11 + 1 + 20 + 1100 + 4000 + 3 + 3, FieldsOfParameter(new Point3(1, 2, 3), 4));
            Assert.Equal(321008, ChangedCopyOfField(new Point3(1, 2, 3), 3));
            Assert.Equal(new Point3(-9, -7, 15), CombineInLoop(3));
            Assert.Equal($"t{i}xt{i}{2 * i.ToString().Length + 3}{i}", ReferencesInFields("t", i));
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Neighbouring fields are loaded and stored together

    private sealed class FieldsNextToEachOther
    {
        public int A, B, C, D, E;
        public float X, Y, Z;
    }

    [MethodImpl(NoInlining)]
    private static void RotateFields(FieldsNextToEachOther from, FieldsNextToEachOther to)
    {
        int a = from.A, b = from.B, c = from.C, d = from.D, e = from.E;
        float x = from.X, y = from.Y, z = from.Z;
        for (int i = 0; i < 2; i++)
        {
            int first = a;
            a = b;
            b = c;
            c = d;
            d = e;
            e = first;
            (x, y, z) = (y, z, x);
        }
        to.A = a;
        to.B = b;
        to.C = c;
        to.D = d;
        to.E = e;
        to.X = x;
        to.Y = y;
        to.Z = z;
    }

    // Every store changes the value that the next load reads
    [MethodImpl(NoInlining)]
    private static int OverlappingFields(int* values)
    {
        int a = values[0], b = values[1], c = values[2];
        int* next = values + 1;
        next[0] = a;
        next[1] = b;
        next[2] = c;
        a = values[0];
        b = values[1];
        c = values[2];
        int d = values[3];
        return a * 1000 + b * 100 + c * 10 + d;
    }

    // The first store changes the lower half of the pointer that the second one uses
    [MethodImpl(NoInlining)]
    private static void PointerToItself(int lowerHalf, int value)
    {
        int* pointer = (int*)&pointer;
        pointer[0] = lowerHalf;
        pointer[1] = value;
    }

    [Fact]
    public static void FieldsAreCopiedTogether()
    {
        var from = new FieldsNextToEachOther { A = 1, B = 2, C = 3, D = 4, E = 5, X = 1.5f, Y = -0.0f, Z = float.NaN };
        int* values = stackalloc int[4];
        for (int i = 0; i < WarmUp; i++)
        {
            var to = new FieldsNextToEachOther();
            RotateFields(from, to);
            Assert.Equal((3, 4, 5, 1, 2), (to.A, to.B, to.C, to.D, to.E));
            Assert.Equal((float.NaN, 1.5f, -0.0f), (to.X, to.Y, to.Z));
            Assert.Throws<NullReferenceException>(() => RotateFields(null, to));
            Assert.Throws<NullReferenceException>(() => RotateFields(from, null));
            values[0] = 1;
            values[1] = 2;
            values[2] = 3;
            Assert.Equal(1123, OverlappingFields(values));
            long twoFields = 0; // on the same stack as the pointer, so the upper halves of their addresses are equal
            PointerToItself((int)(long)&twoFields, i);
            Assert.Equal(i, ((int*)&twoFields)[1]);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Combined instructions: one handler runs several instructions that follow each other

    private class Node
    {
        public int A;
        public int B;
        public Node Next;
        public int[] Values;
        public float X;
    }

    // Every line can throw. What runs before that has to be visible.
    [MethodImpl(NoInlining)]
    private static void StoresBeforeException(Node a, Node b, Node c, int i)
    {
        a.A = i + 1;
        b.A = a.A * 2;
        c.A = b.A + a.A;
        a.B = c.A - 1;
        a.Values[i] = b.Next.A;
        b.B = a.Values[i] + c.Next.Next.A;
        c.B = 7;
    }

    // The locals are read after the exception
    [MethodImpl(NoInlining)]
    private static string LocalsBeforeException(Node node, int[] values, int i)
    {
        int first = 0, second = 0, sum = 0;
        try
        {
            first = values[i];
            sum += first;
            second = values[i + 1];
            sum += second;
            node = node.Next;
            sum += node.A;
            values[i] = sum;
        }
        catch (Exception e)
        {
            return $"{e.GetType().Name} {first} {second} {sum} {node == null}";
        }
        return $"{first} {second} {sum}";
    }

    // Branches to instructions that can be in the middle of a combination
    [MethodImpl(NoInlining)]
    private static int JumpIntoTheMiddle(Node node, int[] values, int i, int kind, int count)
    {
        int a = 100, b = 10;
        switch (kind)
        {
            case 0: goto Load;
            case 1: goto Add;
            case 2: goto Store;
            case 3: goto Loop;
        }
        a = values[i] + 5;
        b = a;
    Load:
        a = node.A;
    Add:
        b = a + b;
    Store:
        node.B = b;
        a = node.B & 31;
    Loop:
        b -= 7;
        if (--count > 0)
        {
            goto Add;
        }
        return a * 1000 + b;
    }

    // Results of 4 and 1 bytes that are used as such, and extended ones
    [MethodImpl(NoInlining)]
    private static long SmallResults(int[] values, long[] longs, byte[] bytes, int i)
    {
        long sum = 0;
        for (int k = 0; k < values.Length; k++)
        {
            int value = values[k];
            sum += (uint)value;
            sum ^= longs[value & i];
            byte small = (byte)value;
            bytes[k] = small;
            sum += small + (sbyte)value + (short)(value >> 3);
            int next = (int)longs[k] + value;
            longs[k] = next;
            sum -= (uint)next > (uint)value ? next : -value;
        }
        return sum;
    }

    // A collection moves the nodes while the loop runs
    [MethodImpl(NoInlining)]
    private static int WalkList(int count, StrongBox<bool> stop)
    {
        Node first = null;
        for (int i = 0; i < count; i++)
        {
            first = new Node { A = i, Next = first, Values = new[] { i } };
        }
        int sum = 0;
        do
        {
            sum = 0;
            for (Node node = first; node != null; node = node.Next)
            {
                sum += node.A;
                node.B = sum;
                node.X += node.Values[0] * 0.5f;
            }
        }
        while (!Volatile.Read(ref stop.Value));
        return sum;
    }

    [Fact]
    public static void CombinedInstructions()
    {
        for (int i = 0; i < WarmUp; i++)
        {
            Node Create(bool full) => new Node { Values = new int[3], Next = full ? new Node { A = 5, Next = new Node { A = 6 } } : null };

            Node a = Create(true), b = Create(true), c = Create(true);
            StoresBeforeException(a, b, c, 1);
            Assert.Equal((2, 4, 6, 5, 5, 11, 7), (a.A, b.A, c.A, a.B, a.Values[1], b.B, c.B));

            c = Create(true);
            Exception e = Assert.Throws<NullReferenceException>(() => StoresBeforeException(a, null, c, 0));
            int secondLine = GetILOffset(e, nameof(StoresBeforeException));
            Assert.Equal((1, 0, 5), (a.A, c.A, a.B));
            e = Assert.Throws<NullReferenceException>(() => StoresBeforeException(a, b, null, 2));
            int thirdLine = GetILOffset(e, nameof(StoresBeforeException));
            Assert.Equal((3, 6, 5), (a.A, b.A, a.B));
            e = Assert.Throws<IndexOutOfRangeException>(() => StoresBeforeException(a, b, c, 3));
            int fifthLine = GetILOffset(e, nameof(StoresBeforeException));
            Assert.Equal((4, 8, 12, 11, 11), (a.A, b.A, c.A, a.B, b.B));
            b = Create(false);
            e = Assert.Throws<NullReferenceException>(() => StoresBeforeException(a, b, c, 0));
            Assert.Equal((1, 2, 3, 2, 0), (a.A, b.A, c.A, a.B, a.Values[0]));
            b = Create(true);
            c = Create(false);
            e = Assert.Throws<NullReferenceException>(() => StoresBeforeException(a, b, c, 0));
            int sixthLine = GetILOffset(e, nameof(StoresBeforeException));
            Assert.Equal((1, 2, 3, 2, 5, 0), (a.A, b.A, c.A, a.B, a.Values[0], b.B));
            if (HasOptimizer()) // compiled code can share the throw
            {
                Assert.True((0 < secondLine) && (secondLine < thirdLine) && (thirdLine < fifthLine) && (fifthLine <= sixthLine));
            }

            Assert.Equal("1 2 8", LocalsBeforeException(Create(true), new[] { 1, 2 }, 0));
            Assert.Equal("IndexOutOfRangeException 2 0 2 False", LocalsBeforeException(Create(true), new[] { 1, 2 }, 1));
            Assert.Equal("IndexOutOfRangeException 0 0 0 False", LocalsBeforeException(Create(true), new[] { 1, 2 }, 2));
            Assert.Equal("NullReferenceException 1 2 3 True", LocalsBeforeException(Create(false), new[] { 1, 2 }, 0));
            Assert.Equal("NullReferenceException 1 2 3 True", LocalsBeforeException(null, new[] { 1, 2 }, 0));

            Node node = new Node { A = 60 };
            Assert.Equal((3060, 67), (JumpIntoTheMiddle(node, new[] { 1, 40 }, 1, 0, 3), node.B));
            Assert.Equal((3124, 131), (JumpIntoTheMiddle(node, new[] { 1, 40 }, 1, 1, 3), node.B));
            Assert.Equal((19012, 19), (JumpIntoTheMiddle(node, new[] { 1, 40 }, 1, 2, 3), node.B));
            Assert.Equal((7096, 103), (JumpIntoTheMiddle(node, new[] { 1, 40 }, 1, 3, 3), node.B));
            Assert.Equal((15104, 111), (JumpIntoTheMiddle(node, new[] { 1, 40 }, 1, 4, 3), node.B));

            byte[] bytes = new byte[4];
            long[] longs = { 1, -2, long.MaxValue, 1L << 40 };
            Assert.Equal(1108712372653, SmallResults(new[] { 5, -1, 0x12345678, int.MinValue }, longs, bytes, 3));
            Assert.Equal("5 255 120 0", string.Join(' ', bytes));
            Assert.Equal("6 -3 305419895 -2147483648", string.Join(' ', longs));
        }

        var stop = new StrongBox<bool>();
        Task<int>[] walks = new Task<int>[2];
        for (int i = 0; i < walks.Length; i++)
        {
            walks[i] = Task.Run(() => WalkList(1000, stop));
        }
        for (int i = 0; i < 100; i++)
        {
            GC.Collect(i % 3);
            Thread.Sleep(1);
        }
        stop.Value = true;
        foreach (Task<int> walk in walks)
        {
            Assert.Equal(499500, walk.Result);
        }
    }

    // ------------------------------------------------------------------------------------------------------------
    // Calls with the prefix tail., which the C# compiler doesn't emit

    [Fact]
    public static void ExplicitTailCalls()
    {
        AssemblyBuilder assembly = AssemblyBuilder.DefineDynamicAssembly(new AssemblyName("TailCalls"), AssemblyBuilderAccess.Run);
        // The name of the type matches DOTNET_Interpreter in the project files
        TypeBuilder type = assembly.DefineDynamicModule("M").DefineType("InterpreterOptimizerTailCalls", TypeAttributes.Public);

        // bool Even(int i) => i == 0 || Odd(i - 1); bool Odd(int i) => i != 0 && Even(i - 1);
        MethodBuilder[] methods = new MethodBuilder[2];
        for (int i = 0; i < 2; i++)
        {
            methods[i] = type.DefineMethod(i == 0 ? "Even" : "Odd", MethodAttributes.Public | MethodAttributes.Static, typeof(bool), new[] { typeof(int) });
        }
        for (int i = 0; i < 2; i++)
        {
            ILGenerator il = methods[i].GetILGenerator();
            Label recurse = il.DefineLabel();
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Brtrue, recurse);
            il.Emit(i == 0 ? OpCodes.Ldc_I4_1 : OpCodes.Ldc_I4_0);
            il.Emit(OpCodes.Ret);
            il.MarkLabel(recurse);
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldc_I4_1);
            il.Emit(OpCodes.Sub);
            il.Emit(OpCodes.Tailcall);
            il.Emit(OpCodes.Call, methods[1 - i]);
            il.Emit(OpCodes.Ret);
        }

        // The called method has more arguments than its caller
        Type[] parameters = { typeof(int), typeof(double), typeof(object), typeof(long), typeof(int), typeof(double), typeof(long), typeof(int), typeof(int), typeof(int) };
        MethodBuilder many = type.DefineMethod("Many", MethodAttributes.Public | MethodAttributes.Static, typeof(double), parameters);
        ILGenerator manyIL = many.GetILGenerator();
        manyIL.Emit(OpCodes.Ldarg_1);
        manyIL.Emit(OpCodes.Ldarg_S, (byte)5);
        manyIL.Emit(OpCodes.Add);
        manyIL.Emit(OpCodes.Ldarg_S, (byte)9);
        manyIL.Emit(OpCodes.Conv_R8);
        manyIL.Emit(OpCodes.Add);
        manyIL.Emit(OpCodes.Ret);
        ILGenerator fewIL = type.DefineMethod("Few", MethodAttributes.Public | MethodAttributes.Static, typeof(double), new[] { typeof(int) }).GetILGenerator();
        fewIL.Emit(OpCodes.Ldc_I4_1);
        fewIL.Emit(OpCodes.Ldc_R8, 1.5);
        fewIL.Emit(OpCodes.Ldstr, "x");
        fewIL.Emit(OpCodes.Ldc_I8, 3L);
        fewIL.Emit(OpCodes.Ldc_I4_4);
        fewIL.Emit(OpCodes.Ldc_R8, 2.25);
        fewIL.Emit(OpCodes.Ldc_I8, 6L);
        fewIL.Emit(OpCodes.Ldc_I4_7);
        fewIL.Emit(OpCodes.Ldc_I4_8);
        fewIL.Emit(OpCodes.Ldarg_0);
        fewIL.Emit(OpCodes.Tailcall);
        fewIL.Emit(OpCodes.Call, many);
        fewIL.Emit(OpCodes.Ret);

        // A virtual call
        ILGenerator textIL = type.DefineMethod("Text", MethodAttributes.Public | MethodAttributes.Static, typeof(string), new[] { typeof(object) }).GetILGenerator();
        textIL.Emit(OpCodes.Ldarg_0);
        textIL.Emit(OpCodes.Tailcall);
        textIL.Emit(OpCodes.Callvirt, typeof(object).GetMethod("ToString"));
        textIL.Emit(OpCodes.Ret);

        Type created = type.CreateType();
        Func<int, bool> even = created.GetMethod("Even").CreateDelegate<Func<int, bool>>();
        Func<int, double> few = created.GetMethod("Few").CreateDelegate<Func<int, double>>();
        Func<object, string> text = created.GetMethod("Text").CreateDelegate<Func<object, string>>();
        for (int i = 0; i < WarmUp; i++)
        {
            Assert.Equal(i % 2 == 0, even(i));
            Assert.Equal(3.75 + i, few(i));
            Assert.Equal("y", text("y"));
        }

        // The stack overflows if these are not tail calls
        Assert.False(even(3_000_001));
    }
}
