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

public unsafe class GCLxrTests
{
    private const ulong Heap = 0x10000;
    private const ulong Global = 0x11000;
    private const ulong Mutator = 0x12000;
    private const ulong Context = 0x13000;
    private const ulong SpanData = 0x14000;
    private const ulong LargeSpan = 0x15000;
    private const ulong Arena = 0x100000;
    private const ulong Large = 0x120000;
    private const ulong Frozen = 0x140000;
    private const int RegistryOffset = 280;
    private const ulong RegisteredValues = 0x16000;
    private const ulong ReadyValues = 0x17000;
    private const ulong CriticalReadyValues = 0x18000;
    private const ulong NewChunk = 0x19000;
    private const ulong ReleasedChunk = 0x1A000;
    private const ulong PlainMT = 0x30000;
    private const ulong ArrayMT = 0x30100;
    private const ulong CountBase = 0x200000;
    private const ulong StartBase = 0x300000;
    private const ulong StraddleBase = 0x400000;
    private static readonly ulong[] ObjectHeaders = [0, 0x800, 0x1000, 0x2000, 0x3000, 0x4000, 0x5000, 0x6000];

    private static Target CreateTarget(
        bool walk,
        bool invalid = false,
        bool badObject = false,
        bool cyclic = false,
        bool updatingLargeSpan = false,
        bool finalizerData = false,
        bool zeroFinalizerEntry = false,
        uint outOfMemoryReason = 0,
        bool changeOomSequence = false,
        bool frozen = false)
    {
        MockTarget.Architecture arch = new() { Is64Bit = true, IsLittleEndian = true };
        TargetTestHelpers helpers = new(arch);
        TestPlaceholderTarget.Builder builder = new(arch);
        Target.TypeInfo Type(string[] fields, uint? size = null) => new()
        {
            Size = size,
            Fields = fields.Select((f, i) => (f, i)).ToDictionary(x => x.f, x => new Target.FieldInfo { Offset = x.i * 8 }),
        };
        builder.AddTypes(new Dictionary<DataType, Target.TypeInfo>
        {
            [DataType.LxrHeap] = new() { Fields = new Dictionary<string, Target.FieldInfo>
                {
                    ["Engine"] = new() { Offset = 0 },
                    ["InGC"] = new() { Offset = 256 },
                    ["FinalizerRegistry"] = new() { Offset = 280 },
                    ["OutOfMemoryInfo"] = new() { Offset = 320 },
                    ["FrozenSegments"] = new() { Offset = 512 },
                } },
            [DataType.LxrFrozenSegment] = Type(["State", "Start", "Allocated", "Committed"], 32),
            [DataType.LxrOutOfMemoryInfo] = new()
            {
                Size = 96,
                Fields = new Dictionary<string, Target.FieldInfo>
                {
                    ["Sequence"] = new() { Offset = 0 },
                    ["Reason"] = new() { Offset = 4 },
                    ["Flags"] = new() { Offset = 8 },
                    ["DetailCount"] = new() { Offset = 12 },
                    ["RequestedSize"] = new() { Offset = 16 },
                    ["GcCount"] = new() { Offset = 24 },
                    ["Details"] = new() { Offset = 32 },
                },
            },
            [DataType.LxrFinalizerRegistry] = new()
            {
                Fields = new Dictionary<string, Target.FieldInfo>
                {
                    ["New"] = new() { Offset = 0 }, ["Released"] = new() { Offset = 16 },
                    ["Entries"] = new() { Offset = 32 }, ["Ready"] = new() { Offset = 56 },
                    ["ReadyHead"] = new() { Offset = 104 },
                },
            },
            [DataType.LxrAppendList] = Type(["Head", "Chunks"], 16),
            [DataType.LxrAppendChunk] = Type(["Next", "Count", "Entries"]),
            [DataType.LxrWordArray] = Type(["Data", "Size", "Capacity"], 24),
            [DataType.LxrEngine] = Type(["Arena", "ImmixCapacity", "Phase", "Counts", "Starts", "Straddles",
                "PinnedCursor", "Mutators", "MutatorCount", "ForwardingMask", "YoungSpans", "DetachedSpans", "LargeSpans", "PinnedStart"]),
            [DataType.LxrMetadata] = Type(["Base", "LogBytes", "LogBits"]),
            [DataType.LxrMutator] = Type(["State", "Context", "SpanStart", "PublishedLimit", "Cursor", "OverflowStart", "OverflowCursor", "Spans"], 80),
            [DataType.LxrSpanList] = Type(["Data", "Count"]),
            [DataType.LxrSpan] = Type(["Start", "End"], 16),
            [DataType.LxrLargeSpan] = Type(["Version", "State", "Object", "ObjectBytes", "Next", "PageStart", "PageCount"]),
            [DataType.Object] = Type(["m_pMethTab"]),
            [DataType.Array] = Type(["unused", "m_NumComponents"]),
            [DataType.String] = Type(["unused", "m_StringLength", "m_FirstChar"]),
            [DataType.GCAllocContext] = Type(["Pointer", "Limit"]),
        });

        void Fragment(ulong address, byte[] bytes) => builder.MemoryBuilder.AddHeapFragment(new()
            { Address = address, Data = bytes, Name = $"LXR {address:x}" });
        void Slots(ulong address, params ulong[] values)
        {
            byte[] data = new byte[values.Length * 8];
            for (int i = 0; i < values.Length; i++)
                helpers.WritePointer(data.AsSpan(i * 8, 8), values[i]);
            Fragment(address, data);
        }
        byte[] heap = new byte[frozen ? 576 : 512];
        void Set(int offset, ulong value) => helpers.WritePointer(heap.AsSpan(offset, 8), value);
        Set(0, Arena);
        Set(8, 0x10000);
        Set(16, 1);
        // Inline accessor descriptors are placed at offsets 128, 160, 192, respectively.
        Set(24, 0); Set(32, 0); Set(40, 0);
        Set(48, Arena + 0x4000 + 24);
        Set(56, Mutator);
        Set(64, 1);
        Set(72, 0xC0000000);
        // Inline span lists at offsets 80 and 96.
        Set(80, SpanData); Set(88, 1);
        Set(96, SpanData + 16); Set(104, 1);
        Set(112, LargeSpan);
        Set(120, Arena + 0x4000);
        Set(RegistryOffset, finalizerData ? NewChunk : 0);
        Set(RegistryOffset + 8, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 16, finalizerData ? ReleasedChunk : 0);
        Set(RegistryOffset + 24, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 32, finalizerData ? RegisteredValues : 0);
        Set(RegistryOffset + 40, finalizerData ? 2UL : 0UL);
        Set(RegistryOffset + 48, finalizerData ? 2UL : 0UL);
        Set(RegistryOffset + 56, finalizerData ? ReadyValues : 0);
        Set(RegistryOffset + 64, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 72, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 80, finalizerData ? CriticalReadyValues : 0);
        Set(RegistryOffset + 88, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 96, finalizerData ? 1UL : 0UL);
        Set(RegistryOffset + 104, 0);
        Set(RegistryOffset + 112, 0);
        Set(128, CountBase); Set(136, 3); Set(144, 1);
        Set(160, StartBase); Set(168, 3); Set(176, 0);
        Set(192, StraddleBase); Set(200, 8); Set(208, 0);
        if (outOfMemoryReason != 0)
        {
            uint detailCount = outOfMemoryReason == 9 ? 4u : 7u;
            helpers.Write(heap.AsSpan(320, sizeof(uint)), 2u);
            helpers.Write(heap.AsSpan(324, sizeof(uint)), outOfMemoryReason);
            helpers.Write(heap.AsSpan(328, sizeof(uint)), 3u);
            helpers.Write(heap.AsSpan(332, sizeof(uint)), detailCount);
            helpers.WritePointer(heap.AsSpan(336, sizeof(ulong)), 12345);
            helpers.WritePointer(heap.AsSpan(344, sizeof(ulong)), 19);
            for (int i = 0; i < detailCount; i++)
                helpers.WritePointer(heap.AsSpan(352 + i * sizeof(ulong), sizeof(ulong)), (ulong)(i + 1));
        }
        heap[256] = invalid ? (byte)1 : (byte)0;
        if (frozen)
        {
            Set(512, 2);
            Set(520, Frozen + 8);
            Set(528, Frozen + 56);
            Set(536, Frozen + 0x1000);
            Set(544, 4); // Retired: the target may already have released the memory.
            Set(552, Frozen + 0x1008);
            Set(560, Frozen + 0x1020);
            Set(568, Frozen + 0x2000);
            Slots(Frozen, 0, PlainMT, 0, 0, PlainMT, 0, 0);
        }
        Fragment(Heap, heap);
        // Override the inline-address fields without changing the engine layout above.
        builder.AddTypes(new Dictionary<DataType, Target.TypeInfo>
        {
            [DataType.LxrEngine] = new()
            {
                Fields = new Dictionary<string, Target.FieldInfo>
                {
                    ["Arena"] = new() { Offset = 0 }, ["ImmixCapacity"] = new() { Offset = 8 }, ["Phase"] = new() { Offset = 16 },
                    ["Counts"] = new() { Offset = 128 }, ["Starts"] = new() { Offset = 160 }, ["Straddles"] = new() { Offset = 192 },
                    ["PinnedCursor"] = new() { Offset = 48 }, ["Mutators"] = new() { Offset = 56 }, ["MutatorCount"] = new() { Offset = 64 },
                    ["ForwardingMask"] = new() { Offset = 72 }, ["YoungSpans"] = new() { Offset = 80 },
                    ["DetachedSpans"] = new() { Offset = 96 }, ["LargeSpans"] = new() { Offset = 112 }, ["PinnedStart"] = new() { Offset = 120 },
                },
            },
        });
        Slots(Global, Heap);
        Slots(Mutator, 2, Context, Arena + 0x2000, Arena + 0x2100, Arena + 0x2000,
            Arena + 0x3000, Arena + 0x3000 + 24, SpanData + 32, 1, 0);
        Slots(Context, Arena + 0x2000 + 24 + 8, Arena + 0x2100 + 8);
        Slots(SpanData, Arena + 0x6000, Arena + 0x6000 + 24,
            Arena + 0x5000, Arena + 0x5000 + 24,
            Arena + 0x1000, Arena + 0x1000 + 24);
        Slots(LargeSpan, updatingLargeSpan ? 1UL : 0, 2, Large, 0x10000, cyclic ? LargeSpan : 0, Large, 16);
        if (finalizerData)
        {
            Slots(RegisteredValues, zeroFinalizerEntry ? 0 : Arena + 0x1008, Arena + 0x2008);
            Slots(ReadyValues, Arena + 0x3008);
            Slots(CriticalReadyValues, Arena + 0x4009);
            Slots(NewChunk, 0, 1, Arena + 0x5009);
            Slots(ReleasedChunk, 0, 1, Arena + 0x2008);
        }

        byte[] objects = new byte[0x10000];
        foreach (ulong header in ObjectHeaders)
            helpers.WritePointer(objects.AsSpan((int)header + 8, 8), PlainMT);
        helpers.WritePointer(objects.AsSpan(8, 8), ArrayMT);
        helpers.Write(objects.AsSpan(16, 4), 576u); // 600 bytes, including its header.
        helpers.WritePointer(objects.AsSpan(0x908, 8), PlainMT); // Stale bitmap entry, zero count.
        helpers.WritePointer(objects.AsSpan(0xA08, 8), PlainMT); // Forwarded source.
        helpers.Write(objects.AsSpan(0xA04, 4), 0xC0000000u);
        if (badObject)
            helpers.WritePointer(objects.AsSpan(0x808, 8), 0xDEADUL);
        Fragment(Arena, objects);
        byte[] large = new byte[32];
        helpers.WritePointer(large.AsSpan(8, 8), ArrayMT);
        helpers.Write(large.AsSpan(16, 4), 0x10000u - 24);
        Fragment(Large, large);

        byte[] counts = new byte[2048], starts = new byte[1024], straddles = new byte[32];
        void Mark(ulong offset)
        {
            int slot = (int)(offset / 8);
            counts[slot / 4] |= (byte)(1 << ((slot % 4) * 2));
            starts[slot / 8] |= (byte)(1 << (slot % 8));
        }
        Mark(0); Mark(0x800); Mark(0x1000); Mark(0xA00);
        if (walk)
        {
            Mark(0x100);
            Mark(0x200);
        }
        starts[0x900 / 64] |= (byte)(1 << ((0x900 / 8) % 8));
        straddles[0] = 0b110; // Counts at continuation lines are not object starts.
        Fragment(CountBase + Arena / 32, counts);
        Fragment(StartBase + Arena / 64, starts);
        Fragment(StraddleBase + Arena / 2048, straddles);

        builder.AddGlobals(
            (nameof(Constants.Globals.LxrGCInstance), Global),
            (nameof(Constants.Globals.LxrObjectHeaderSize), 8),
            (nameof(Constants.Globals.LxrBlockBytes), 0x8000),
            (nameof(Constants.Globals.LxrLineBytes), 256),
            (nameof(Constants.Globals.LxrObjectStartWalk), walk ? 1UL : 0UL),
            (nameof(Constants.Globals.LxrMutatorPhase), 1),
            (nameof(Constants.Globals.LxrActiveSpanState), 2),
            (nameof(Constants.Globals.LxrLargePageBytes), 0x1000),
            (nameof(Constants.Globals.LxrFinalizerCriticalBit), 1),
            (nameof(Constants.Globals.LxrWordArraySize), 24),
            (nameof(Constants.Globals.LxrFinalizerChunkCapacity), 1022),
            (nameof(Constants.Globals.ObjectToMethodTableUnmask), 0),
            (nameof(Constants.Globals.HandlesPerBlock), 64),
            (nameof(Constants.Globals.BlockInvalid), 0xFF),
            (nameof(Constants.Globals.DebugDestroyedHandleValue), 0),
            (nameof(Constants.Globals.HandleMaxInternalTypes), 12),
            (nameof(Constants.Globals.HandleSegmentSize), 0x10000));
        if (frozen)
            builder.AddGlobals((nameof(Constants.Globals.LxrFrozenSegmentCount), 2));
        Mock<IRuntimeTypeSystem> rts = new();
        foreach (ulong mt in new[] { PlainMT, ArrayMT })
        {
            ITypeHandle type = new Mock<ITypeHandle>().Object;
            rts.Setup(r => r.GetTypeHandle(new TargetPointer(mt))).Returns(type);
            rts.Setup(r => r.GetBaseSize(type)).Returns(24u);
            rts.Setup(r => r.GetComponentSize(type)).Returns(mt == ArrayMT ? 1u : 0u);
        }
        rts.Setup(r => r.GetTypeHandle(new TargetPointer(0xDEAD))).Throws(new InvalidOperationException());
        builder.AddMockContract(rts);
        builder.AddContract<IGC>("lxr1");
        if (changeOomSequence)
        {
            var memory = builder.MemoryBuilder.GetMemoryContext();
            int sequenceReads = 0;
            builder.UseReader((address, buffer) =>
            {
                int result = memory.ReadFromTarget(address, buffer);
                if (result >= 0 && address == Heap + 320 && ++sequenceReads == 2)
                    helpers.Write(buffer, 4u);
                return result;
            });
        }
        return builder.Build();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void CapturesPayloadAndObjectStartPlanesAndWalksFrozenObjects(bool walk)
    {
        IGC gc = CreateTarget(walk, frozen: true).Contracts.GC;
        GCHeapRange frozen = Assert.Single(gc.EnumerateHeapRanges(), r => r.Kind == GCHeapRangeKind.NonGC);
        Assert.Equal(new[] { Frozen + 8, Frozen + 32 }, gc.EnumerateObjects(frozen, TargetPointer.Null).Select(o => o.Address.Value));
        Assert.True(gc.TryFindContainingObject(Frozen + 42, out GCHeapObject obj));
        Assert.Equal(Frozen + 32, obj.Address.Value);
        Assert.False(gc.TryGetHeapRange(Frozen + 0x1008, out _));

        Assert.Equal(new[]
        {
            (Arena, 0x10000UL),
            (CountBase + Arena / 32, 2048UL),
            walk ? (StraddleBase + Arena / 2048, 32UL) : (StartBase + Arena / 64, 1024UL),
            (Large, 0x10000UL),
            (Frozen, 48UL),
        }, gc.EnumerateHeapCaptureRegions().Select(span => (span.Address.Value, span.Size)));
    }

    [Fact]
    public void RejectsOomRecordIfSequenceChangesDuringRead()
    {
        IGC gc = CreateTarget(walk: true, outOfMemoryReason: 2, changeOomSequence: true).Contracts.GC;
        Assert.False(gc.TryGetOutOfMemoryInfo(out _));
        Assert.True(gc.TryGetOutOfMemoryInfo(out _));
    }

    [Theory]
    [InlineData(false, HResults.S_OK)]
    [InlineData(true, 2)]
    public void ReportsCompletenessEvenWhenFinalizationSnapshotHasNoEntries(bool invalid, int expectedStatus)
    {
        Target target = CreateTarget(walk: true, invalid: invalid);
        GCFinalizationSnapshot snapshot = target.Contracts.GC.GetFinalizationSnapshot();
        Assert.Empty(snapshot.Objects);
        Assert.Equal(!invalid, snapshot.IsComplete);

        ISOSGCHeapWalk sos = new SOSDacImpl(target, legacyObj: null, new());
        uint fetched = 99;
        Assert.Equal(expectedStatus, sos.GetFinalizableObjects(uint.MaxValue, 0, null, &fetched));
        Assert.Equal(0u, fetched);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void EnumeratesNonLinearHeapIncludingYoungAndLargeObjects(bool walk)
    {
        IGC gc = CreateTarget(walk).Contracts.GC;
        Assert.Equal([GCIdentifiers.Lxr], gc.GetGCIdentifiers());
        Assert.True(gc.GetGCStructuresValid());
        GCHeapRange[] ranges = gc.EnumerateHeapRanges().ToArray();
        Assert.Equal([GCHeapRangeKind.Normal, GCHeapRangeKind.Large], ranges.Select(r => r.Kind));
        GCHeapObject[] objects = ranges.SelectMany(r => gc.EnumerateObjects(r, TargetPointer.Null)).ToArray();
        ulong[] headers = ObjectHeaders;
        Assert.Equal(headers.Select(h => Arena + h + 8).Append(Large + 8), objects.Select(o => o.Address.Value));
        Assert.All(objects, o => Assert.True(o.IsValid));
        Assert.Equal(600UL, objects[0].Size);
        Assert.Equal(0x10000UL, objects[^1].Size);
        Assert.Equal(objects.Skip(3).Take(headers.Length - 3).Select(o => o.Address),
            gc.EnumerateObjects(ranges[0], objects[2].Address + objects[2].Size).Select(o => o.Address));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void EnumeratesRegisteredAndReadyFinalizableObjects(bool walk)
    {
        IGC gc = CreateTarget(walk, finalizerData: true).Contracts.GC;

        GCFinalizableObject[] finalizableObjects = gc.EnumerateFinalizableObjects().ToArray();

        Assert.Equal(4, finalizableObjects.Length);
        GCFinalizableObject registered = Assert.Single(finalizableObjects, item => item.Address.Value == Arena + 0x1008);
        Assert.Equal(GCFinalizableObjectState.Registered, registered.State);
        Assert.Equal(TargetPointer.Null, registered.RootAddress);
        Assert.Equal(GCFinalizableObjectFlags.None, registered.Flags);

        GCFinalizableObject pendingRegistration = Assert.Single(finalizableObjects, item => item.Address.Value == Arena + 0x5008);
        Assert.Equal(GCFinalizableObjectState.Registered, pendingRegistration.State);
        Assert.Equal(GCFinalizableObjectFlags.Critical, pendingRegistration.Flags);

        GCFinalizableObject ready = Assert.Single(finalizableObjects, item => item.Address.Value == Arena + 0x3008);
        Assert.Equal(GCFinalizableObjectState.Ready, ready.State);
        Assert.Equal(ReadyValues, ready.RootAddress.Value);
        Assert.Equal(GCFinalizableObjectFlags.None, ready.Flags);

        GCFinalizableObject criticalReady = Assert.Single(finalizableObjects, item => item.Address.Value == Arena + 0x4008);
        Assert.Equal(GCFinalizableObjectState.Ready, criticalReady.State);
        Assert.Equal(CriticalReadyValues, criticalReady.RootAddress.Value);
        Assert.Equal(GCFinalizableObjectFlags.Critical, criticalReady.Flags);

        Target target = CreateTarget(walk, finalizerData: true);
        ISOSGCHeapWalk sos = new SOSDacImpl(target, legacyObj: null, new());
        SOSGCFinalizableObject* batch = stackalloc SOSGCFinalizableObject[2];
        uint fetched = 0;
        Assert.Equal(0, sos.GetFinalizableObjects(0, 2, batch, &fetched));
        Assert.Equal(2u, fetched);
        HashSet<ulong> batchAddresses = [batch[0].Address.Value, batch[1].Address.Value];
        Assert.Equal(1, sos.GetFinalizableObjects(2, 2, batch, &fetched));
        Assert.Equal(2u, fetched);
        batchAddresses.Add(batch[0].Address.Value);
        batchAddresses.Add(batch[1].Address.Value);
        Assert.Equal(
            new[] { Arena + 0x1008, Arena + 0x3008, Arena + 0x4008, Arena + 0x5008 },
            batchAddresses.Order());
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void ReadsOutOfMemoryInfo(bool walk)
    {
        Target target = CreateTarget(walk, outOfMemoryReason: 2);
        IGC gc = target.Contracts.GC;

        Assert.True(gc.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info));
        Assert.Equal("The process or job commit limit prevented heap growth.", info.Reason);
        Assert.Equal(12345UL, info.RequestedSize);
        Assert.Equal(19UL, info.GCIndex);
        Assert.True(info.IsLargeObject);
        Assert.True(info.IsPinnedObject);
        Assert.Equal(
            ["Committed bytes", "Commit limit bytes", "Refused commit bytes", "Commit headroom bytes",
                "Immix capacity bytes", "Large-object capacity bytes", "Native-plane committed bytes"],
            info.Details.Select(detail => detail.Name));
        Assert.Equal(Enumerable.Range(1, 7).Select(static value => (ulong)value), info.Details.Select(detail => detail.Value));

        ISOSGCHeapWalk heapWalk = new SOSDacImpl(target, legacyObj: null, new());
        SOSGCOutOfMemoryInfo sosInfo;
        Assert.Equal(HResults.S_OK, heapWalk.GetOutOfMemoryInfo(&sosInfo));
        char* reason = sosInfo.Reason;
        char* detailNames = sosInfo.DetailNames;
        ulong* detailValues = sosInfo.DetailValues;
        Assert.Equal(info.Reason, new string(reason));
        Assert.Equal(info.RequestedSize, sosInfo.RequestedSize);
        Assert.Equal(info.GCIndex, sosInfo.GCIndex);
        Assert.Equal(3u, sosInfo.Flags);
        Assert.Equal(7u, sosInfo.DetailCount);
        for (int i = 0; i < info.Details.Count; i++)
        {
            Assert.Equal(info.Details[i].Name, new string(detailNames + i * 64));
            Assert.Equal(info.Details[i].Value, detailValues[i]);
        }

        Assert.False(CreateTarget(walk).Contracts.GC.TryGetOutOfMemoryInfo(out _));
        ISOSGCHeapWalk noRecordHeapWalk = new SOSDacImpl(CreateTarget(walk), legacyObj: null, new());
        Assert.Equal(HResults.S_FALSE, noRecordHeapWalk.GetOutOfMemoryInfo(&sosInfo));
    }

    [Fact]
    public void LxrGrowthFailureDoesNotClaimASpecificLimit()
    {
        IGC gc = CreateTarget(walk: true, outOfMemoryReason: 9).Contracts.GC;
        Assert.True(gc.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info));
        Assert.Equal("Heap growth was refused or could not commit storage.", info.Reason);
        Assert.Equal(
            ["Immix capacity bytes", "Immix reservation bytes", "Large-object capacity bytes", "Large-object reservation bytes"],
            info.Details.Select(detail => detail.Name));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void SkipsNullFinalizerEntriesAndMarksTheSnapshotPartial(bool walk)
    {
        GCFinalizableObject[] finalizableObjects = CreateTarget(walk, finalizerData: true, zeroFinalizerEntry: true)
            .Contracts.GC.EnumerateFinalizableObjects().ToArray();

        Assert.Equal(3, finalizableObjects.Length);
        Assert.DoesNotContain(finalizableObjects, item => item.Address == TargetPointer.Null);
        Assert.All(finalizableObjects, item => Assert.Equal(GCFinalizableObjectFlags.Partial, item.Flags & GCFinalizableObjectFlags.Partial));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void FindsInteriorObjectsAndRejectsHoles(bool walk)
    {
        IGC gc = CreateTarget(walk).Contracts.GC;
        foreach (ulong header in new ulong[] { 0, 0x800, 0x1000, 0x2000, 0x3000, 0x5000, 0x6000 })
        {
            Assert.True(gc.TryFindContainingObject(Arena + header + 16, out GCHeapObject obj));
            Assert.Equal(Arena + header + 8, obj.Address.Value);
        }
        Assert.True(gc.TryFindContainingObject(Large + 0xF000, out GCHeapObject large));
        Assert.Equal(Large + 8, large.Address.Value);
        Assert.False(gc.TryFindContainingObject(Arena + 0x700, out _));
        Assert.False(gc.TryFindContainingObject(Arena + 0x900, out _));
        Assert.False(gc.TryFindContainingObject(Large + 0x10008, out _));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void ReportsInvalidStateCorruptionAndCyclicLists(bool walk)
    {
        IGC gc = CreateTarget(walk, invalid: true, badObject: true).Contracts.GC;
        Assert.False(gc.GetGCStructuresValid());
        GCHeapRange range = gc.EnumerateHeapRanges().First();
        Assert.Equal(GCHeapRangeFlags.Partial, range.Flags);
        Assert.False(gc.EnumerateObjects(range, Arena + 0x808).First().IsValid);
        Assert.Throws<InvalidOperationException>(() => CreateTarget(walk, cyclic: true).Contracts.GC.EnumerateHeapRanges().ToArray());
        IGC updating = CreateTarget(walk, updatingLargeSpan: true).Contracts.GC;
        Assert.False(updating.GetGCStructuresValid());
        GCHeapRange partial = Assert.Single(updating.EnumerateHeapRanges());
        Assert.Equal(GCHeapRangeFlags.Partial, partial.Flags);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void SOSBatchedEnumerationResumesAcrossHoles(bool walk)
    {
        Target target = CreateTarget(walk);
        ISOSGCHeapWalk sos = new SOSDacImpl(target, legacyObj: null, new());
        GCHeapRange range = target.Contracts.GC.EnumerateHeapRanges().First();
        SOSGCHeapObject* batch = stackalloc SOSGCHeapObject[2];
        uint fetched = 0;
        Assert.Equal(0, sos.GetHeapRangeObjects(range.Start.Value, 0, 2, batch, &fetched));
        Assert.Equal(2u, fetched);
        Assert.Equal(Arena + 0x808, batch[1].Address.Value);
        ulong next = batch[1].Address.Value + batch[1].Size;
        Assert.Equal(0, sos.GetHeapRangeObjects(range.Start.Value, next, 2, batch, &fetched));
        Assert.Equal(Arena + 0x1008, batch[0].Address.Value);
        Assert.Equal(Arena + 0x2008, batch[1].Address.Value);
    }
}
