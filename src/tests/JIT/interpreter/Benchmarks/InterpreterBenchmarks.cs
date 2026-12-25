// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Micro benchmarks for interpreted code. Every benchmark is one kind of code. It returns a checksum, which has to be the same with
// each runtime and each configuration.
//
//   corerun InterpreterBenchmarks.dll [ms per sample] [samples] [names, separated by commas]
//
// Compare these settings, on the same machine and in turns:
//
//   DOTNET_InterpMode=1                                    this assembly is interpreted, the libraries are precompiled
//   DOTNET_InterpMode=1 DOTNET_InterpTieredCompilation=1   hot methods are also optimized
//
// Each line contains the name, the median and the minimum of the time per operation in nanoseconds, and the checksum.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Text;

public struct Vec3
{
    public float X, Y, Z;

    public Vec3(float x, float y, float z)
    {
        X = x;
        Y = y;
        Z = z;
    }

    public static Vec3 operator +(Vec3 a, Vec3 b) => new Vec3(a.X + b.X, a.Y + b.Y, a.Z + b.Z);
    public static Vec3 operator -(Vec3 a, Vec3 b) => new Vec3(a.X - b.X, a.Y - b.Y, a.Z - b.Z);
    public static Vec3 operator *(Vec3 a, float s) => new Vec3(a.X * s, a.Y * s, a.Z * s);
    public float Dot(Vec3 b) => X * b.X + Y * b.Y + Z * b.Z;
    public float LengthSquared => Dot(this);
}

// A fixed point number with 32 bits after the point
public struct Fixed
{
    public long Raw;

    public Fixed(long raw)
    {
        Raw = raw;
    }

    public static Fixed FromInt(int v) => new Fixed((long)v << 32);
    public static Fixed operator +(Fixed a, Fixed b) => new Fixed(a.Raw + b.Raw);
    public static Fixed operator -(Fixed a, Fixed b) => new Fixed(a.Raw - b.Raw);

    public static Fixed operator *(Fixed a, Fixed b)
    {
        long ah = a.Raw >> 32;
        long bh = b.Raw >> 32;
        ulong al = (uint)a.Raw;
        ulong bl = (uint)b.Raw;
        return new Fixed(((ah * bh) << 32) + ah * (long)bl + (long)al * bh + (long)((al * bl) >> 32));
    }

    public static bool operator <(Fixed a, Fixed b) => a.Raw < b.Raw;
    public static bool operator >(Fixed a, Fixed b) => a.Raw > b.Raw;
}

public sealed class Particle
{
    public int Id, Energy, MaxEnergy, State;
    public float X, Y, SpeedX, SpeedY, Timer;
    public bool Active;
    public Particle Next;
    public int Level { get; set; }
    public bool IsEmpty => Energy <= 0;
}

public abstract class Node
{
    public int Value;
    public abstract int Update(int x);
}

public sealed class AddNode : Node
{
    public override int Update(int x)
    {
        Value += x;
        return Value;
    }
}

public sealed class XorNode : Node
{
    public override int Update(int x)
    {
        Value ^= x;
        return Value & 7;
    }
}

public sealed class SubtractNode : Node
{
    public override int Update(int x)
    {
        Value -= x;
        return 1;
    }
}

public interface IStep
{
    int Run(int x);
}

public sealed class AddStep : IStep
{
    private int _value;

    public int Run(int x)
    {
        _value += x;
        return _value;
    }
}

public sealed class XorStep : IStep
{
    private int _value;

    public int Run(int x)
    {
        _value ^= x;
        return _value & 3;
    }
}

public sealed class SubtractStep : IStep
{
    private int _value;

    public int Run(int x)
    {
        _value -= x;
        return 2;
    }
}

public sealed class Pool<T> where T : new()
{
    private T[] _items = new T[4];
    private int _count;

    public void Push(T value)
    {
        if (_count == _items.Length)
        {
            Array.Resize(ref _items, _count * 2);
        }
        _items[_count++] = value;
    }

    public T Pop()
    {
        if (_count == 0)
        {
            return new T();
        }
        T value = _items[--_count];
        _items[_count] = default;
        return value;
    }

    public T Get(int i) => _items[i];
}

public sealed class EventSource
{
    public event Action<int> Changed;

    public void Raise(int value) => Changed?.Invoke(value);
}

public static class InterpreterBenchmarks
{
    private static readonly Particle[] s_particles = CreateParticles(256);

    // The number is how many operations one iteration has
    private static readonly (string Name, Func<int, long> Body, int Operations)[] s_benchmarks =
    {
        ("IntLoop", IntLoop, 256),
        ("Recursion", Recursion, 465),
        ("FieldArray", FieldArray, 256),
        ("SmallMethods", SmallMethods, 256),
        ("VirtualCall", VirtualCall, 96),
        ("InterfaceCall", InterfaceCall, 96),
        ("DelegateCall", DelegateCall, 16),
        ("GenericPool", GenericPool, 48),
        ("StructMath", StructMath, 32),
        ("FixedPoint", FixedPoint, 32),
        ("StateMachine", StateMachine, 64),
        ("Iterator", Iterator, 8),
        ("Grid", Grid, 240),
        ("Alloc", Alloc, 16),
        ("Collections", Collections, 96),
        ("OwnStructCollections", OwnStructCollections, 16),
        ("Strings", Strings, 1),
    };

    private static Particle[] CreateParticles(int count)
    {
        var result = new Particle[count];
        for (int i = 0; i < count; i++)
        {
            result[i] = new Particle
            {
                Id = i,
                Energy = 100 + i % 37,
                MaxEnergy = 150,
                SpeedX = i % 5 - 2,
                SpeedY = i % 3 - 1,
                Active = i % 11 != 0,
                Level = i % 9
            };
        }
        for (int i = 0; i < count; i++)
        {
            result[i].Next = result[(i * 7 + 3) % count];
        }
        return result;
    }

    // Integer arithmetic with locals only
    private static long IntLoop(int n)
    {
        int x = 1;
        int sum = 0;
        for (int i = 0; i < n * 256; i++)
        {
            x = x * 1103515245 + 12345;
            if ((x & 0x10000) != 0)
            {
                sum += i ^ x;
            }
            else
            {
                sum -= x >> 3;
            }
        }
        return sum;
    }

    private static int Fibonacci(int n) => n < 2 ? n : Fibonacci(n - 1) + Fibonacci(n - 2);

    // Static calls
    private static long Recursion(int n)
    {
        long sum = 0;
        for (int i = 0; i < n; i++)
        {
            sum += Fibonacci(12);
        }
        return sum;
    }

    // Fields of the objects in an array
    private static long FieldArray(int n)
    {
        Particle[] particles = s_particles;
        for (int i = 0; i < particles.Length; i++)
        {
            particles[i].X = 0;
            particles[i].Y = 0;
        }
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < particles.Length; i++)
            {
                Particle p = particles[i];
                if (!p.Active)
                {
                    continue;
                }
                p.X += p.SpeedX * 0.5f;
                p.Y += p.SpeedY * 0.5f;
                if (p.X > 100f)
                {
                    p.X -= 200f;
                }
                else if (p.X < -100f)
                {
                    p.X += 200f;
                }
            }
        }
        double sum = 0;
        foreach (Particle p in particles)
        {
            sum += p.X * 2 + p.Y;
        }
        return (long)(sum * 16);
    }

    private static bool IsNear(Particle a, Particle b, float distance)
    {
        float dx = a.X - b.X;
        float dy = a.Y - b.Y;
        return dx * dx + dy * dy <= distance * distance;
    }

    private static int GetWeight(Particle a, Particle b) => a.Level * 3 + 1 - Math.Min(b.Level, 4);

    // Properties and small methods
    private static long SmallMethods(int n)
    {
        Particle[] particles = s_particles;
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < particles.Length; i++)
            {
                Particle p = particles[i];
                Particle next = p.Next;
                if (!p.IsEmpty && IsNear(p, next, 1e9f))
                {
                    sum += GetWeight(p, next);
                }
                if (next.Level > 5)
                {
                    sum++;
                }
            }
        }
        return sum;
    }

    private static long VirtualCall(int n)
    {
        var nodes = new Node[96];
        for (int i = 0; i < nodes.Length; i++)
        {
            nodes[i] = (i % 3) switch { 0 => new AddNode(), 1 => new XorNode(), _ => new SubtractNode() };
        }
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < nodes.Length; i++)
            {
                sum += nodes[i].Update(k & 15);
            }
        }
        return sum;
    }

    private static long InterfaceCall(int n)
    {
        var steps = new IStep[96];
        for (int i = 0; i < steps.Length; i++)
        {
            steps[i] = (i % 3) switch { 0 => new AddStep(), 1 => new XorStep(), _ => new SubtractStep() };
        }
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < steps.Length; i++)
            {
                sum += steps[i].Run(k & 15);
            }
        }
        return sum;
    }

    private static long DelegateCall(int n)
    {
        var source = new EventSource();
        long sum = 0;
        int factor = 3;
        Func<int, int> f1 = x => x * factor + 1;
        Func<int, int> f2 = x => x ^ factor;
        source.Changed += x => sum += x;
        source.Changed += x => sum ^= x;
        for (int i = 0; i < n * 16; i++)
        {
            sum += f1(i) + f2(i);
            if ((i & 3) == 0)
            {
                source.Raise(i);
            }
        }
        return sum;
    }

    // A generic class with a reference type (shared code), a struct and an int
    private static long GenericPool(int n)
    {
        var objects = new Pool<Particle>();
        var structs = new Pool<Vec3>();
        var ints = new Pool<int>();
        Particle[] particles = s_particles;
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < 16; i++)
            {
                objects.Push(particles[i]);
                structs.Push(new Vec3(i, k & 3, 1));
                ints.Push(i);
            }
            for (int i = 0; i < 16; i++)
            {
                sum += objects.Get(i).Id;
            }
            for (int i = 0; i < 16; i++)
            {
                sum += objects.Pop().Id + (long)structs.Pop().Y + ints.Pop();
            }
        }
        return sum;
    }

    private static long StructMath(int n)
    {
        var position = new Vec3(0, 0, 0);
        var speed = new Vec3(1, 0.5f, 0.25f);
        var acceleration = new Vec3(0, -0.01f, 0);
        for (int i = 0; i < n * 32; i++)
        {
            speed = speed + acceleration * 0.016f;
            position = position + speed * 0.016f;
            if (position.LengthSquared > 100f)
            {
                position = position * 0.5f;
                speed = new Vec3(1, 0.5f, 0.25f);
            }
        }
        return (long)(position.Dot(speed) * 1000);
    }

    private static long FixedPoint(int n)
    {
        Fixed position = Fixed.FromInt(0);
        Fixed speed = Fixed.FromInt(3);
        var step = new Fixed(71582788);
        Fixed limit = Fixed.FromInt(50);
        for (int i = 0; i < n * 32; i++)
        {
            position = position + speed * step;
            if (position > limit)
            {
                position = position - limit;
                speed = speed * new Fixed(4080218931);
                if (speed < Fixed.FromInt(1))
                {
                    speed = Fixed.FromInt(3);
                }
            }
        }
        return position.Raw;
    }

    // A state machine with a switch
    private static long StateMachine(int n)
    {
        Particle[] particles = s_particles;
        for (int i = 0; i < particles.Length; i++)
        {
            particles[i].State = i % 5;
            particles[i].Timer = 0;
        }
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int i = 0; i < 64; i++)
            {
                Particle p = particles[i];
                p.Timer += 0.1f;
                switch (p.State)
                {
                    case 0:
                        if (p.Timer > 1f)
                        {
                            p.State = 1;
                            p.Timer = 0;
                        }
                        break;
                    case 1:
                        sum += p.Id;
                        if (p.Timer > 0.5f)
                        {
                            p.State = 2;
                        }
                        break;
                    case 2:
                        p.State = (p.Id & 1) == 0 ? 3 : 4;
                        break;
                    case 3:
                        sum -= 1;
                        p.State = 0;
                        break;
                    default:
                        p.State = p.Timer > 2f ? 0 : 1;
                        break;
                }
            }
        }
        return sum;
    }

    private static IEnumerable<int> GetValues(int x)
    {
        for (int i = 0; i < 8; i++)
        {
            if ((i & 1) == 0)
            {
                yield return i + x;
            }
            else
            {
                yield return x;
            }
        }
    }

    private static long Iterator(int n)
    {
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            foreach (int x in GetValues(k))
            {
                sum += x;
            }
        }
        return sum;
    }

    // Collections with types of the libraries: mostly calls to precompiled code
    private static long Collections(int n)
    {
        var dictionary = new Dictionary<int, Particle>();
        var list = new List<int>();
        for (int i = 0; i < 128; i++)
        {
            dictionary[i * 3] = s_particles[i];
        }
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            list.Clear();
            for (int i = 0; i < 32; i++)
            {
                list.Add(i * 3);
            }
            for (int i = 0; i < list.Count; i++)
            {
                if (dictionary.TryGetValue(list[i], out Particle p))
                {
                    sum += p.Id;
                }
            }
            foreach (int x in list)
            {
                sum += x;
            }
        }
        return sum;
    }

    // Collections with a struct of this assembly: there is no precompiled code
    private static long OwnStructCollections(int n)
    {
        var dictionary = new Dictionary<int, Vec3>();
        var list = new List<Vec3>();
        for (int i = 0; i < 128; i++)
        {
            dictionary[i * 3] = new Vec3(i, 1, 2);
        }
        double sum = 0;
        for (int k = 0; k < n; k++)
        {
            list.Clear();
            for (int i = 0; i < 16; i++)
            {
                list.Add(new Vec3(i, k & 7, 0));
            }
            for (int i = 0; i < list.Count; i++)
            {
                sum += list[i].Y + dictionary[i * 3].X;
            }
        }
        return (long)sum;
    }

    private static long Strings(int n)
    {
        var builder = new StringBuilder();
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            builder.Clear();
            builder.Append("id:").Append(k & 1023).Append('/').Append(100);
            string s = builder.ToString();
            sum += s.Length;
            string name = "item_" + (k & 63).ToString();
            if (name.EndsWith("7"))
            {
                sum++;
            }
            for (int i = 0; i < s.Length; i++)
            {
                if (s[i] == '1')
                {
                    sum++;
                }
            }
        }
        return sum;
    }

    private static long Alloc(int n)
    {
        Particle last = null;
        long sum = 0;
        for (int i = 0; i < n * 16; i++)
        {
            var p = new Particle();
            p.Id = i;
            p.Next = last;
            last = (i & 7) == 0 ? null : p;
            sum += p.Id & 3;
        }
        return sum;
    }

    // Arrays with one and two dimensions
    private static long Grid(int n)
    {
        const int Width = 32;
        var cost = new int[Width * Width];
        var blocked = new byte[Width, Width];
        for (int i = 0; i < Width * Width; i++)
        {
            blocked[i / Width, i % Width] = (byte)(i * 7 % 5 == 0 ? 1 : 0);
        }
        long sum = 0;
        for (int k = 0; k < n; k++)
        {
            for (int y = 1; y < 9; y++)
            {
                for (int x = 1; x < Width - 1; x++)
                {
                    if (blocked[y, x] != 0)
                    {
                        cost[y * Width + x] = 9999;
                        continue;
                    }
                    int best = cost[(y - 1) * Width + x];
                    int left = cost[y * Width + x - 1];
                    if (left < best)
                    {
                        best = left;
                    }
                    cost[y * Width + x] = (best + 1) & 1023;
                    sum += best;
                }
            }
        }
        return sum;
    }

    private static double Measure(Func<int, long> body, int n)
    {
        long start = Stopwatch.GetTimestamp();
        body(n);
        return Stopwatch.GetElapsedTime(start).TotalMilliseconds;
    }

    public static void Main(string[] args)
    {
        double sampleTime = args.Length > 0 ? double.Parse(args[0]) : 60;
        int sampleCount = args.Length > 1 ? int.Parse(args[1]) : 7;
        string[] names = args.Length > 2 ? args[2].Split(',') : null;

        foreach ((string name, Func<int, long> body, int operations) in s_benchmarks)
        {
            if (names != null && Array.IndexOf(names, name) < 0)
            {
                continue;
            }

            long checksum = body(37);
            int n = 1;
            double time;
            while ((time = Measure(body, n)) <= sampleTime / 4)
            {
                n *= time < sampleTime / 40 ? 8 : 2;
            }
            n = Math.Max(1, (int)(n * sampleTime / time));

            var samples = new double[sampleCount];
            for (int i = 0; i < sampleCount; i++)
            {
                samples[i] = Measure(body, n) * 1e6 / ((double)n * operations);
            }
            Array.Sort(samples);
            Console.WriteLine($"{name}\t{samples[sampleCount / 2]:F3}\t{samples[0]:F3}\t{checksum}");
        }
    }
}
