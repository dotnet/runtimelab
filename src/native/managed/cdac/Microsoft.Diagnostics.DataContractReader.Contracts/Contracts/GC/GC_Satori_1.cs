// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Linq;
using Microsoft.Diagnostics.DataContractReader.Contracts.GCHelpers;

namespace Microsoft.Diagnostics.DataContractReader.Contracts;

/// <summary>
/// The GC contract of the Satori GC (src/coreclr/gc_satori).
/// </summary>
/// <remarks>
/// Satori has a single heap. A page map, indexed by address >> SatoriPageBits, points to pages. A page has a
/// region map with a byte per region granule: 1 for the first granule of a region, n > 1 for a granule that
/// belongs to the region 2^(n-2) granules back, 0 when there is no region. A region contains objects that
/// start in its first granule; a region bigger than a granule contains a single huge object.
/// Objects can not be parsed in the allocation window of a region and in the allocation contexts of threads.
/// </remarks>
internal sealed class GC_Satori_1 : IGC
{
    private const uint HeapCount = 1;

    // Safety caps to limit traversals in case of memory corruption.
    private const int MaxRegionMapHops = 64;
    private const int MaxAllocationGapHops = 16;
    private const int PageMapChunkLength = 4096;
    private const int MaxFinalizableObjects = 1 << 20;
    private const int MaxFinalizableTrackerChunks = 1 << 16;

    private readonly record struct ObjectTypeInfo(ulong BaseSize, uint ComponentSize, uint NumComponentsOffset);

    private readonly Target _target;
    private readonly GCHandleTable _handleTable;
    private readonly int _pageBits;
    private readonly int _regionBits;
    private readonly ulong _regionGranularity;
    private readonly ulong _pageMapOffset;
    private readonly ulong _minFreeSize;
    private readonly ulong _methodTableOffset;
    private readonly ulong _methodTableMask;
    private readonly uint _numComponentsOffsetArray;
    private readonly uint _numComponentsOffsetString;
    private readonly ulong _minObjectSize;

    private Dictionary<ulong, ulong>? _allocContexts;
    private GCFinalizationSnapshot? _finalizationSnapshot;
    private List<GCHeapRange>? _frozenRanges;
    private readonly Dictionary<ulong, ObjectTypeInfo?> _objectTypes = new();
    private TargetPointer? _freeObjectMethodTable;

    internal GC_Satori_1(Target target)
    {
        _target = target;
        _handleTable = new GCHandleTable(target);
        _pageBits = (int)target.ReadGlobal<uint>(Constants.Globals.SatoriPageBits);
        _regionBits = (int)target.ReadGlobal<uint>(Constants.Globals.SatoriRegionBits);
        _regionGranularity = 1UL << _regionBits;
        _pageMapOffset = target.ReadGlobal<uint>(Constants.Globals.SatoriHeapPageMapOffset);
        _minFreeSize = target.ReadGlobal<uint>(Constants.Globals.SatoriMinFreeSize);
        _methodTableOffset = (ulong)Data.Object.GetMethodTableOffset(target);
        _methodTableMask = ~(ulong)target.ReadGlobal<byte>(Constants.Globals.ObjectToMethodTableUnmask);
        _numComponentsOffsetArray = (uint)Data.Array.GetNumComponentsOffset(target);
        _numComponentsOffsetString = (uint)Data.String.GetStringLengthOffset(target);
        _minObjectSize = 3 * (ulong)target.PointerSize;
    }

    public void Flush(FlushScope scope)
    {
        _allocContexts = null;
        _finalizationSnapshot = null;
        _frozenRanges = null;
        _objectTypes.Clear();
    }

    string[] IGC.GetGCIdentifiers()
    {
        string gcIdentifiers = _target.ReadGlobalString(Constants.Globals.GCIdentifiers);
        return gcIdentifiers.Split(",", StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
    }

    uint IGC.GetGCHeapCount() => HeapCount;

    bool IGC.GetGCStructuresValid()
    {
        TargetPointer pInvalidCount = _target.ReadGlobalPointer(Constants.Globals.StructureInvalidCount);
        return _target.Read<int>(pInvalidCount) == 0;
    }

    uint IGC.GetMaxGeneration()
    {
        TargetPointer pMaxGeneration = _target.ReadGlobalPointer(Constants.Globals.MaxGeneration);
        return _target.Read<uint>(pMaxGeneration);
    }

    void IGC.GetGCBounds(out TargetPointer minAddr, out TargetPointer maxAddr)
    {
        minAddr = _target.ReadPointer(_target.ReadGlobalPointer(Constants.Globals.GCLowestAddress));
        maxAddr = _target.ReadPointer(_target.ReadGlobalPointer(Constants.Globals.GCHighestAddress));
    }

    // Satori has no background GC state that matches the CoreCLR GC's c_gc_state.
    uint IGC.GetCurrentGCState() => 0;

    bool IGC.TryGetGCDynamicAdaptationMode(out int mode)
    {
        mode = default;
        return false;
    }

    IEnumerable<TargetPointer> IGC.GetGCHeaps() => [];

    IReadOnlyList<TargetNUInt> IGC.GetGlobalMechanisms() => [];

    void IGC.GetGlobalAllocationContext(out TargetPointer allocPtr, out TargetPointer allocLimit)
    {
        if (!_target.TryReadGlobalPointer(Constants.Globals.GlobalAllocContext, out TargetPointer? globalAllocContextAddress))
        {
            allocPtr = TargetPointer.Null;
            allocLimit = TargetPointer.Null;
            return;
        }

        Data.EEAllocContext eeAllocContext = _target.ProcessedData.GetOrAdd<Data.EEAllocContext>(globalAllocContextAddress.Value);
        allocPtr = eeAllocContext.GCAllocationContext.Pointer;
        allocLimit = eeAllocContext.GCAllocationContext.Limit;
    }

    List<HandleData> IGC.GetHandles(HandleType[] types)
        => _handleTable.GetHandles(types, GetHandleTableSlotCount());

    HandleType[] IGC.GetSupportedHandleTypes()
        => _handleTable.GetSupportedHandleTypes();

    HandleType[] IGC.GetHandleTypes(uint[] types)
        => _handleTable.GetHandleTypes(types);

    TargetNUInt IGC.GetHandleExtraInfo(TargetPointer handle)
        => _handleTable.GetHandleExtraInfo(handle);

    IReadOnlyList<GCMemoryRegionData> IGC.GetHandleTableMemoryRegions()
        => _handleTable.GetHandleTableMemoryRegions(GetHandleTableSlotCount());

    // The card tables and region maps are a part of the pages.
    IReadOnlyList<GCMemoryRegionData> IGC.GetGCBookkeepingMemoryRegions() => [];

    IReadOnlyList<GCMemoryRegionData> IGC.GetGCFreeRegions()
    {
        List<GCMemoryRegionData> regions = new();
        foreach (TargetPointer regionAddress in EnumerateRegions())
        {
            Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(regionAddress);
            if (region.Generation >= 0)
                continue;

            regions.Add(new GCMemoryRegionData
            {
                Start = regionAddress,
                Size = region.Committed > regionAddress ? region.Committed - regionAddress : 0,
                ExtraData = (ulong)FreeRegionKind.FreeRegion,
            });
        }

        return regions;
    }

    GCHeapModel IGC.GetHeapModel() => GCHeapModel.Ranges;

    IEnumerable<GCHeapRange> IGC.EnumerateHeapRanges()
    {
        foreach (TargetPointer regionAddress in EnumerateRegions())
        {
            Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(regionAddress);
            if (region.Generation < 0)
                continue;

            yield return CreateRange(region);
        }

        foreach (GCHeapRange range in GetFrozenRanges())
            yield return range;
    }

    IEnumerable<TargetSpan> IGC.EnumerateHeapCaptureRegions()
    {
        foreach (TargetPointer address in EnumerateRegions())
        {
            Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(address);
            if (region.Generation >= 0 && region.Committed > address && region.Committed <= region.End)
                yield return new TargetSpan(address, region.Committed - address);
        }

        foreach (GCHeapRange range in GetFrozenRanges())
            yield return new TargetSpan(range.Start - (ulong)_target.PointerSize, range.End - range.Start);
    }

    IEnumerable<GCHeapObject> IGC.EnumerateObjects(GCHeapRange range, TargetPointer startAt)
    {
        startAt = startAt == TargetPointer.Null ? range.Start : startAt;
        if (range.Kind == GCHeapRangeKind.NonGC && !TryGetRegion(range.Start, out _))
            return EnumerateFrozenObjects(range, startAt);

        TargetPointer regionAddress = range.Start.Value & ~(_regionGranularity - 1);
        Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(regionAddress);
        return EnumerateObjects(regionAddress, region, startAt);
    }

    IEnumerable<GCFinalizableObject> IGC.EnumerateFinalizableObjects()
        => ((IGC)this).GetFinalizationSnapshot().Objects;

    GCFinalizationSnapshot IGC.GetFinalizationSnapshot()
        => _finalizationSnapshot ??= ReadFinalizationSnapshot();

    bool IGC.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info)
    {
        info = default;
        TargetPointer heapAddress = GetHeapAddress();
        Data.SatoriHeap heap = _target.ProcessedData.GetOrAdd<Data.SatoriHeap>(heapAddress);
        // Use a fresh view and bracket all payload reads with independent sequence reads.
        Data.SatoriOutOfMemoryInfo record = new(_target, heap.OutOfMemoryInfo);
        TargetPointer sequenceAddress = record.Address + (ulong)Data.SatoriOutOfMemoryInfo.GetSequenceOffset(_target);
        uint sequence = _target.Read<uint>(sequenceAddress);
        if (sequence == 0 || (sequence & 1) != 0 || record.Reason != 1 || record.DetailCount != 1)
            return false;

        ulong committedBytes = _target.ReadNUInt(record.Details).Value;
        GCOutOfMemoryInfo snapshot = new(
            "Satori could not satisfy the allocation request.",
            record.RequestedSize.Value,
            record.GcCount.Value,
            (record.Flags & 1) != 0,
            (record.Flags & 2) != 0,
            [new GCOutOfMemoryDetail("Committed heap bytes", committedBytes)]);
        if (_target.Read<uint>(sequenceAddress) != sequence)
            return false;

        info = snapshot;
        return true;
    }

    bool IGC.TryGetHeapRange(TargetPointer address, out GCHeapRange range)
    {
        if (TryGetRegion(address, out TargetPointer regionAddress))
        {
            Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(regionAddress);
            if (region.Generation >= 0)
            {
                range = CreateRange(region);
                return address >= range.Start && address < range.End;
            }
        }

        foreach (GCHeapRange frozenRange in GetFrozenRanges())
        {
            if (address >= frozenRange.Start && address < frozenRange.End)
            {
                range = frozenRange;
                return true;
            }
        }

        range = default;
        return false;
    }

    bool IGC.TryFindContainingObject(TargetPointer address, out GCHeapObject obj)
    {
        obj = default;
        IGC gc = this;
        if (!gc.TryGetHeapRange(address, out GCHeapRange range))
            return false;

        foreach (GCHeapObject candidate in gc.EnumerateObjects(range, range.Start))
        {
            if (!candidate.IsValid || address < candidate.Address)
                return false;

            if (address < candidate.Address + candidate.Size)
            {
                if (candidate.MethodTable == GetFreeObjectMethodTable())
                    return false;

                obj = candidate;
                return true;
            }
        }

        return false;
    }

    private uint GetHandleTableSlotCount()
        => _target.Read<uint>(_target.ReadGlobalPointer(Constants.Globals.HandleTableSlotCount));

    private GCFinalizationSnapshot ReadFinalizationSnapshot()
    {
        Dictionary<ulong, GCFinalizableObject> objects = new();
        bool structuresValid = ((IGC)this).GetGCStructuresValid();
        bool trackersPartial = !structuresValid;
        uint criticalFinalizerFlag = _target.ReadGlobal<uint>(Constants.Globals.MethodTableHasCriticalFinalizerFlag);
        uint chunkCapacity = _target.ReadGlobal<uint>(Constants.Globals.SatoriWorkChunkCapacity);
        int total = 0;

        foreach (TargetPointer regionAddress in EnumerateRegions())
        {
            Data.SatoriRegion region = _target.ProcessedData.GetOrAdd<Data.SatoriRegion>(regionAddress);
            if (region.Generation < 0)
                continue;

            GCFinalizableObjectFlags flags = structuresValid && region.FinalizableTrackersLock == 0 &&
                region.LocalBitmap == TargetPointer.Null
                ? GCFinalizableObjectFlags.None
                : GCFinalizableObjectFlags.Partial;
            TargetPointer chunkAddress = region.FinalizableTrackers;
            HashSet<ulong> visited = new();
            while (chunkAddress != TargetPointer.Null && visited.Count < MaxFinalizableTrackerChunks && total < MaxFinalizableObjects)
            {
                if (!visited.Add(chunkAddress.Value))
                {
                    flags |= GCFinalizableObjectFlags.Partial;
                    break;
                }

                Data.SatoriWorkChunk chunk = _target.ProcessedData.GetOrAdd<Data.SatoriWorkChunk>(chunkAddress);
                ulong top = chunk.Top.Value;
                ulong count = top & uint.MaxValue;
                if ((top >> 32) != 0 || count > chunkCapacity)
                    flags |= GCFinalizableObjectFlags.Partial;

                count = Math.Min(count, chunkCapacity);
                for (ulong i = 0; i < count && total < MaxFinalizableObjects; i++, total++)
                {
                    if (!_target.TryReadPointer(chunk.Data + i * (ulong)_target.PointerSize, out TargetPointer address))
                    {
                        flags |= GCFinalizableObjectFlags.Partial;
                        continue;
                    }

                    if (address == TargetPointer.Null)
                        continue;

                    const ulong PendingMask = 3;
                    if ((address.Value & PendingMask) != 0)
                    {
                        flags |= GCFinalizableObjectFlags.Partial;
                        address = address.Value & ~PendingMask;
                    }

                    AddRegisteredObject(objects, address, region.Generation, flags, criticalFinalizerFlag);
                }

                chunkAddress = chunk.Next;
            }

            trackersPartial |= chunkAddress != TargetPointer.Null || (flags & GCFinalizableObjectFlags.Partial) != 0;
        }
        if (trackersPartial)
            MarkRegisteredObjectsPartial(objects);

        Data.SatoriHeap heap = _target.ProcessedData.GetOrAdd<Data.SatoriHeap>(GetHeapAddress());
        Data.SatoriFinalizationQueue queue = _target.ProcessedData.GetOrAdd<Data.SatoriFinalizationQueue>(heap.FinalizationQueue);
        ulong enqueue = queue.Enqueue.Value;
        ulong dequeue = queue.Dequeue.Value;
        ulong sizeMask = queue.SizeMask.Value;
        ulong pending = unchecked(enqueue - dequeue);
        bool queuePartial = !structuresValid || sizeMask == ulong.MaxValue || pending > sizeMask + 1 ||
            pending > (ulong)MaxFinalizableObjects;
        ulong capacity = sizeMask == ulong.MaxValue ? 0 : sizeMask + 1;
        if (capacity > (ulong)MaxFinalizableObjects)
        {
            capacity = (ulong)MaxFinalizableObjects;
            queuePartial = true;
        }
        if (pending > capacity)
            pending = capacity;

        Target.TypeInfo entryType = _target.GetTypeInfo(DataType.SatoriFinalizationEntry);
        ulong valueOffset = (ulong)entryType.Fields[nameof(Data.SatoriFinalizationEntry.Value)].Offset;
        ulong versionOffset = (ulong)entryType.Fields[nameof(Data.SatoriFinalizationEntry.Version)].Offset;
        ulong entrySize = entryType.Size!.Value;
        if (entrySize == 0 || capacity == 0 || queue.Data == TargetPointer.Null)
            queuePartial = true;

        for (ulong i = 0; i < pending && i < (ulong)MaxFinalizableObjects &&
            entrySize != 0 && queue.Data != TargetPointer.Null; i++)
        {
            ulong sequence = unchecked(dequeue + i);
            ulong entryAddress = checked(queue.Data.Value + checked((sequence & sizeMask) * entrySize));
            if (!_target.TryReadPointer(entryAddress + valueOffset, out TargetPointer address))
            {
                queuePartial = true;
                continue;
            }

            TargetNUInt version = _target.ReadNUInt(entryAddress + versionOffset);
            if (version.Value != unchecked(sequence + 1))
            {
                queuePartial = true;
                continue;
            }

            if (address == TargetPointer.Null)
                continue;

            int generation = ((IGC)this).TryGetHeapRange(address, out GCHeapRange range) ? range.Generation : -1;
            GCFinalizableObjectFlags flags = queuePartial || generation < 0
                ? GCFinalizableObjectFlags.Partial
                : GCFinalizableObjectFlags.None;
            flags |= GetCriticalFinalizerFlags(address, criticalFinalizerFlag);
            AddFinalizableObject(objects, new GCFinalizableObject(
                address,
                new TargetPointer(entryAddress + valueOffset),
                generation,
                GCFinalizableObjectState.Ready,
                flags));
        }

        if (queuePartial)
        {
            foreach (ulong address in objects.Keys.ToArray())
            {
                GCFinalizableObject item = objects[address];
                objects[address] = item with { Flags = item.Flags | GCFinalizableObjectFlags.Partial };
            }
        }

        return new GCFinalizationSnapshot(objects.Values.ToList(), !trackersPartial && !queuePartial &&
            objects.Values.All(static item => (item.Flags & GCFinalizableObjectFlags.Partial) == 0));
    }

    private void AddRegisteredObject(
        Dictionary<ulong, GCFinalizableObject> objects,
        TargetPointer address,
        int generation,
        GCFinalizableObjectFlags flags,
        uint criticalFinalizerFlag)
    {
        flags |= GetCriticalFinalizerFlags(address, criticalFinalizerFlag);

        AddFinalizableObject(objects, new GCFinalizableObject(
            address,
            TargetPointer.Null,
            generation,
            GCFinalizableObjectState.Registered,
            flags));
    }

    private GCFinalizableObjectFlags GetCriticalFinalizerFlags(TargetPointer address, uint criticalFinalizerFlag)
    {
        if (!_target.TryReadPointer(address + _methodTableOffset, out TargetPointer rawMethodTable))
            return GCFinalizableObjectFlags.Partial;

        TargetPointer methodTable = new(rawMethodTable.Value & _methodTableMask);
        if (methodTable == TargetPointer.Null)
            return GCFinalizableObjectFlags.Partial;

        Data.MethodTable data = _target.ProcessedData.GetOrAdd<Data.MethodTable>(methodTable);
        return (data.MTFlags & criticalFinalizerFlag) != 0
            ? GCFinalizableObjectFlags.Critical
            : GCFinalizableObjectFlags.None;
    }

    private static void AddFinalizableObject(Dictionary<ulong, GCFinalizableObject> objects, GCFinalizableObject item)
    {
        if (!objects.TryGetValue(item.Address.Value, out GCFinalizableObject existing) ||
            (existing.State == GCFinalizableObjectState.Registered && item.State == GCFinalizableObjectState.Ready))
        {
            objects[item.Address.Value] = item;
        }
    }

    private static void MarkRegisteredObjectsPartial(Dictionary<ulong, GCFinalizableObject> objects)
    {
        foreach (ulong address in objects.Keys.ToArray())
        {
            GCFinalizableObject item = objects[address];
            if (item.State == GCFinalizableObjectState.Registered)
                objects[address] = item with { Flags = item.Flags | GCFinalizableObjectFlags.Partial };
        }
    }

    private TargetPointer GetFreeObjectMethodTable()
    {
        _freeObjectMethodTable ??= _target.Contracts.RuntimeTypeSystem.GetWellKnownMethodTable(WellKnownMethodTable.Free);
        return _freeObjectMethodTable.Value;
    }

    private GCHeapRange CreateRange(Data.SatoriRegion region)
    {
        // An object may be in the middle of its allocation, or a thread may be compacting its local region.
        GCHeapRangeFlags flags = region.UnfinishedAllocationCount != 0 || region.LocalBitmap != TargetPointer.Null
            ? GCHeapRangeFlags.Partial
            : GCHeapRangeFlags.None;

        int generation = region.Generation;
        return new GCHeapRange(region.FirstObject, region.End,
            generation == 3 ? GCHeapRangeKind.NonGC : GCHeapRangeKind.Normal, generation, flags);
    }

    private List<GCHeapRange> GetFrozenRanges()
    {
        if (_frozenRanges is not null)
            return _frozenRanges;

        List<GCHeapRange> ranges = new();
        if (_target.GetTypeInfo(DataType.SatoriGC).Fields.ContainsKey(nameof(Data.SatoriGC.FrozenSegments)))
        {
            HashSet<TargetPointer> visited = new();
            TargetPointer current = GetGC().FrozenSegments;
            while (current != TargetPointer.Null)
            {
                if (!visited.Add(current) || visited.Count > MaxFinalizableTrackerChunks)
                    throw new InvalidOperationException("Invalid Satori frozen segment list.");

                Data.SatoriFrozenSegment segment = _target.ProcessedData.GetOrAdd<Data.SatoriFrozenSegment>(current);
                if (segment.Start.Value >= (ulong)_target.PointerSize &&
                    segment.Start < segment.Allocated && segment.Allocated <= segment.Committed)
                {
                    ranges.Add(new GCHeapRange(segment.Start, segment.Allocated, GCHeapRangeKind.NonGC, 3, GCHeapRangeFlags.None));
                }
                current = segment.Next;
            }
        }
        _frozenRanges = ranges;
        return ranges;
    }

    private IEnumerable<GCHeapObject> EnumerateFrozenObjects(GCHeapRange range, TargetPointer startAt)
    {
        LinearReadCache cache = new(_target);
        ulong end = range.End.Value;
        for (ulong current = startAt.Value; current < end;)
        {
            if (!TryReadObject(cache, current, out TargetPointer methodTable, out ulong size) || size > end - current)
            {
                yield return new GCHeapObject(current, TargetPointer.Null, 0);
                yield break;
            }

            yield return new GCHeapObject(current, methodTable, size);
            current += size;
        }
    }

    private IEnumerable<GCHeapObject> EnumerateObjects(TargetPointer regionAddress, Data.SatoriRegion region, TargetPointer startAt)
    {
        // Objects start only in the first granule of a region. The rest of a huge region is its only object.
        ulong objectStartLimit = Math.Min(regionAddress.Value + _regionGranularity, region.End.Value);
        ulong regionEnd = region.End.Value;
        Dictionary<ulong, ulong> allocContexts = GetAllocContexts();
        LinearReadCache cache = new(_target);

        ulong current = startAt.Value;
        while (true)
        {
            current = SkipAllocationGaps(current, region, allocContexts);
            if (current >= objectStartLimit)
                yield break;

            if (!TryReadObject(cache, current, out TargetPointer methodTable, out ulong size) || current + size > regionEnd)
            {
                yield return new GCHeapObject(current, TargetPointer.Null, 0);
                yield break;
            }

            yield return new GCHeapObject(current, methodTable, size);
            current += size;
        }
    }

    // Skips the unparseable allocation context of a thread, which is followed by the allocation window of the region.
    private ulong SkipAllocationGaps(ulong address, Data.SatoriRegion region, Dictionary<ulong, ulong> allocContexts)
    {
        for (int i = 0; i < MaxAllocationGapHops; i++)
        {
            if (allocContexts.TryGetValue(address, out ulong limit) && limit >= address && limit != region.AllocStart.Value)
            {
                // A context allocating from a shared region reserves MinFreeSize past its limit
                // to format the unused space as a free object when it is done.
                address = limit + _minFreeSize;
            }
            else if (allocContexts.TryGetValue(address, out limit) && limit > address)
            {
                // The context owns the region; its limit is the start of the region allocation window.
                address = limit;
            }
            else if (region.AllocEnd != TargetPointer.Null && address == region.AllocStart.Value && region.AllocEnd.Value > address)
            {
                address = region.AllocEnd.Value;
            }
            else
            {
                break;
            }
        }

        return address;
    }

    private bool TryReadObject(LinearReadCache cache, ulong address, out TargetPointer methodTable, out ulong size)
    {
        size = 0;
        if (!cache.TryReadPointer(address + _methodTableOffset, out methodTable))
            return false;

        methodTable = methodTable.Value & _methodTableMask;
        if (methodTable == TargetPointer.Null || !TryGetObjectTypeInfo(methodTable, out ObjectTypeInfo typeInfo))
            return false;

        size = typeInfo.BaseSize;
        if (typeInfo.ComponentSize != 0)
        {
            if (!cache.TryReadUInt32(address + typeInfo.NumComponentsOffset, out uint numComponents))
                return false;

            size += (ulong)typeInfo.ComponentSize * numComponents;
        }

        ulong alignment = (ulong)_target.PointerSize - 1;
        size = (size + alignment) & ~alignment;
        return size >= _minObjectSize;
    }

    private bool TryGetObjectTypeInfo(TargetPointer methodTable, out ObjectTypeInfo typeInfo)
    {
        if (!_objectTypes.TryGetValue(methodTable.Value, out ObjectTypeInfo? cached))
        {
            cached = ComputeObjectTypeInfo(methodTable);
            _objectTypes[methodTable.Value] = cached;
        }

        typeInfo = cached.GetValueOrDefault();
        return cached.HasValue;
    }

    private ObjectTypeInfo? ComputeObjectTypeInfo(TargetPointer methodTable)
    {
        try
        {
            IRuntimeTypeSystem rts = _target.Contracts.RuntimeTypeSystem;
            ITypeHandle handle = rts.GetTypeHandle(methodTable);
            ulong baseSize = rts.GetBaseSize(handle);
            uint componentSize = rts.GetComponentSize(handle);
            uint numComponentsOffset = 0;
            if (componentSize != 0)
            {
                if (rts.IsArray(handle, out _) || rts.IsFreeObjectMethodTable(handle))
                    numComponentsOffset = _numComponentsOffsetArray;
                else if (rts.IsString(handle))
                    numComponentsOffset = _numComponentsOffsetString;
                else
                    return null;
            }

            return new ObjectTypeInfo(baseSize, componentSize, numComponentsOffset);
        }
        catch (System.Exception)
        {
            // Not a valid method table, the heap is not parseable here.
            return null;
        }
    }

    private Dictionary<ulong, ulong> GetAllocContexts()
    {
        if (_allocContexts is not null)
            return _allocContexts;

        Dictionary<ulong, ulong> contexts = new();

        IThread thread = _target.Contracts.Thread;
        ThreadStoreData store = thread.GetThreadStoreData();
        TargetPointer current = store.FirstThread;
        int safety = store.ThreadCount;
        while (current != TargetPointer.Null && safety-- > 0)
        {
            ThreadData td = thread.GetThreadData(current);
            if (td.AllocContextPointer != TargetPointer.Null)
                contexts[td.AllocContextPointer.Value] = td.AllocContextLimit.Value;
            current = td.NextThread;
        }

        ((IGC)this).GetGlobalAllocationContext(out TargetPointer globalAllocPtr, out TargetPointer globalAllocLimit);
        if (globalAllocPtr != TargetPointer.Null)
            contexts[globalAllocPtr.Value] = globalAllocLimit.Value;

        _allocContexts = contexts;
        return contexts;
    }

    private bool TryGetRegion(TargetPointer address, out TargetPointer regionAddress)
    {
        regionAddress = TargetPointer.Null;
        TargetPointer heapAddress = GetHeapAddress();
        Data.SatoriHeap heap = _target.ProcessedData.GetOrAdd<Data.SatoriHeap>(heapAddress);
        ulong mapIndex = address.Value >> _pageBits;
        if (mapIndex == 0 || mapIndex >= heap.UsedMapLength.Value)
            return false;

        if (!_target.TryReadPointer(heapAddress + _pageMapOffset + mapIndex * (ulong)_target.PointerSize, out TargetPointer pageAddress)
            || pageAddress == TargetPointer.Null)
        {
            return false;
        }

        Data.SatoriPage page = _target.ProcessedData.GetOrAdd<Data.SatoriPage>(pageAddress);
        if (address < page.FirstRegion || address >= page.End)
            return false;

        ulong granule = (address.Value - pageAddress.Value) >> _regionBits;
        for (int i = 0; i < MaxRegionMapHops; i++)
        {
            if (!_target.TryRead(page.RegionMap + granule, out byte entry))
                return false;

            if (entry == 1)
            {
                regionAddress = pageAddress + (granule << _regionBits);
                return true;
            }

            if (entry == 0)
                return false;

            ulong back = 1UL << (entry - 2);
            if (back > granule)
                return false;

            granule -= back;
        }

        return false;
    }

    private IEnumerable<TargetPointer> EnumerateRegions()
    {
        foreach (TargetPointer pageAddress in EnumeratePages())
        {
            Data.SatoriPage page = _target.ProcessedData.GetOrAdd<Data.SatoriPage>(pageAddress);
            ulong granuleCount = (page.End.Value - pageAddress.Value) >> _regionBits;
            byte[] regionMap = new byte[granuleCount];
            _target.ReadBuffer(page.RegionMap, regionMap);

            ulong firstGranule = (page.FirstRegion.Value - pageAddress.Value) >> _regionBits;
            for (ulong granule = firstGranule; granule < granuleCount; granule++)
            {
                if (regionMap[granule] == 1)
                    yield return pageAddress + (granule << _regionBits);
            }
        }
    }

    private List<TargetPointer> EnumeratePages()
    {
        TargetPointer heapAddress = GetHeapAddress();
        Data.SatoriHeap heap = _target.ProcessedData.GetOrAdd<Data.SatoriHeap>(heapAddress);
        ulong usedLength = heap.UsedMapLength.Value;
        int pointerSize = _target.PointerSize;
        byte[] chunk = new byte[PageMapChunkLength * pointerSize];

        // Map entry 0 is never used. A large page has an entry for every page granule it covers,
        // it is reported at the entry of its first granule.
        List<TargetPointer> pages = new();
        for (ulong chunkStart = 1; chunkStart < usedLength; chunkStart += PageMapChunkLength)
        {
            int count = (int)Math.Min((ulong)PageMapChunkLength, usedLength - chunkStart);
            Span<byte> bytes = chunk.AsSpan(0, count * pointerSize);
            _target.ReadBuffer(heapAddress + _pageMapOffset + chunkStart * (ulong)pointerSize, bytes);
            for (int i = 0; i < count; i++)
            {
                TargetPointer page = _target.ReadPointerFromSpan(bytes.Slice(i * pointerSize, pointerSize));
                ulong mapIndex = chunkStart + (ulong)i;
                if (page != TargetPointer.Null && page.Value == mapIndex << _pageBits)
                    pages.Add(page);
            }
        }

        return pages;
    }

    private TargetPointer GetHeapAddress() => GetGC().Heap;

    private Data.SatoriGC GetGC()
    {
        TargetPointer gcInstance = _target.ReadPointer(_target.ReadGlobalPointer(Constants.Globals.SatoriGCInstance));
        return _target.ProcessedData.GetOrAdd<Data.SatoriGC>(gcInstance);
    }
}
