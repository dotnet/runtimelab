// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Diagnostics;
using System.Diagnostics.Metrics;
using System.Diagnostics.Tracing;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Threading;
using Microsoft.Diagnostics.NETCore.Client;
using Microsoft.Diagnostics.Tracing;
using Tracing.Tests.Common;
using Xunit;

namespace Tracing.Tests.GCTelemetry;

[EventSource(Name = "GCTelemetry-Phases")]
internal sealed class Phases : EventSource
{
    internal static readonly Phases s_log = new();

    [Event(1)]
    public void Phase(string name) => WriteEvent(1, name);
}

public static class GCTelemetry
{
    private const string RuntimeProvider = "Microsoft-Windows-DotNETRuntime";
    private const string RundownProvider = "Microsoft-Windows-DotNETRuntimeRundown";
    private const string PhaseProvider = "GCTelemetry-Phases";
    private const int Megabyte = 1024 * 1024;
    private static readonly string[] s_requiredCounters =
        ["gc-heap-size", "gen-0-gc-count", "gen-1-gc-count", "gen-2-gc-count",
         "loh-size", "poh-size", "gen-0-gc-budget", "time-in-gc", "gc-fragmentation"];
    private static readonly string[] s_requiredMeters =
        ["dotnet.gc.collections", "dotnet.gc.heap.total_allocated",
         "dotnet.gc.last_collection.memory.committed_size", "dotnet.gc.last_collection.heap.size",
         "dotnet.gc.last_collection.heap.fragmentation.size", "dotnet.gc.pause.time"];

    [Fact]
    public static int TestEntryPoint()
    {
        var capture = new Capture();
        using var counters = new RuntimeCounters();
        using var meter = new MeterListener();
        string phase = "setup";
        meter.InstrumentPublished = (instrument, listener) =>
        {
            if (instrument.Meter.Name == "System.Runtime" && instrument.Name.StartsWith("dotnet.gc.", StringComparison.Ordinal))
            {
                listener.EnableMeasurementEvents(instrument);
            }
        };
        meter.SetMeasurementEventCallback<long>((instrument, value, tags, state) => RecordMeasurement(instrument, value, tags));
        meter.SetMeasurementEventCallback<int>((instrument, value, tags, state) => RecordMeasurement(instrument, value, tags));
        meter.SetMeasurementEventCallback<double>((instrument, value, tags, state) => RecordMeasurement(instrument, value, tags));
        meter.Start();

        var providers = new List<EventPipeProvider>
        {
            // GC plus survival/movement. Do not request a heap dump.
            new(RuntimeProvider, EventLevel.Verbose, 0x1 | 0x400000),
            new(PhaseProvider, EventLevel.Informational)
        };
        int starts = 0;
        int stops = 0;
        int heapStats = 0;
        int settings = 0;
        int result = IpcTraceTest.RunAndValidateEventCounts(
            new Dictionary<string, ExpectedEventCount> { [PhaseProvider] = -1 },
            Workload, providers, circularBufferMB: 64,
            optionalTraceValidator: source =>
            {
                source.Clr.All += _ => { };
                var rundown = new Microsoft.Diagnostics.Tracing.Parsers.Clr.ClrRundownTraceEventParser(source);
                rundown.All += _ => { };
                source.Clr.GCStart += _ => starts++;
                source.Clr.GCStop += _ => stops++;
                source.Clr.GCHeapStats += _ => heapStats++;
                source.AllEvents += data =>
                {
                    if (data.ProviderName != PhaseProvider && data.ProviderName != RuntimeProvider &&
                        !(data.ProviderName == RundownProvider && (int)data.ID == 10))
                    {
                        return;
                    }

                    if (capture.Events.Count >= 100_000)
                    {
                        throw new InvalidOperationException("GC telemetry capture exceeded 100,000 events.");
                    }
                    if (data.ProviderName == RundownProvider && (int)data.ID == 10)
                    {
                        settings++;
                    }

                    var fields = new Dictionary<string, object>();
                    for (int i = 0; i < data.PayloadNames.Length; i++)
                    {
                        fields.Add(data.PayloadNames[i], CopyPayload(data.PayloadValue(i)));
                    }
                    byte[] raw = data.EventData();
                    string name = data.EventName;
                    if (data.ProviderName == RuntimeProvider && (int)data.ID == 239 && data.Version == 0)
                    {
                        // This TraceEvent version predates GCThreadLocalCollection. Layout: ClrEtwAll.man.
                        if (raw.Length != 50)
                        {
                            throw new InvalidDataException($"GCThreadLocalCollection has {raw.Length} bytes; expected 50.");
                        }
                        fields = new Dictionary<string, object>
                        {
                            ["ClrInstanceID"] = BinaryPrimitives.ReadUInt16LittleEndian(raw),
                            ["Count"] = BinaryPrimitives.ReadUInt32LittleEndian(raw.AsSpan(2)),
                            ["Collected"] = BinaryPrimitives.ReadUInt32LittleEndian(raw.AsSpan(6)) != 0,
                            ["OccupancyBefore"] = BinaryPrimitives.ReadUInt64LittleEndian(raw.AsSpan(10)),
                            ["OccupancyAfter"] = BinaryPrimitives.ReadUInt64LittleEndian(raw.AsSpan(18)),
                            ["DurationNs"] = BinaryPrimitives.ReadDoubleLittleEndian(raw.AsSpan(26)),
                            ["EscapedBytesBefore"] = BinaryPrimitives.ReadUInt64LittleEndian(raw.AsSpan(34)),
                            ["EscapedBytesAfter"] = BinaryPrimitives.ReadUInt64LittleEndian(raw.AsSpan(42))
                        };
                        name = "GC/ThreadLocalCollection";
                    }
                    capture.Events.Add(new
                    {
                        Provider = data.ProviderName,
                        Id = (int)data.ID,
                        data.Version,
                        Name = name,
                        data.OpcodeName,
                        UtcTicks = data.TimeStamp.ToUniversalTime().Ticks,
                        data.ThreadID,
                        Fields = fields,
                        Raw = Convert.ToBase64String(raw)
                    });
                };
                return () =>
                {
                    capture.EventsLost = source.EventsLost;
                    Console.WriteLine($"GC starts: {starts}; stops: {stops}; lost events: {capture.EventsLost}");
                    return starts >= 6 && stops >= 6 && heapStats >= 6 && settings > 0 && capture.EventsLost == 0 ? 100 : -1;
                };
            },
            failOnEventsLost: true);

        capture.Counters = counters.Snapshot();
        foreach (string name in s_requiredCounters)
        {
            if (!capture.Counters.Any(sample => sample.Name == name))
            {
                Console.Error.WriteLine($"Missing System.Runtime counter: {name}");
                result = -1;
            }
        }
        foreach (string name in s_requiredMeters)
        {
            if (!capture.Meters.Any(sample => sample.Name == name))
            {
                Console.Error.WriteLine($"Missing System.Runtime instrument: {name}");
                result = -1;
            }
        }

        using (Process process = Process.GetCurrentProcess())
        {
            capture.Modules = process.Modules.Cast<ProcessModule>().Select(module => module.FileName).ToArray();
        }
        capture.ValidationExitCode = result;
        string output = Environment.GetEnvironmentVariable("GCTELEMETRY_OUTPUT");
        if (output is not null)
        {
            File.WriteAllText(output, JsonSerializer.Serialize(capture, new JsonSerializerOptions { WriteIndented = true }));
        }
        return result;

        void RecordMeasurement<T>(Instrument instrument, T value, ReadOnlySpan<KeyValuePair<string, object>> tags)
        {
            var copiedTags = new Dictionary<string, object>();
            foreach (KeyValuePair<string, object> tag in tags)
            {
                copiedTags.Add(tag.Key, tag.Value);
            }
            capture.Meters.Add(new MeasurementSample
            {
                Phase = phase,
                Name = instrument.Name,
                Unit = instrument.Unit,
                Value = Convert.ToDouble(value, CultureInfo.InvariantCulture),
                Tags = copiedTags,
                UtcTicks = DateTime.UtcNow.Ticks
            });
        }

        void Mark(string name)
        {
            phase = name;
            Phases.s_log.Phase(name);
        }

        void Snapshot(string name)
        {
            Mark(name);
            var records = new List<object>();
            foreach (GCKind kind in new[] { GCKind.Any, GCKind.Ephemeral, GCKind.FullBlocking, GCKind.Background })
            {
                GCMemoryInfo info = GC.GetGCMemoryInfo(kind);
                var generations = new List<object>();
                foreach (GCGenerationInfo generation in info.GenerationInfo)
                {
                    generations.Add(new
                    {
                        generation.SizeBeforeBytes,
                        generation.SizeAfterBytes,
                        generation.FragmentationBeforeBytes,
                        generation.FragmentationAfterBytes
                    });
                }
                records.Add(new
                {
                    Kind = kind.ToString(),
                    info.Index,
                    info.Generation,
                    info.Concurrent,
                    info.Compacted,
                    info.HeapSizeBytes,
                    info.FragmentedBytes,
                    info.TotalCommittedBytes,
                    info.PromotedBytes,
                    info.PinnedObjectsCount,
                    info.FinalizationPendingCount,
                    info.MemoryLoadBytes,
                    info.TotalAvailableMemoryBytes,
                    info.HighMemoryLoadThresholdBytes,
                    info.PauseTimePercentage,
                    Generations = generations,
                    PauseTicks = info.PauseDurations.ToArray().Select(pause => pause.Ticks).ToArray()
                });
            }
            capture.Snapshots.Add(new
            {
                Phase = name,
                UtcTicks = DateTime.UtcNow.Ticks,
                Counts = CollectionCounts(),
                AllocatedBytes = GC.GetTotalAllocatedBytes(),
                TotalMemoryBytes = GC.GetTotalMemory(forceFullCollection: false),
                Gen0BudgetBytes = Gen0Budget(),
                TotalPauseTicks = GC.GetTotalPauseDuration().Ticks,
                Records = records
            });
            meter.RecordObservableInstruments();
        }

        void Workload()
        {
            Snapshot("warmup");
            Mark("baseline/collect");
            GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
            Snapshot("baseline");

            var roots = new List<byte[]>();
            for (int i = 0; i < 2048; i++)
            {
                roots.Add(new byte[4096]);
            }
            for (int i = 0; i < 96; i++)
            {
                roots.Add(new byte[128 * 1024]);
            }
            roots.Add(new byte[32 * Megabyte]);
            byte[] pinned = GC.AllocateArray<byte>(2 * Megabyte, pinned: true);
            GCHandle handle = GCHandle.Alloc(new byte[4096], GCHandleType.Pinned);
            try
            {
                CreateFinalizableObjects();
                for (int generation = 0; generation <= 2; generation++)
                {
                    Mark($"grow/gen{generation}");
                    GC.Collect(generation, GCCollectionMode.Forced, blocking: true, compacting: false);
                    Snapshot($"grown/gen{generation}");
                }
                Thread.Sleep(2200);
                Snapshot("held");
                Mark("stable/collect");
                GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);
                Snapshot("stable");
                capture.HeapGrowth = MeasureHeapGrowth();

                for (int i = 2048; i < 2144; i += 2)
                {
                    roots[i] = null;
                }
                Mark("fragment/collect");
                GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: false);
                Snapshot("fragmented");
                Thread.Sleep(2200);

                Mark("background/collect");
                GC.Collect(2, GCCollectionMode.Forced, blocking: false);
                Thread.Sleep(1000);
                Snapshot("background");

                // Arrays of about 48 KiB are below the 85,000-byte LOH threshold (F22).
                Mark("alloctick/start");
                var mediumArrays = new List<byte[]>();
                for (int i = 0; i < 256; i++)
                {
                    mediumArrays.Add(new byte[48 * 1024]);
                }
                Mark("alloctick/end");
                GC.KeepAlive(mediumArrays);
                mediumArrays = null;

                int[] before = CollectionCounts();
                Mark("precise/start");
                for (int i = 0; i < 50; i++)
                {
                    _ = GC.GetTotalAllocatedBytes(precise: true);
                    Thread.Sleep(10);
                }
                Mark("precise/end");
                capture.PreciseQueryCountsBefore = before;
                capture.PreciseQueryCountsAfter = CollectionCounts();

                Mark("pressure/start");
                var ring = new byte[128][];
                for (int i = 0; i < 32768; i++)
                {
                    ring[i % ring.Length] = new byte[4096];
                }
                Mark("pressure/end");
                Snapshot("pressure");
                GC.KeepAlive(ring);
                GC.KeepAlive(pinned);
                GC.KeepAlive(roots);
            }
            finally
            {
                handle.Free();
            }

            roots.Clear();
            Mark("release/collect");
            GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
            GC.WaitForPendingFinalizers();
            Snapshot("released");
            Thread.Sleep(2200);
            Snapshot("finished");

            Mark("apis");
            capture.NoGCRegion = Probe(() =>
            {
                bool started = GC.TryStartNoGCRegion(Megabyte);
                if (started)
                {
                    GC.EndNoGCRegion();
                }
                return started;
            });
            capture.FullGCNotification = Probe(() =>
            {
                GC.RegisterForFullGCNotification(10, 10);
                GC.CancelFullGCNotification();
                return true;
            });
        }
    }

    private static long Gen0Budget()
    {
        // The gen-0-gc-budget counter truncates to whole MB; read the bytes instead.
        MethodInfo method = typeof(GC).GetMethod("GetGenerationBudget", BindingFlags.NonPublic | BindingFlags.Static)
            ?? throw new MissingMethodException(nameof(GC), "GetGenerationBudget");
        return (long)method.Invoke(null, [0]);
    }

    private static string Probe(Func<bool> action)
    {
        try
        {
            return action().ToString();
        }
        catch (Exception ex)
        {
            return ex.GetType().Name;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object MeasureHeapGrowth()
    {
        // Retain a known amount right after a full GC and see how much the running estimate grows (F20, M1).
        const int Count = 512;
        const int Size = 4096;
        int[] countsBefore = CollectionCounts();
        long heapBefore = GC.GetTotalMemory(forceFullCollection: false);
        long allocatedBefore = GC.GetTotalAllocatedBytes(precise: true);
        var retained = new byte[Count][];
        for (int i = 0; i < Count; i++)
        {
            retained[i] = new byte[Size];
        }
        long heapAfter = GC.GetTotalMemory(forceFullCollection: false);
        long impreciseAfter = GC.GetTotalAllocatedBytes(precise: false);
        long preciseAfter = GC.GetTotalAllocatedBytes(precise: true);
        int[] countsAfter = CollectionCounts();
        GC.KeepAlive(retained);
        return new
        {
            RetainedBytes = (long)Count * Size,
            HeapBefore = heapBefore,
            HeapAfter = heapAfter,
            AllocatedBefore = allocatedBefore,
            ImpreciseAllocatedAfter = impreciseAfter,
            PreciseAllocatedAfter = preciseAfter,
            CountsBefore = countsBefore,
            CountsAfter = countsAfter
        };
    }

    private static int[] CollectionCounts() => [GC.CollectionCount(0), GC.CollectionCount(1), GC.CollectionCount(2)];

    private static object CopyPayload(object value)
    {
        // TraceEvent instances and their payload buffers are reused by the reader.
        return value switch
        {
            null => null,
            string or bool or byte or sbyte or short or ushort or int or uint or long or ulong or float or double => value,
            Enum enumeration => Convert.ToInt64(enumeration, CultureInfo.InvariantCulture),
            byte[] bytes => Convert.ToBase64String(bytes),
            _ => Convert.ToString(value, CultureInfo.InvariantCulture)
        };
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void CreateFinalizableObjects()
    {
        for (int i = 0; i < 256; i++)
        {
            _ = new Finalizable();
        }
    }

    private sealed class Finalizable
    {
        ~Finalizable() { }
    }

    private sealed class Capture
    {
        public int SchemaVersion { get; set; } = 2;
        public int ValidationExitCode { get; set; }
        public string RuntimeVersion { get; set; } = Environment.Version.ToString();
        public string RuntimeDirectory { get; set; } = RuntimeEnvironment.GetRuntimeDirectory();
        public bool ServerGC { get; set; } = GCSettings.IsServerGC;
        public string LatencyMode { get; set; } = GCSettings.LatencyMode.ToString();
        public string[] Modules { get; set; }
        public int EventsLost { get; set; }
        public int[] PreciseQueryCountsBefore { get; set; }
        public int[] PreciseQueryCountsAfter { get; set; }
        public object HeapGrowth { get; set; }
        public string NoGCRegion { get; set; }
        public string FullGCNotification { get; set; }
        public List<object> Events { get; } = new();
        public List<object> Snapshots { get; } = new();
        public List<CounterSample> Counters { get; set; }
        public List<MeasurementSample> Meters { get; } = new();
    }

    private sealed class CounterSample
    {
        public string Name { get; set; }
        public long UtcTicks { get; set; }
        public Dictionary<string, object> Fields { get; set; }
    }

    private sealed class MeasurementSample
    {
        public string Phase { get; set; }
        public string Name { get; set; }
        public string Unit { get; set; }
        public double Value { get; set; }
        public long UtcTicks { get; set; }
        public Dictionary<string, object> Tags { get; set; }
    }

    private sealed class RuntimeCounters : EventListener
    {
        // OnEventSourceCreated can run from the base constructor.
        private List<CounterSample> _samples;

        protected override void OnEventSourceCreated(EventSource source)
        {
            if (source.Name == "System.Runtime")
            {
                EnableEvents(source, EventLevel.Informational, EventKeywords.All,
                    new Dictionary<string, string> { ["EventCounterIntervalSec"] = "1" });
            }
        }

        protected override void OnEventWritten(EventWrittenEventArgs args)
        {
            if (args.EventName == "EventCounters" && args.Payload?[0] is IDictionary<string, object> payload &&
                payload["Name"] is string name &&
                (name.Contains("gc", StringComparison.Ordinal) || name.EndsWith("-size", StringComparison.Ordinal)))
            {
                lock (this)
                {
                    (_samples ??= new()).Add(new CounterSample
                    {
                        Name = name,
                        UtcTicks = DateTime.UtcNow.Ticks,
                        Fields = new Dictionary<string, object>(payload)
                    });
                }
            }
        }

        internal List<CounterSample> Snapshot()
        {
            lock (this)
            {
                return _samples is null ? new() : new(_samples);
            }
        }
    }
}
