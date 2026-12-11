// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Linq;
using Microsoft.Diagnostics.DataContractReader.Contracts;
using Microsoft.Diagnostics.DataContractReader.Legacy;
using Microsoft.Diagnostics.DataContractReader.TestInfrastructure;
using Moq;
using Xunit;

namespace Microsoft.Diagnostics.DataContractReader.Tests;

public unsafe class GCSatoriTests
{
    private const int PageBits = 30;
    private const int RegionBits = 21;
    private const ulong Granule = 1UL << RegionBits;

    private const ulong HeapAddress = 0x1000_0000;
    private const ulong GCInstanceAddress = 0x1000_1000;
    private const ulong GCInstanceGlobalAddress = 0x1000_2000;
    private const ulong RegionMapAddress = 0x1000_3000;
    private const ulong MaxGenerationAddress = 0x1000_4000;
    private const ulong StructureInvalidCountAddress = 0x1000_4010;
    private const ulong ThreadAddress = 0x1000_5000;
    private const ulong FinalizationQueueData = 0x1000_6000;
    private const ulong FinalizableTrackerChunk = 0x1000_7000;
    private const ulong FrozenSegment = 0x1000_8000;
    private const ulong FrozenMemory = 0x1000_9000;

    private const ulong PageAddress = 1UL << PageBits;
    private const ulong RegionA = PageAddress + 1 * Granule;
    private const ulong RegionB = PageAddress + 2 * Granule; // huge region, 2 granules
    private const ulong RegionC = PageAddress + 5 * Granule; // free region
    private const ulong RegionD = PageAddress + 6 * Granule; // corrupted region
    private const ulong PageEnd = PageAddress + 8 * Granule;
    private const ulong FreeRegionCommitted = 0x10000;

    private const ulong PlainMT = 0x2000_0000;
    private const ulong ShortArrayMT = 0x2000_0100;
    private const ulong FreeMT = 0x2000_0200;
    private const ulong ByteArrayMT = 0x2000_0300;
    private const ulong BadMT = 0x2000_0400;

    private sealed class SatoriHeapLayout
    {
        public ulong FirstObjectOffset;
        public ulong[] RegionAObjects = [];
        public ulong[] RegionASizes = [];
        public ulong[] RegionAMethodTables = [];
        public ulong ThreadAllocPtr;
        public ulong ThreadAllocLimit;
        public ulong RegionAAllocEnd;
    public ulong SharedAllocPtr;
    public ulong SharedAllocLimit;
        public ulong HugeObjectSize;
    }

    private static (Target Target, SatoriHeapLayout Layout) CreateTarget(
        MockTarget.Architecture arch,
        bool finalizerData = false,
        bool outOfMemoryData = false,
        bool changeOomSequence = false,
        bool frozen = false)
    {
        TargetTestHelpers helpers = new(arch);
        ulong p = (ulong)helpers.PointerSize;
        SatoriHeapLayout layout = new() { FirstObjectOffset = 9 * p };

        var builder = new TestPlaceholderTarget.Builder(arch);
        MockMemorySpace.Builder mem = builder.MemoryBuilder;

        void AddFragment(ulong address, int size, Action<Span<byte>> write, string name)
        {
            byte[] data = new byte[size];
            write(data);
            mem.AddHeapFragment(new MockMemorySpace.HeapFragment { Address = address, Data = data, Name = name });
        }

        Span<byte> Slot(Span<byte> data, ulong offset) => data.Slice((int)offset, helpers.PointerSize);

        // Heap: UsedMapLength, PageMap[0], PageMap[1], and the embedded finalization queue.
        AddFragment(HeapAddress, 0x200, d =>
        {
            helpers.WritePointer(Slot(d, 0), 2);
            helpers.WritePointer(Slot(d, 2 * p), PageAddress);
            helpers.WritePointer(Slot(d, 0x100), finalizerData ? 1UL : 0UL);
            helpers.WritePointer(Slot(d, 0x100 + p), 0);
            helpers.WritePointer(Slot(d, 0x100 + 2 * p), 1);
            helpers.WritePointer(Slot(d, 0x100 + 3 * p), FinalizationQueueData);
            if (outOfMemoryData)
            {
                helpers.Write(d.Slice(0x140, sizeof(uint)), 2u);
                helpers.Write(d.Slice(0x144, sizeof(uint)), 1u);
                helpers.Write(d.Slice(0x148, sizeof(uint)), 1u);
                helpers.Write(d.Slice(0x14C, sizeof(uint)), 1u);
                helpers.WritePointer(Slot(d, 0x150), 12345);
                helpers.WritePointer(Slot(d, 0x150 + p), 7);
                helpers.WritePointer(Slot(d, 0x150 + 2 * p), 0xABC);
            }
        }, "SatoriHeap");
        AddFragment(GCInstanceAddress, 2 * helpers.PointerSize, d =>
        {
            helpers.WritePointer(Slot(d, 0), HeapAddress);
            helpers.WritePointer(Slot(d, p), frozen ? FrozenSegment : 0);
        }, "SatoriGC");
        if (frozen)
        {
            AddFragment(FrozenSegment, 4 * helpers.PointerSize, d =>
            {
                helpers.WritePointer(Slot(d, p), FrozenMemory + p);
                helpers.WritePointer(Slot(d, 2 * p), FrozenMemory + 7 * p);
                helpers.WritePointer(Slot(d, 3 * p), FrozenMemory + 4096);
            }, "SatoriFrozenSegment");
            AddFragment(FrozenMemory, 7 * helpers.PointerSize, d =>
            {
                helpers.WritePointer(Slot(d, p), PlainMT);
                helpers.WritePointer(Slot(d, 4 * p), PlainMT);
            }, "FrozenObjects");
        }
        AddFragment(GCInstanceGlobalAddress, helpers.PointerSize, d => helpers.WritePointer(d, GCInstanceAddress), "g_theGCHeap");
        AddFragment(RegionMapAddress, 8, d => new byte[] { 0, 1, 1, 2, 0, 1, 1, 0 }.CopyTo(d), "RegionMap");
        AddFragment(MaxGenerationAddress, sizeof(uint), d => helpers.Write(d, 2u), "MaxGeneration");
        AddFragment(StructureInvalidCountAddress, sizeof(int), d => helpers.Write(d, 0), "StructureInvalidCount");

        AddFragment(PageAddress, 3 * helpers.PointerSize, d =>
        {
            helpers.WritePointer(Slot(d, 0), PageEnd);
            helpers.WritePointer(Slot(d, p), RegionA);
            helpers.WritePointer(Slot(d, 2 * p), RegionMapAddress);
        }, "SatoriPage");

        void WriteRegionHeader(Span<byte> d, int generation, ulong end, ulong allocStart, ulong allocEnd, ulong committed, int unfinishedAllocations, ulong trackers = 0)
        {
            helpers.Write(d.Slice(0, sizeof(int)), generation);
            helpers.WritePointer(Slot(d, p), end);
            helpers.WritePointer(Slot(d, 2 * p), allocStart);
            helpers.WritePointer(Slot(d, 3 * p), allocEnd);
            helpers.WritePointer(Slot(d, 4 * p), committed);
            helpers.Write(d.Slice((int)(6 * p), sizeof(int)), unfinishedAllocations);
            helpers.WritePointer(Slot(d, 7 * p), trackers);
            helpers.Write(d.Slice((int)(8 * p), sizeof(int)), 0);
        }

        void WriteObject(Span<byte> regionData, ulong regionAddress, ulong objectAddress, ulong mt, uint? numComponents)
        {
            ulong offset = objectAddress - regionAddress;
            helpers.WritePointer(Slot(regionData, offset), mt);
            if (numComponents is uint n)
                helpers.Write(regionData.Slice((int)(offset + p), sizeof(uint)), n);
        }

        ulong Align(ulong size) => (size + p - 1) & ~(p - 1);

        // Region A: plain object, short[5], free object, thread allocation context, region allocation window,
        // plain object, a context allocating from the shared region followed by its unformatted MIN_FREE_SIZE
        // reserve, and a free object that fills the rest of the granule.
        ulong o1 = RegionA + layout.FirstObjectOffset;
        ulong o2 = o1 + 3 * p;
        ulong o3 = o2 + Align(3 * p + 2 * 5);
        ulong threadAllocPtr = o3 + Align(3 * p + 4);
        ulong threadAllocLimit = threadAllocPtr + 0x100;
        ulong allocEnd = threadAllocLimit + 0x100;
        ulong o4 = allocEnd;
        ulong sharedAllocPtr = o4 + 3 * p;
        ulong sharedAllocLimit = sharedAllocPtr + 0x40;
        ulong o5 = sharedAllocLimit + 3 * p;
        ulong o5Size = RegionA + Granule - o5;
        layout.RegionAObjects = [o1, o2, o3, o4, o5];
        layout.RegionASizes = [3 * p, Align(3 * p + 2 * 5), Align(3 * p + 4), 3 * p, o5Size];
        layout.RegionAMethodTables = [PlainMT, ShortArrayMT, FreeMT, PlainMT, FreeMT];
        layout.ThreadAllocPtr = threadAllocPtr;
        layout.ThreadAllocLimit = threadAllocLimit;
        layout.RegionAAllocEnd = allocEnd;
        layout.SharedAllocPtr = sharedAllocPtr;
        layout.SharedAllocLimit = sharedAllocLimit;

        AddFragment(RegionA, 0x1000, d =>
        {
            WriteRegionHeader(d, 1, RegionA + Granule, threadAllocLimit, allocEnd, RegionA + Granule, 0,
                finalizerData ? FinalizableTrackerChunk : 0);
            WriteObject(d, RegionA, o1, PlainMT, null);
            WriteObject(d, RegionA, o2, ShortArrayMT, 5);
            WriteObject(d, RegionA, o3, FreeMT, 4);
            WriteObject(d, RegionA, o4, PlainMT, null);
            WriteObject(d, RegionA, o5, FreeMT, (uint)(o5Size - 3 * p));
        }, "RegionA");

        // Region B: a huge byte array spanning two granules, with an unfinished allocation.
        ulong hugeObject = RegionB + layout.FirstObjectOffset;
        layout.HugeObjectSize = RegionB + 2 * Granule - hugeObject;
        AddFragment(RegionB, 0x100, d =>
        {
            WriteRegionHeader(d, 2, RegionB + 2 * Granule, 0, 0, RegionB + 2 * Granule, 1);
            WriteObject(d, RegionB, hugeObject, ByteArrayMT, (uint)(layout.HugeObjectSize - 3 * p));
        }, "RegionB");

        AddFragment(RegionC, 0x100, d => WriteRegionHeader(d, -1, RegionC + Granule, 0, 0, RegionC + FreeRegionCommitted, 0), "RegionC");

        AddFragment(RegionD, 0x100, d =>
        {
            WriteRegionHeader(d, 0, RegionD + Granule, 0, 0, RegionD + Granule, 0);
            WriteObject(d, RegionD, RegionD + layout.FirstObjectOffset, BadMT, null);
        }, "RegionD");

        AddFragment(FinalizationQueueData, 4 * (int)p, d =>
        {
            if (finalizerData)
            {
                helpers.WritePointer(Slot(d, 0), layout.RegionAObjects[1]);
                helpers.WritePointer(Slot(d, p), 1);
            }
        }, "FinalizationQueueData");
        AddFragment(FinalizableTrackerChunk, (int)(2 * p + 4 * p), d =>
        {
            if (finalizerData)
            {
                helpers.WritePointer(Slot(d, 0), 1);
                helpers.WritePointer(Slot(d, p), 0);
                helpers.WritePointer(Slot(d, 2 * p), layout.RegionAObjects[0]);
            }
        }, "FinalizableTrackerChunk");
        AddFragment(PlainMT, sizeof(uint), d => helpers.Write(d, 0u), "PlainMethodTable");
        AddFragment(ShortArrayMT, sizeof(uint), d => helpers.Write(d, 1u), "CriticalMethodTable");

        Target.TypeInfo Type(params (string Name, ulong Offset)[] fields) => new()
        {
            Fields = fields.ToDictionary(f => f.Name, f => new Target.FieldInfo { Offset = (int)f.Offset }),
        };

        builder.AddTypes(new Dictionary<DataType, Target.TypeInfo>
        {
            [DataType.SatoriGC] = Type(("Heap", 0), ("FrozenSegments", p)),
            [DataType.SatoriFrozenSegment] = Type(("Next", 0), ("Start", p), ("Allocated", 2 * p), ("Committed", 3 * p)),
            [DataType.SatoriHeap] = Type(("UsedMapLength", 0), ("FinalizationQueue", 0x100), ("OutOfMemoryInfo", 0x140)),
            [DataType.SatoriOutOfMemoryInfo] = Type(
                ("Sequence", 0), ("Reason", 4), ("Flags", 8), ("DetailCount", 12),
                ("RequestedSize", 16), ("GcCount", 16 + p), ("Details", 16 + 2 * p)),
            [DataType.SatoriPage] = Type(("End", 0), ("FirstRegion", p), ("RegionMap", 2 * p)),
            [DataType.SatoriRegion] = Type(
                ("Generation", 0), ("End", p), ("AllocStart", 2 * p), ("AllocEnd", 3 * p), ("Committed", 4 * p),
                ("LocalBitmap", 5 * p), ("UnfinishedAllocationCount", 6 * p), ("FinalizableTrackers", 7 * p),
                ("FinalizableTrackersLock", 8 * p), ("FirstObject", 9 * p)),
            [DataType.SatoriWorkChunk] = Type(("Top", 0), ("Next", p), ("Data", 2 * p)),
            [DataType.SatoriFinalizationQueue] = Type(("Enqueue", 0), ("Dequeue", p), ("SizeMask", 2 * p), ("Data", 3 * p)),
            [DataType.SatoriFinalizationEntry] = new()
            {
                Size = (uint)(2 * p),
                Fields = new Dictionary<string, Target.FieldInfo>
                {
                    ["Value"] = new() { Offset = 0 },
                    ["Version"] = new() { Offset = (int)p },
                },
            },
            [DataType.MethodTable] = Type(("MTFlags", 0)),
            [DataType.Object] = Type(("m_pMethTab", 0)),
            [DataType.Array] = Type(("m_NumComponents", p)),
            [DataType.String] = Type(("m_StringLength", p), ("m_FirstChar", p + 4)),
        });

        builder.AddGlobals(
            (nameof(Constants.Globals.SatoriPageBits), PageBits),
            (nameof(Constants.Globals.SatoriRegionBits), RegionBits),
            (nameof(Constants.Globals.SatoriMinFreeSize), 3 * p),
            (nameof(Constants.Globals.SatoriHeapPageMapOffset), p),
            (nameof(Constants.Globals.SatoriGCInstance), GCInstanceGlobalAddress),
            (nameof(Constants.Globals.SatoriWorkChunkCapacity), 4),
            (nameof(Constants.Globals.MethodTableHasCriticalFinalizerFlag), 1),
            (nameof(Constants.Globals.MaxGeneration), MaxGenerationAddress),
            (nameof(Constants.Globals.StructureInvalidCount), StructureInvalidCountAddress),
            (nameof(Constants.Globals.ObjectToMethodTableUnmask), 0),
            (nameof(Constants.Globals.HandlesPerBlock), 64),
            (nameof(Constants.Globals.BlockInvalid), 0xFF),
            (nameof(Constants.Globals.DebugDestroyedHandleValue), 0),
            (nameof(Constants.Globals.HandleMaxInternalTypes), 12),
            (nameof(Constants.Globals.HandleSegmentSize), 0x10000));
        builder.AddGlobalStrings((nameof(Constants.Globals.GCIdentifiers), GCIdentifiers.Satori));

        builder.AddMockContract(CreateRuntimeTypeSystem(p));
        builder.AddMockContract(CreateThreads((threadAllocPtr, threadAllocLimit), (sharedAllocPtr, sharedAllocLimit)));
        builder.AddContract<IGC>("satori1");

        if (changeOomSequence)
        {
            var memory = mem.GetMemoryContext();
            int sequenceReads = 0;
            builder.UseReader((address, buffer) =>
            {
                int result = memory.ReadFromTarget(address, buffer);
                if (result >= 0 && address == HeapAddress + 0x140 && ++sequenceReads == 2)
                    helpers.Write(buffer, 4u);
                return result;
            });
        }
        return (builder.Build(), layout);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void WalksExternalFrozenObjectsAndCapturesOnlyTheirPublishedExtent(MockTarget.Architecture arch)
    {
        Target target = CreateTarget(arch, frozen: true).Target;
        IGC gc = target.Contracts.GC;
        ulong p = (ulong)target.PointerSize;
        GCHeapRange range = Assert.Single(gc.EnumerateHeapRanges(), r => r.Kind == GCHeapRangeKind.NonGC);
        Assert.Equal(new[] { FrozenMemory + p, FrozenMemory + 4 * p },
            gc.EnumerateObjects(range, TargetPointer.Null).Select(o => o.Address.Value));
        Assert.True(gc.TryFindContainingObject(FrozenMemory + 4 * p + 1, out GCHeapObject obj));
        Assert.Equal(FrozenMemory + 4 * p, obj.Address.Value);
        Assert.False(gc.TryFindContainingObject(FrozenMemory + 7 * p, out _));
        TargetSpan captured = Assert.Single(gc.EnumerateHeapCaptureRegions(), span => span.Address.Value == FrozenMemory);
        Assert.Equal(6 * p, captured.Size);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void RejectsOomRecordIfSequenceChangesDuringRead(MockTarget.Architecture arch)
    {
        IGC gc = CreateTarget(arch, outOfMemoryData: true, changeOomSequence: true).Target.Contracts.GC;
        Assert.False(gc.TryGetOutOfMemoryInfo(out _));
        Assert.True(gc.TryGetOutOfMemoryInfo(out _));
    }

    private static Mock<IRuntimeTypeSystem> CreateRuntimeTypeSystem(ulong pointerSize)
    {
        Mock<IRuntimeTypeSystem> rts = new();
        void AddType(ulong mt, uint componentSize, bool isArray = false, bool isFree = false)
        {
            ITypeHandle handle = new Mock<ITypeHandle>().Object;
            rts.Setup(r => r.GetTypeHandle(new TargetPointer(mt))).Returns(handle);
            rts.Setup(r => r.GetBaseSize(handle)).Returns((uint)(3 * pointerSize));
            rts.Setup(r => r.GetComponentSize(handle)).Returns(componentSize);
            uint rank = 1;
            rts.Setup(r => r.IsArray(handle, out rank)).Returns(isArray);
            rts.Setup(r => r.IsFreeObjectMethodTable(handle)).Returns(isFree);
        }

        AddType(PlainMT, 0);
        AddType(ShortArrayMT, 2, isArray: true);
        AddType(ByteArrayMT, 1, isArray: true);
        AddType(FreeMT, 1, isFree: true);
        rts.Setup(r => r.GetTypeHandle(new TargetPointer(BadMT))).Throws(new InvalidOperationException());
        rts.Setup(r => r.GetWellKnownMethodTable(WellKnownMethodTable.Free)).Returns(new TargetPointer(FreeMT));
        return rts;
    }

    private static Mock<IThread> CreateThreads(params (ulong AllocPtr, ulong AllocLimit)[] contexts)
    {
        Mock<IThread> thread = new();
        thread.Setup(t => t.GetThreadStoreData()).Returns(new ThreadStoreData(contexts.Length, ThreadAddress, TargetPointer.Null, TargetPointer.Null));
        for (int i = 0; i < contexts.Length; i++)
        {
            ulong address = ThreadAddress + (ulong)i * 0x100;
            ulong next = i + 1 < contexts.Length ? address + 0x100 : 0;
            (ulong allocPtr, ulong allocLimit) = contexts[i];
            thread.Setup(t => t.GetThreadData(address)).Returns(CreateThreadData(address, next, allocPtr, allocLimit));
        }

        return thread;
    }

    private static ThreadData CreateThreadData(ulong address, ulong next, ulong allocPtr, ulong allocLimit)
        => new ThreadData(
            ThreadAddress: address,
            Id: 1,
            OSId: new TargetNUInt(1234),
            State: default,
            PreemptiveGCDisabled: false,
            AllocContextPointer: allocPtr,
            AllocContextLimit: allocLimit,
            Frame: TargetPointer.Null,
            FirstNestedException: TargetPointer.Null,
            ExposedObjectHandle: TargetPointer.Null,
            LastThrownObjectHandle: TargetPointer.Null,
            CurrentCustomDebuggerNotificationHandle: TargetPointer.Null,
            LastThrownObjectIsUnhandled: false,
            HasUnhandledException: false,
            NextThread: next,
            ThreadHandle: TargetPointer.Null,
            IsInteropDebuggingHijacked: false,
            DebuggerFilterContext: TargetPointer.Null,
            GCFrame: TargetPointer.Null,
            IsExceptionInProgress: false,
            OSExceptionRecord: TargetPointer.Null,
            OSExceptionContextRecord: TargetPointer.Null);

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void GeneralInfo(MockTarget.Architecture arch)
    {
        (Target target, _) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;

        Assert.Equal(GCHeapModel.Ranges, gc.GetHeapModel());
        Assert.Equal([GCIdentifiers.Satori], gc.GetGCIdentifiers());
        Assert.Equal(1u, gc.GetGCHeapCount());
        Assert.Equal(2u, gc.GetMaxGeneration());
        Assert.True(gc.GetGCStructuresValid());
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void EnumeratesRegisteredAndReadyFinalizableObjects(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch, finalizerData: true);

        GCFinalizableObject[] finalizableObjects = target.Contracts.GC.EnumerateFinalizableObjects().ToArray();

        GCFinalizableObject registered = Assert.Single(finalizableObjects, item => item.State == GCFinalizableObjectState.Registered);
        Assert.Equal(layout.RegionAObjects[0], registered.Address.Value);
        Assert.Equal(TargetPointer.Null, registered.RootAddress);
        Assert.Equal(1, registered.Generation);
        Assert.Equal(GCFinalizableObjectFlags.None, registered.Flags);

        GCFinalizableObject ready = Assert.Single(finalizableObjects, item => item.State == GCFinalizableObjectState.Ready);
        Assert.Equal(layout.RegionAObjects[1], ready.Address.Value);
        Assert.Equal(FinalizationQueueData, ready.RootAddress.Value);
        Assert.Equal(1, ready.Generation);
        Assert.Equal(GCFinalizableObjectFlags.Critical, ready.Flags);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void ReadsOutOfMemoryInfo(MockTarget.Architecture arch)
    {
        Target target = CreateTarget(arch, outOfMemoryData: true).Target;
        IGC gc = target.Contracts.GC;

        Assert.True(gc.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info));
        Assert.Equal("Satori could not satisfy the allocation request.", info.Reason);
        Assert.Equal(12345UL, info.RequestedSize);
        Assert.Equal(7UL, info.GCIndex);
        Assert.True(info.IsLargeObject);
        Assert.False(info.IsPinnedObject);
        Assert.Equal(new GCOutOfMemoryDetail("Committed heap bytes", 0xABC), Assert.Single(info.Details));

        ISOSGCHeapWalk heapWalk = new SOSDacImpl(target, legacyObj: null, new());
        SOSGCOutOfMemoryInfo sosInfo;
        Assert.Equal(HResults.S_OK, heapWalk.GetOutOfMemoryInfo(&sosInfo));
        char* reason = sosInfo.Reason;
        char* detailNames = sosInfo.DetailNames;
        ulong* detailValues = sosInfo.DetailValues;
        Assert.Equal(info.Reason, new string(reason));
        Assert.Equal(info.RequestedSize, sosInfo.RequestedSize);
        Assert.Equal(info.GCIndex, sosInfo.GCIndex);
        Assert.Equal(1u, sosInfo.Flags);
        Assert.Equal(1u, sosInfo.DetailCount);
        Assert.Equal(info.Details[0].Name, new string(detailNames));
        Assert.Equal(info.Details[0].Value, detailValues[0]);

        Assert.False(CreateTarget(arch).Target.Contracts.GC.TryGetOutOfMemoryInfo(out _));
        Target noRecordTarget = CreateTarget(arch).Target;
        ISOSGCHeapWalk noRecordHeapWalk = new SOSDacImpl(noRecordTarget, legacyObj: null, new());
        Assert.Equal(HResults.S_FALSE, noRecordHeapWalk.GetOutOfMemoryInfo(&sosInfo));
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void EnumerateHeapRanges_SkipsFreeRegions(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;

        GCHeapRange[] ranges = gc.EnumerateHeapRanges().ToArray();

        Assert.Equal(
        [
            new GCHeapRange(RegionA + layout.FirstObjectOffset, RegionA + Granule, GCHeapRangeKind.Normal, 1, GCHeapRangeFlags.None),
            new GCHeapRange(RegionB + layout.FirstObjectOffset, RegionB + 2 * Granule, GCHeapRangeKind.Normal, 2, GCHeapRangeFlags.Partial),
            new GCHeapRange(RegionD + layout.FirstObjectOffset, RegionD + Granule, GCHeapRangeKind.Normal, 0, GCHeapRangeFlags.None),
        ], ranges);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void EnumerateObjects_SkipsAllocationGaps(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;
        GCHeapRange range = gc.EnumerateHeapRanges().First();

        GCHeapObject[] objects = gc.EnumerateObjects(range, TargetPointer.Null).ToArray();

        GCHeapObject[] expected = layout.RegionAObjects
            .Select((address, i) => new GCHeapObject(address, layout.RegionAMethodTables[i], layout.RegionASizes[i]))
            .ToArray();
        Assert.Equal(expected, objects);

        GCHeapObject[] resumed = gc.EnumerateObjects(range, layout.RegionAObjects[1]).ToArray();
        Assert.Equal(expected.Skip(1), resumed);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void EnumerateObjects_HugeRegionHasSingleObject(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;
        GCHeapRange range = gc.EnumerateHeapRanges().ElementAt(1);

        GCHeapObject obj = Assert.Single(gc.EnumerateObjects(range, TargetPointer.Null));

        Assert.Equal(new GCHeapObject(RegionB + layout.FirstObjectOffset, ByteArrayMT, layout.HugeObjectSize), obj);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void EnumerateObjects_StopsAtInvalidObject(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;
        GCHeapRange range = gc.EnumerateHeapRanges().ElementAt(2);

        GCHeapObject obj = Assert.Single(gc.EnumerateObjects(range, TargetPointer.Null));

        Assert.False(obj.IsValid);
        Assert.Equal(RegionD + layout.FirstObjectOffset, obj.Address.Value);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void GetGCFreeRegions_ReturnsFreeRegions(MockTarget.Architecture arch)
    {
        (Target target, _) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;

        GCMemoryRegionData region = Assert.Single(gc.GetGCFreeRegions());

        Assert.Equal(RegionC, region.Start.Value);
        Assert.Equal(FreeRegionCommitted, region.Size);
        Assert.Equal((ulong)FreeRegionKind.FreeRegion, region.ExtraData);
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void TryFindContainingObject(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        IGC gc = target.Contracts.GC;

        Assert.True(gc.TryFindContainingObject(layout.RegionAObjects[1] + 8, out GCHeapObject obj));
        Assert.Equal(layout.RegionAObjects[1], obj.Address.Value);
        Assert.Equal(ShortArrayMT, obj.MethodTable.Value);

        // The second granule of a huge region is resolved through the region map.
        Assert.True(gc.TryFindContainingObject(RegionB + Granule + 0x100, out obj));
        Assert.Equal(RegionB + layout.FirstObjectOffset, obj.Address.Value);

        Assert.True(gc.TryGetHeapRange(RegionB + Granule + 0x100, out GCHeapRange range));
        Assert.Equal(RegionB + layout.FirstObjectOffset, range.Start.Value);

        // Free objects, allocation gaps, free regions and addresses without a region contain no object.
        Assert.False(gc.TryFindContainingObject(layout.RegionAObjects[2] + 8, out _));
        Assert.False(gc.TryFindContainingObject(layout.ThreadAllocPtr + 8, out _));
        Assert.False(gc.TryFindContainingObject(layout.ThreadAllocLimit + 8, out _));
        Assert.False(gc.TryFindContainingObject(layout.SharedAllocPtr + 8, out _));
        Assert.False(gc.TryFindContainingObject(layout.SharedAllocLimit + 8, out _));
        Assert.False(gc.TryFindContainingObject(RegionC + 0x100, out _));
        Assert.False(gc.TryFindContainingObject(PageAddress + 4 * Granule, out _));
        Assert.False(gc.TryFindContainingObject(PageEnd + 0x100, out _));
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void SOSGCHeapWalk_EnumeratesRangesAndObjectsInBatches(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        ISOSGCHeapWalk heapWalk = new SOSDacImpl(target, legacyObj: null, new());

        SOSGCHeapInfo info;
        Assert.Equal(HResults.S_OK, heapWalk.GetHeapInfo(&info));
        Assert.Equal((uint)GCHeapModel.Ranges, info.HeapModel);
        Assert.Equal(2u, info.MaxGeneration);
        Assert.Equal(1u, info.HeapCount);

        uint needed;
        Assert.Equal(HResults.S_OK, heapWalk.GetHeapRanges(0, null, &needed));
        Assert.Equal(3u, needed);
        SOSGCHeapRange[] ranges = new SOSGCHeapRange[needed];
        fixed (SOSGCHeapRange* pRanges = ranges)
            Assert.Equal(HResults.S_OK, heapWalk.GetHeapRanges(needed, pRanges, &needed));
        Assert.Equal(RegionA + layout.FirstObjectOffset, ranges[0].Start.Value);
        Assert.Equal(1, ranges[0].Generation);
        Assert.Equal((uint)GCHeapRangeFlags.Partial, ranges[1].Flags);

        List<ulong> addresses = new();
        ulong startAt = 0;
        int hr;
        SOSGCHeapObject[] batch = new SOSGCHeapObject[2];
        do
        {
            uint fetched;
            fixed (SOSGCHeapObject* pBatch = batch)
                hr = heapWalk.GetHeapRangeObjects(ranges[0].Start, startAt, (uint)batch.Length, pBatch, &fetched);
            Assert.True(hr == HResults.S_OK || hr == HResults.S_FALSE);
            for (int i = 0; i < fetched; i++)
            {
                addresses.Add(batch[i].Address);
                startAt = batch[i].Address + batch[i].Size;
            }
        }
        while (hr == HResults.S_OK);
        Assert.Equal(layout.RegionAObjects, addresses);

        SOSGCHeapObject obj;
        Assert.Equal(HResults.S_OK, heapWalk.FindContainingObject(layout.RegionAObjects[1] + 8, &obj));
        Assert.Equal(layout.RegionAObjects[1], obj.Address.Value);
        Assert.Equal(HResults.S_FALSE, heapWalk.FindContainingObject(layout.RegionAObjects[2] + 8, &obj));

        SOSGCHeapRange range;
        Assert.Equal(HResults.S_OK, heapWalk.GetHeapRange(RegionB + Granule, &range));
        Assert.Equal(RegionB + layout.FirstObjectOffset, range.Start.Value);
        Assert.Equal(HResults.S_FALSE, heapWalk.GetHeapRange(RegionC + 0x100, &range));
    }

    [Theory]
    [ClassData(typeof(MockTarget.StdArch))]
    public void DacDbiHeapWalk_ReportsLiveObjectsAndCorruption(MockTarget.Architecture arch)
    {
        (Target target, SatoriHeapLayout layout) = CreateTarget(arch);
        DacDbiImpl dacDbi = new(target, legacyObj: null, new());

        nuint handle;
        Assert.Equal(HResults.S_OK, dacDbi.CreateHeapWalk(&handle));
        COR_HEAPOBJECT[] objects = new COR_HEAPOBJECT[16];
        uint fetched;
        int hr;
        fixed (COR_HEAPOBJECT* pObjects = objects)
            hr = dacDbi.WalkHeap(handle, (uint)objects.Length, pObjects, &fetched);

        // Free objects are skipped and the unparseable region ends the batch with E_FAIL.
        Assert.Equal(HResults.E_FAIL, hr);
        ulong[] expected = [layout.RegionAObjects[0], layout.RegionAObjects[1], layout.RegionAObjects[3], RegionB + layout.FirstObjectOffset];
        Assert.Equal(expected, objects.Take((int)fetched).Select(o => o.address));
        Assert.Equal(layout.HugeObjectSize, objects[3].size);

        fixed (COR_HEAPOBJECT* pObjects = objects)
            hr = dacDbi.WalkHeap(handle, (uint)objects.Length, pObjects, &fetched);
        Assert.Equal(HResults.S_FALSE, hr);
        Assert.Equal(0u, fetched);
        Assert.Equal(HResults.S_OK, dacDbi.DeleteHeapWalk(handle));
    }
}
