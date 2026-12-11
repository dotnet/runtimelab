// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;

namespace Microsoft.Diagnostics.DataContractReader.Contracts;

public static class GCIdentifiers
{
    public const string Server = "server";
    public const string Workstation = "workstation";

    public const string Regions = "regions";
    public const string Segments = "segments";

    public const string Background = "background";

    public const string DynamicHeapCount = "dynamic_heap";

    public const string Satori = "satori";
    public const string Lxr = "lxr";
}

/// <summary>
/// Describes how the heap of the target GC can be inspected.
/// </summary>
public enum GCHeapModel
{
    /// <summary>
    /// The CoreCLR GC: heaps, generation tables and segments or regions
    /// (see <see cref="IGC.GetHeapData()"/> and <see cref="IGC.EnumerateHeapSegments"/>).
    /// </summary>
    Default = 0,

    /// <summary>
    /// A GC without the CoreCLR GC data structures. The heap is described only by
    /// <see cref="IGC.EnumerateHeapRanges"/>, and objects are found with <see cref="IGC.EnumerateObjects"/>.
    /// </summary>
    Ranges = 1,
}

public enum GCHeapRangeKind
{
    Normal = 0,
    Large = 1,
    Pinned = 2,
    NonGC = 3,
}

[Flags]
public enum GCHeapRangeFlags
{
    None = 0,

    /// <summary>
    /// Some objects in the range may not be enumerable, for example because an allocation or
    /// a thread-local collection was in progress in the range.
    /// </summary>
    Partial = 0x1,
}

/// <summary>
/// A range of the GC heap that contains objects.
/// </summary>
/// <param name="Start">The address of the first object in the range.</param>
/// <param name="End">The end of the range.</param>
/// <param name="Generation">The generation of the objects in the range, or -1 when it is not the same for all objects.</param>
public readonly record struct GCHeapRange(
    TargetPointer Start,
    TargetPointer End,
    GCHeapRangeKind Kind,
    int Generation,
    GCHeapRangeFlags Flags);

/// <summary>
/// An object found on the GC heap. A <see cref="MethodTable"/> of <see cref="TargetPointer.Null"/> and a <see cref="Size"/>
/// of zero mean that the heap could not be parsed at <see cref="Address"/>.
/// </summary>
public readonly record struct GCHeapObject(
    TargetPointer Address,
    TargetPointer MethodTable,
    ulong Size)
{
    public bool IsValid => MethodTable != TargetPointer.Null && Size != 0;
}

public enum GCFinalizableObjectState
{
    Registered,
    Ready,
}

[Flags]
public enum GCFinalizableObjectFlags
{
    None = 0,
    Critical = 1,
    Partial = 2,
}

public readonly record struct GCFinalizableObject(
    TargetPointer Address,
    TargetPointer RootAddress,
    int Generation,
    GCFinalizableObjectState State,
    GCFinalizableObjectFlags Flags);

public readonly record struct GCFinalizationSnapshot(
    IReadOnlyList<GCFinalizableObject> Objects,
    bool IsComplete);

public readonly record struct GCOutOfMemoryDetail(string Name, ulong Value);

public readonly record struct GCOutOfMemoryInfo(
    string Reason,
    ulong RequestedSize,
    ulong GCIndex,
    bool IsLargeObject,
    bool IsPinnedObject,
    IReadOnlyList<GCOutOfMemoryDetail> Details);

public enum HandleType
{
    WeakShort = 0,
    WeakLong = 1,
    Strong = 2,
    Pinned = 3,
    RefCounted = 5,
    Dependent = 6,
    WeakInteriorPointer = 10,
    CrossReference = 11,
}

public record struct HandleData(
    TargetPointer Handle,
    TargetPointer Secondary,
    uint Type,
    bool StrongReference,
    uint RefCount);

public readonly struct GCHeapData
{
    public TargetPointer MarkArray { get; init; }
    public TargetPointer NextSweepObject { get; init; }
    public TargetPointer BackGroundSavedMinAddress { get; init; }
    public TargetPointer BackGroundSavedMaxAddress { get; init; }
    public TargetPointer AllocAllocated { get; init; }
    public TargetPointer EphemeralHeapSegment { get; init; }
    public TargetPointer CardTable { get; init; }
    public IReadOnlyList<GCGenerationData> GenerationTable { get; init; }
    public IReadOnlyList<TargetPointer> FillPointers { get; init; }
    public TargetPointer SavedSweepEphemeralSegment { get; init; } /* Only valid in segment GC builds */
    public TargetPointer SavedSweepEphemeralStart { get; init; } /* Only valid in segment GC builds */

    public TargetPointer? InternalRootArray { get; init; }
    public TargetNUInt? InternalRootArrayIndex { get; init; }
    public bool? HeapAnalyzeSuccess { get; init; }

    public IReadOnlyList<TargetNUInt> InterestingData { get; init; }
    public IReadOnlyList<TargetNUInt> CompactReasons { get; init; }
    public IReadOnlyList<TargetNUInt> ExpandMechanisms { get; init; }
    public IReadOnlyList<TargetNUInt> InterestingMechanismBits { get; init; }
}

public readonly struct GCGenerationData
{
    public TargetPointer StartSegment { get; init; }
    public TargetPointer AllocationStart { get; init; }
    public TargetPointer AllocationContextPointer { get; init; }
    public TargetPointer AllocationContextLimit { get; init; }
}

public readonly struct GCHeapSegmentData
{
    public TargetPointer Allocated { get; init; }
    public TargetPointer Committed { get; init; }
    public TargetPointer Reserved { get; init; }
    public TargetPointer Used { get; init; }
    public TargetPointer Mem { get; init; }
    public TargetNUInt Flags { get; init; }
    public TargetPointer Next { get; init; }
    public TargetPointer BackgroundAllocated { get; init; }
    public TargetPointer Heap { get; init; }
}

public readonly struct GCOomData
{
    public int Reason { get; init; }
    public TargetNUInt AllocSize { get; init; }
    public TargetPointer Reserved { get; init; }
    public TargetPointer Allocated { get; init; }
    public TargetNUInt GCIndex { get; init; }
    public int Fgm { get; init; }
    public TargetNUInt Size { get; init; }
    public TargetNUInt AvailablePagefileMB { get; init; }
    public bool LohP { get; init; }
}

public enum FreeRegionKind
{
    FreeUnknownRegion = 0,
    FreeGlobalHugeRegion = 1,
    FreeGlobalRegion = 2,
    FreeRegion = 3,
    FreeSohSegment = 4,
    FreeUohSegment = 5,
}

public readonly struct GCMemoryRegionData
{
    public TargetPointer Start { get; init; }
    public ulong Size { get; init; }
    public ulong ExtraData { get; init; }
    public int Heap { get; init; }
}

public enum GCSegmentClassification
{
    Unknown,
    Gen0,
    Gen1,
    Gen2,
    LOH,
    POH,
    NonGC,
    Ephemeral,
}

public readonly record struct GCHeapSegmentInfo(
    TargetPointer Start,
    TargetPointer End,
    GCSegmentClassification Generation);

public interface IGC : IContract
{
    static string IContract.Name { get; } = nameof(GC);

    string[] GetGCIdentifiers() => throw new NotImplementedException();

    uint GetGCHeapCount() => throw new NotImplementedException();
    bool GetGCStructuresValid() => throw new NotImplementedException();
    uint GetMaxGeneration() => throw new NotImplementedException();
    void GetGCBounds(out TargetPointer minAddr, out TargetPointer maxAddr) => throw new NotImplementedException();
    uint GetCurrentGCState() => throw new NotImplementedException();
    bool TryGetGCDynamicAdaptationMode(out int mode) => throw new NotImplementedException();
    GCHeapSegmentData GetHeapSegmentData(TargetPointer segmentAddress) => throw new NotImplementedException();
    IReadOnlyList<TargetNUInt> GetGlobalMechanisms() => throw new NotImplementedException();
    IEnumerable<TargetPointer> GetGCHeaps() => throw new NotImplementedException();

    // workstation variant
    GCHeapData GetHeapData() => throw new NotImplementedException();
    // server variant
    GCHeapData GetHeapData(TargetPointer heapAddress) => throw new NotImplementedException();

    // workstation variant
    GCOomData GetOomData() => throw new NotImplementedException();
    // server variant
    GCOomData GetOomData(TargetPointer heapAddress) => throw new NotImplementedException();
    List<HandleData> GetHandles(HandleType[] types) => throw new NotImplementedException();
    HandleType[] GetSupportedHandleTypes() => throw new NotImplementedException();
    HandleType[] GetHandleTypes(uint[] types) => throw new NotImplementedException();
    TargetNUInt GetHandleExtraInfo(TargetPointer handle) => throw new NotImplementedException();

    // Gets the global allocation context pointer and limit. Both are null when the target
    // runtime does not allocate out of a global allocation context.
    void GetGlobalAllocationContext(out TargetPointer allocPtr, out TargetPointer allocLimit) => throw new NotImplementedException();

    IReadOnlyList<GCMemoryRegionData> GetHandleTableMemoryRegions() => throw new NotImplementedException();
    IReadOnlyList<GCMemoryRegionData> GetGCBookkeepingMemoryRegions() => throw new NotImplementedException();
    IReadOnlyList<GCMemoryRegionData> GetGCFreeRegions() => throw new NotImplementedException();

    // Enumerates the raw GC heap segments for a single heap as recorded by the GC's per-generation
    // segment lists.
    IEnumerable<GCHeapSegmentInfo> EnumerateHeapSegments(GCHeapData heapData) => throw new NotImplementedException();

    // Returns the next candidate object address within a heap segment.
    TargetPointer GetPotentialNextObjectAddress(
        TargetPointer currentAddress,
        ulong currentObjectSize,
        GCHeapSegmentInfo segment) => throw new NotImplementedException();

    // Aligns an object's raw size to the alignment required by its containing segment.
    ulong AlignObjectSize(ulong size, GCSegmentClassification generation) => throw new NotImplementedException();

    // Collector-neutral heap inspection. GCs that report GCHeapModel.Ranges implement these instead of
    // the heap data, generation table and segment APIs above.
    GCHeapModel GetHeapModel() => GCHeapModel.Default;

    // Enumerates the ranges of the heap that contain objects.
    IEnumerable<GCHeapRange> EnumerateHeapRanges() => throw new NotImplementedException();

    // Reports readable payload and side-metadata spans needed to walk a selective heap dump.
    // A caller capturing a dump must also include the reads made while collecting these spans.
    IEnumerable<TargetSpan> EnumerateHeapCaptureRegions() => throw new NotImplementedException();

    // Enumerates the objects of a range in address order, including free objects. The enumeration starts at
    // startAt, which must be an object or the end of an object previously returned for the range, or at the
    // start of the range when startAt is null. If the heap cannot be parsed, the last object returned is not valid (see GCHeapObject.IsValid).
    IEnumerable<GCHeapObject> EnumerateObjects(GCHeapRange range, TargetPointer startAt) => throw new NotImplementedException();

    // Gets the heap range that contains an address.
    bool TryGetHeapRange(TargetPointer address, out GCHeapRange range) => throw new NotImplementedException();

    // Finds the object that contains an address. Free objects are not reported.
    bool TryFindContainingObject(TargetPointer address, out GCHeapObject obj) => throw new NotImplementedException();

    // Enumerates registered and ready finalizable objects for collectors that do not use the
    // CoreCLR GC's finalization fill-pointer layout.
    IEnumerable<GCFinalizableObject> EnumerateFinalizableObjects() => throw new NotImplementedException();

    GCFinalizationSnapshot GetFinalizationSnapshot() => throw new NotImplementedException();

    // Returns the most recently recorded allocation failure for collectors with a range-based heap.
    bool TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info) => throw new NotImplementedException();
}

public readonly struct GC : IGC
{
    // Everything throws NotImplementedException
}
