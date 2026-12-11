// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Linq;
using Microsoft.Diagnostics.DataContractReader.Contracts.GCHelpers;

namespace Microsoft.Diagnostics.DataContractReader.Contracts;

internal sealed class GC_Lxr_1 : IGC
{
    private const int MaxEntries = 1 << 20;
    private readonly Target _target;
    private readonly GCHandleTable _handles;
    private readonly ulong _finalizerCriticalBit;
    private readonly ulong _finalizerChunkCapacity;
    private readonly ulong _wordArraySize;
    private readonly ulong _headerSize;
    private readonly ulong _blockBytes;
    private readonly ulong _lineBytes;
    private readonly bool _walkStarts;
    private List<GCHeapRange>? _ranges;
    private List<GCHeapObject>? _youngObjects;
    private GCFinalizationSnapshot? _finalizationSnapshot;

    internal GC_Lxr_1(Target target)
    {
        if (target.PointerSize != sizeof(ulong))
            throw new PlatformNotSupportedException("LXR requires a 64-bit target.");

        _target = target;
        _handles = new GCHandleTable(target);
        _headerSize = target.ReadGlobal<uint>(Constants.Globals.LxrObjectHeaderSize);
        _blockBytes = target.ReadGlobal<uint>(Constants.Globals.LxrBlockBytes);
        _lineBytes = target.ReadGlobal<uint>(Constants.Globals.LxrLineBytes);
        _walkStarts = target.ReadGlobal<byte>(Constants.Globals.LxrObjectStartWalk) != 0;
        _finalizerCriticalBit = target.ReadGlobal<ulong>(Constants.Globals.LxrFinalizerCriticalBit);
        _finalizerChunkCapacity = target.ReadGlobal<uint>(Constants.Globals.LxrFinalizerChunkCapacity);
        _wordArraySize = target.ReadGlobal<uint>(Constants.Globals.LxrWordArraySize);
        if (_headerSize < sizeof(uint) || _blockBytes == 0 || (_blockBytes & (_blockBytes - 1)) != 0 ||
            _lineBytes == 0 || (_lineBytes & (_lineBytes - 1)) != 0)
        {
            throw new InvalidOperationException("Invalid LXR heap geometry.");
        }
    }

    public void Flush(FlushScope scope)
    {
        _ranges = null;
        _youngObjects = null;
        _finalizationSnapshot = null;
    }

    private Data.LxrHeap Heap => _target.ProcessedData.GetOrAdd<Data.LxrHeap>(
        _target.ReadPointer(_target.ReadGlobalPointer(Constants.Globals.LxrGCInstance)));

    private Data.LxrEngine Engine => _target.ProcessedData.GetOrAdd<Data.LxrEngine>(Heap.Engine);

    string[] IGC.GetGCIdentifiers() => [GCIdentifiers.Lxr];
    GCHeapModel IGC.GetHeapModel() => GCHeapModel.Ranges;
    uint IGC.GetGCHeapCount() => 1;
    uint IGC.GetMaxGeneration() => 2;
    private bool IsMutatorPhase
        => Heap.InGC == 0 && Engine.Phase == _target.ReadGlobal<byte>(Constants.Globals.LxrMutatorPhase);

    bool IGC.GetGCStructuresValid()
        => IsMutatorPhase && GetRanges().All(static r => (r.Flags & GCHeapRangeFlags.Partial) == 0);

    uint IGC.GetCurrentGCState() => 0;
    bool IGC.TryGetGCDynamicAdaptationMode(out int mode) { mode = 0; return false; }
    IEnumerable<TargetPointer> IGC.GetGCHeaps() => [];
    IReadOnlyList<TargetNUInt> IGC.GetGlobalMechanisms() => [];
    IReadOnlyList<GCMemoryRegionData> IGC.GetGCBookkeepingMemoryRegions() => [];
    IReadOnlyList<GCMemoryRegionData> IGC.GetGCFreeRegions() => [];
    void IGC.GetGlobalAllocationContext(out TargetPointer allocPtr, out TargetPointer allocLimit)
    {
        allocPtr = TargetPointer.Null;
        allocLimit = TargetPointer.Null;
    }

    void IGC.GetGCBounds(out TargetPointer minAddr, out TargetPointer maxAddr)
    {
        List<GCHeapRange> ranges = GetRanges();
        minAddr = ranges.Count == 0 ? TargetPointer.Null : ranges[0].Start;
        maxAddr = ranges.Count == 0 ? TargetPointer.Null : ranges[^1].End;
    }

    List<HandleData> IGC.GetHandles(HandleType[] types) => _handles.GetHandles(types, 1);
    HandleType[] IGC.GetSupportedHandleTypes() => _handles.GetSupportedHandleTypes();
    HandleType[] IGC.GetHandleTypes(uint[] types) => _handles.GetHandleTypes(types);
    TargetNUInt IGC.GetHandleExtraInfo(TargetPointer handle) => _handles.GetHandleExtraInfo(handle);
    IReadOnlyList<GCMemoryRegionData> IGC.GetHandleTableMemoryRegions() => _handles.GetHandleTableMemoryRegions(1);

    IEnumerable<GCHeapRange> IGC.EnumerateHeapRanges() => GetRanges();

    IEnumerable<TargetSpan> IGC.EnumerateHeapCaptureRegions()
    {
        Data.LxrEngine engine = Engine;
        if (engine.Arena != TargetPointer.Null && engine.ImmixCapacity.Value != 0)
        {
            ulong start = engine.Arena.Value;
            ulong end = checked(start + engine.ImmixCapacity.Value);
            yield return new TargetSpan(start, end - start);
            yield return GetMetadataSpan(engine.Counts, start, end);
            yield return GetMetadataSpan(_walkStarts ? GetStraddlesAddress() : engine.Starts, start, end);
            _ = GetYoungSpans();
        }

        _target.TryReadGlobal<uint>(Constants.Globals.LxrLargePageBytes, out uint? pageBytes);
        foreach (Data.LxrLargeSpan span in EnumerateLargeSpans())
        {
            if (!IsActiveLargeSpan(span) || span.Object == TargetPointer.Null)
                continue;
            yield return pageBytes is > 0
                ? new TargetSpan(span.PageStart, checked(span.PageCount.Value * pageBytes.Value))
                : new TargetSpan(span.Object, span.ObjectBytes.Value);
        }

        foreach (GCHeapRange range in EnumerateFrozenRanges())
            yield return new TargetSpan(range.Start - _headerSize, range.End - range.Start);
    }

    private TargetSpan GetMetadataSpan(TargetPointer accessor, ulong start, ulong end)
    {
        Data.LxrMetadata metadata = _target.ProcessedData.GetOrAdd<Data.LxrMetadata>(accessor);
        ValidateMetadata(metadata);
        ulong bits = 1UL << metadata.LogBits;
        ulong firstWord = checked((start >> metadata.LogBytes) * bits) / 64;
        ulong lastWord = checked(((end - 1) >> metadata.LogBytes) * bits) / 64;
        return new TargetSpan(checked(metadata.Base.Value + firstWord * sizeof(ulong)),
            checked((lastWord - firstWord + 1) * sizeof(ulong)));
    }

    IEnumerable<GCFinalizableObject> IGC.EnumerateFinalizableObjects()
        => ((IGC)this).GetFinalizationSnapshot().Objects;

    GCFinalizationSnapshot IGC.GetFinalizationSnapshot()
        => _finalizationSnapshot ??= ReadFinalizationSnapshot();

    bool IGC.TryGetOutOfMemoryInfo(out GCOutOfMemoryInfo info)
    {
        info = default;
        // Use a fresh view and bracket all payload reads with independent sequence reads.
        Data.LxrOutOfMemoryInfo record = new(_target, Heap.OutOfMemoryInfo);
        TargetPointer sequenceAddress = record.Address + (ulong)Data.LxrOutOfMemoryInfo.GetSequenceOffset(_target);
        uint sequence = _target.Read<uint>(sequenceAddress);
        if (sequence == 0 || (sequence & 1) != 0 || record.Reason == 0 || record.DetailCount > 8)
            return false;

        (string Reason, string[] DetailNames) oomDetails = record.Reason switch
        {
            1 => ("Too many concurrent mutator contexts.", ["Mutator limit"]),
            2 => ("The process or job commit limit prevented heap growth.", [
                "Committed bytes", "Commit limit bytes", "Refused commit bytes", "Commit headroom bytes",
                "Immix capacity bytes", "Large-object capacity bytes", "Native-plane committed bytes"]),
            3 => ("The native metadata limit prevented heap growth.", [
                "Refused native-plane bytes", "Native-plane limit bytes", "Committed native-plane bytes",
                "Immix capacity bytes", "Immix reservation bytes", "Large-object capacity bytes", "Large-object reservation bytes"]),
            4 => ("The operating system could not commit memory for the heap.", [
                "Immix capacity bytes", "Immix reservation bytes", "Large-object capacity bytes", "Large-object reservation bytes"]),
            5 => ("The managed heap hard limit was reached.", ["Managed heap limit bytes", "Admitted heap bytes"]),
            6 => ("The large-object space reached its reservation limit.", [
                "Large-object capacity bytes", "Large-object reservation bytes", "Requested bytes"]),
            7 => ("The Immix space reached its reservation limit.", ["Immix capacity bytes", "Immix reservation bytes"]),
            8 => ("No free heap space was available; fragmentation may have prevented the allocation.", [
                "Requested bytes", "Immix capacity bytes", "Immix reservation bytes",
                "Large-object capacity bytes", "Large-object reservation bytes"]),
            9 => ("Heap growth was refused or could not commit storage.", [
                "Immix capacity bytes", "Immix reservation bytes", "Large-object capacity bytes", "Large-object reservation bytes"]),
            _ => ($"Unknown LXR out-of-memory reason ({record.Reason}).", []),
        };
        string reason = oomDetails.Reason;
        string[] detailNames = oomDetails.DetailNames;
        if (record.DetailCount > (uint)detailNames.Length)
            return false;

        GCOutOfMemoryDetail[] details = new GCOutOfMemoryDetail[record.DetailCount];
        for (int i = 0; i < details.Length; i++)
        {
            ulong value = _target.Read<ulong>(record.Details + (ulong)i * sizeof(ulong));
            details[i] = new GCOutOfMemoryDetail(detailNames[i], value);
        }

        GCOutOfMemoryInfo snapshot = new(
            reason,
            record.RequestedSize,
            record.GcCount,
            (record.Flags & 1) != 0,
            (record.Flags & 2) != 0,
            details);
        if (_target.Read<uint>(sequenceAddress) != sequence)
            return false;

        info = snapshot;
        return true;
    }

    bool IGC.TryGetHeapRange(TargetPointer address, out GCHeapRange range)
    {
        // The list is sorted and non-overlapping, including the individual LOS allocations.
        List<GCHeapRange> ranges = GetRanges();
        int low = 0, high = ranges.Count;
        while (low < high)
        {
            int middle = low + (high - low) / 2;
            if (ranges[middle].End <= address)
                low = middle + 1;
            else
                high = middle;
        }

        range = low < ranges.Count ? ranges[low] : default;
        return low < ranges.Count && address >= range.Start;
    }

    private List<GCHeapRange> GetRanges()
    {
        if (_ranges is not null)
            return _ranges;

        Data.LxrEngine engine = Engine;
        GCHeapRangeFlags flags = IsMutatorPhase ? GCHeapRangeFlags.None : GCHeapRangeFlags.Partial;
        List<GCHeapRange> ranges = new();
        if (engine.Arena != TargetPointer.Null && engine.ImmixCapacity.Value != 0)
        {
            ranges.Add(new GCHeapRange(checked(engine.Arena.Value + _headerSize),
                checked(engine.Arena.Value + engine.ImmixCapacity.Value + _headerSize), GCHeapRangeKind.Normal, 2, flags));
        }

        foreach (Data.LxrLargeSpan span in EnumerateLargeSpans())
        {
            if ((span.Version & 1) != 0)
                flags |= GCHeapRangeFlags.Partial;
            if (IsActiveLargeSpan(span))
            {
                ulong start = checked(span.Object.Value + _headerSize);
                ulong end = checked(start + span.ObjectBytes.Value);
                if (span.Object != TargetPointer.Null && end > start)
                    ranges.Add(new GCHeapRange(start, end, GCHeapRangeKind.Large, 2, flags));
            }
        }

        ranges.AddRange(EnumerateFrozenRanges());
        ranges.Sort(static (a, b) => a.Start.Value.CompareTo(b.Start.Value));
        for (int i = 0; i < ranges.Count; i++)
        {
            GCHeapRange range = ranges[i];
            if (i != 0 && range.Start < ranges[i - 1].End)
                throw new InvalidOperationException("Overlapping LXR heap ranges.");
            ranges[i] = new GCHeapRange(range.Start, range.End, range.Kind, range.Generation, flags);
        }
        _ranges = ranges;
        return ranges;
    }

    private IEnumerable<Data.LxrLargeSpan> EnumerateLargeSpans()
    {
        HashSet<ulong> visited = new();
        TargetPointer current = Engine.LargeSpans;
        while (current != TargetPointer.Null)
        {
            if (!visited.Add(current.Value) || visited.Count > MaxEntries)
                throw new InvalidOperationException("Invalid LXR large-object span list.");

            Data.LxrLargeSpan span = _target.ProcessedData.GetOrAdd<Data.LxrLargeSpan>(current);
            yield return span;
            current = span.Next;
        }
    }

    private bool IsActiveLargeSpan(Data.LxrLargeSpan span)
        => (span.Version & 1) == 0 && span.State == _target.ReadGlobal<byte>(Constants.Globals.LxrActiveSpanState);

    private IEnumerable<GCHeapRange> EnumerateFrozenRanges()
    {
        if (!_target.TryReadGlobal<uint>(Constants.Globals.LxrFrozenSegmentCount, out uint? count))
            yield break;

        const byte ActiveFrozenSegment = 2;
        TargetPointer table = Heap.FrozenSegments;
        ulong stride = _target.GetTypeInfo(DataType.LxrFrozenSegment).Size!.Value;
        if (stride == 0 || count.Value > MaxEntries)
            throw new InvalidOperationException("Invalid LXR frozen segment table.");

        for (ulong i = 0; i < count.Value; i++)
        {
            Data.LxrFrozenSegment segment = _target.ProcessedData.GetOrAdd<Data.LxrFrozenSegment>(checked(table.Value + i * stride));
            if (segment.State == ActiveFrozenSegment && segment.Start.Value >= _headerSize &&
                segment.Start < segment.Allocated && segment.Allocated <= segment.Committed)
            {
                yield return new GCHeapRange(segment.Start, segment.Allocated, GCHeapRangeKind.NonGC, int.MaxValue, GCHeapRangeFlags.None);
            }
        }
    }

    private GCFinalizationSnapshot ReadFinalizationSnapshot()
    {
        Data.LxrFinalizerRegistry registry = _target.ProcessedData.GetOrAdd<Data.LxrFinalizerRegistry>(Heap.FinalizerRegistry);
        TargetPointer registryAddress = Heap.FinalizerRegistry;
        bool partial = Heap.InGC != 0;
        HashSet<ulong> released = new();
        ReadAppendList(registry.Released, value =>
        {
            ulong address = value & ~_finalizerCriticalBit;
            if (address == 0)
                partial = true;
            else
                released.Add(address);
        }, ref partial);

        Dictionary<ulong, GCFinalizableObject> objects = new();
        ReadWordArray(registry.Entries, (value, _) =>
        {
            ulong address = value & ~_finalizerCriticalBit;
            if (address == 0)
            {
                partial = true;
                return;
            }
            if (!released.Contains(address))
                AddFinalizableObject(objects, address, TargetPointer.Null, GCFinalizableObjectState.Registered,
                    (value & _finalizerCriticalBit) != 0, partial);
        }, ref partial);

        ReadAppendList(registry.New, value =>
        {
            ulong address = value & ~_finalizerCriticalBit;
            if (address == 0)
            {
                partial = true;
                return;
            }
            AddFinalizableObject(objects, address, TargetPointer.Null, GCFinalizableObjectState.Registered,
                (value & _finalizerCriticalBit) != 0, partial);
        }, ref partial);

        Target.TypeInfo registryType = _target.GetTypeInfo(DataType.LxrFinalizerRegistry);
        ulong readyOffset = (ulong)registryType.Fields[nameof(Data.LxrFinalizerRegistry.Ready)].Offset;
        ulong readyHeadOffset = (ulong)registryType.Fields[nameof(Data.LxrFinalizerRegistry.ReadyHead)].Offset;
        TargetPointer readyAddress = registryAddress + readyOffset;
        TargetPointer readyHeadAddress = registryAddress + readyHeadOffset;
        for (ulong listIndex = 0; listIndex < 2; listIndex++)
        {
            TargetPointer arrayAddress = readyAddress + listIndex * _wordArraySize;
            Data.LxrWordArray array = _target.ProcessedData.GetOrAdd<Data.LxrWordArray>(arrayAddress);
            ulong head = _target.ReadNUInt(readyHeadAddress + listIndex * (ulong)_target.PointerSize).Value;
            ulong count = array.Size.Value;
            if ((count != 0 && array.Data == TargetPointer.Null) || count > array.Capacity.Value || count > MaxEntries || head > count)
            {
                partial = true;
                count = Math.Min(Math.Min(count, array.Capacity.Value), (ulong)MaxEntries);
                head = Math.Min(head, count);
            }

            for (ulong i = head; i < count; i++)
            {
                TargetPointer slot = array.Data + i * (ulong)_target.PointerSize;
                if (!_target.TryReadPointer(slot, out TargetPointer raw))
                {
                    partial = true;
                    continue;
                }

                ulong value = raw.Value;
                ulong address = value & ~_finalizerCriticalBit;
                if (address == 0)
                {
                    partial = true;
                    continue;
                }

                AddFinalizableObject(objects, address, slot, GCFinalizableObjectState.Ready,
                    listIndex != 0 || (value & _finalizerCriticalBit) != 0, partial);
            }
        }

        if (partial)
        {
            foreach (ulong address in objects.Keys.ToArray())
            {
                GCFinalizableObject item = objects[address];
                objects[address] = item with { Flags = item.Flags | GCFinalizableObjectFlags.Partial };
            }
        }

        return new GCFinalizationSnapshot(objects.Values.ToList(), !partial);
    }

    private void ReadAppendList(TargetPointer listAddress, Action<ulong> visit, ref bool partial)
    {
        Data.LxrAppendList list = _target.ProcessedData.GetOrAdd<Data.LxrAppendList>(listAddress);
        TargetPointer chunkAddress = list.Head;
        HashSet<ulong> visited = new();
        int total = 0;
        while (chunkAddress != TargetPointer.Null && visited.Count < MaxEntries && total < MaxEntries)
        {
            if (!visited.Add(chunkAddress.Value))
            {
                partial = true;
                break;
            }

            Data.LxrAppendChunk chunk = _target.ProcessedData.GetOrAdd<Data.LxrAppendChunk>(chunkAddress);
            ulong count = chunk.Count.Value;
            if (count > _finalizerChunkCapacity)
            {
                count = _finalizerChunkCapacity;
                partial = true;
            }
            if ((ulong)total + count > MaxEntries)
            {
                count = (ulong)(MaxEntries - total);
                partial = true;
            }

            for (ulong i = 0; i < count; i++, total++)
            {
                if (!_target.TryReadPointer(chunk.Entries + i * (ulong)_target.PointerSize, out TargetPointer entry))
                {
                    partial = true;
                    continue;
                }

                if (entry == TargetPointer.Null)
                {
                    partial = true;
                    continue;
                }

                visit(entry.Value);
            }

            chunkAddress = chunk.Next;
        }

        if (chunkAddress != TargetPointer.Null)
            partial = true;
        if (list.Chunks.Value != (ulong)visited.Count)
            partial = true;
    }

    private void ReadWordArray(TargetPointer arrayAddress, Action<ulong, TargetPointer> visit, ref bool partial)
    {
        Data.LxrWordArray array = _target.ProcessedData.GetOrAdd<Data.LxrWordArray>(arrayAddress);
        ulong count = array.Size.Value;
        if ((count != 0 && array.Data == TargetPointer.Null) || count > array.Capacity.Value || count > MaxEntries)
        {
            partial = true;
            count = Math.Min(Math.Min(count, array.Capacity.Value), (ulong)MaxEntries);
        }

        for (ulong i = 0; i < count; i++)
        {
            TargetPointer slot = array.Data + i * (ulong)_target.PointerSize;
            if (!_target.TryReadPointer(slot, out TargetPointer value))
            {
                partial = true;
                continue;
            }

            visit(value.Value, slot);
        }
    }

    private static void AddFinalizableObject(
        Dictionary<ulong, GCFinalizableObject> objects,
        ulong address,
        TargetPointer rootAddress,
        GCFinalizableObjectState state,
        bool critical,
        bool partial)
    {
        GCFinalizableObjectFlags flags = (critical ? GCFinalizableObjectFlags.Critical : GCFinalizableObjectFlags.None) |
            (partial ? GCFinalizableObjectFlags.Partial : GCFinalizableObjectFlags.None);
        GCFinalizableObject item = new(new TargetPointer(address), rootAddress, 2, state, flags);
        if (!objects.TryGetValue(address, out GCFinalizableObject existing) ||
            (existing.State == GCFinalizableObjectState.Registered && state == GCFinalizableObjectState.Ready))
        {
            objects[address] = item;
        }
    }

    IEnumerable<GCHeapObject> IGC.EnumerateObjects(GCHeapRange range, TargetPointer startAt)
    {
        ulong first = Math.Max(range.Start.Value, startAt.Value);
        LinearReadCache cache = new(_target);
        if (range.Kind == GCHeapRangeKind.Large)
        {
            if (first == range.Start.Value)
                yield return ReadObject(cache, range.Start, range.End);
            yield break;
        }
        if (range.Kind == GCHeapRangeKind.NonGC)
        {
            for (ulong current = first; current < range.End;)
            {
                GCHeapObject obj = ReadObject(cache, current, range.End);
                yield return obj;
                if (!obj.IsValid)
                    yield break;
                current += obj.Size;
            }
            yield break;
        }

        using IEnumerator<GCHeapObject> mature = EnumerateCounted(range, first, cache).GetEnumerator();
        using IEnumerator<GCHeapObject> young = EnumerateYoung(first, range.End.Value).GetEnumerator();
        bool hasMature = mature.MoveNext(), hasYoung = young.MoveNext();
        while (hasMature || hasYoung)
        {
            if (!hasYoung || (hasMature && mature.Current.Address < young.Current.Address))
            {
                yield return mature.Current;
                hasMature = mature.MoveNext();
            }
            else
            {
                // A promoted object may still be in a young span.
                if (hasMature && mature.Current.Address == young.Current.Address)
                    hasMature = mature.MoveNext();
                yield return young.Current;
                hasYoung = young.MoveNext();
            }
        }
    }

    private IEnumerable<GCHeapObject> EnumerateYoung(ulong first, ulong end)
    {
        List<GCHeapObject> objects = GetYoungObjects();
        int low = 0, high = objects.Count;
        while (low < high)
        {
            int middle = low + (high - low) / 2;
            if (objects[middle].Address < first)
                low = middle + 1;
            else
                high = middle;
        }
        for (int i = low; i < objects.Count && objects[i].Address < end; i++)
            yield return objects[i];
    }

    private IEnumerable<GCHeapObject> EnumerateCounted(GCHeapRange range, ulong first, LinearReadCache objectCache)
    {
        Data.LxrEngine engine = Engine;
        Data.LxrMetadata counts = _target.ProcessedData.GetOrAdd<Data.LxrMetadata>(engine.Counts);
        Data.LxrMetadata starts = _walkStarts ? counts : _target.ProcessedData.GetOrAdd<Data.LxrMetadata>(engine.Starts);
        Data.LxrMetadata? straddles = _walkStarts ? _target.ProcessedData.GetOrAdd<Data.LxrMetadata>(GetStraddlesAddress()) : null;
        ValidateMetadata(starts);
        int bits = 1 << starts.LogBits;
        ulong mask = bits == 64 ? ulong.MaxValue : (1UL << bits) - 1;
        ulong slotBytes = 1UL << starts.LogBytes;
        ulong header = (Math.Max(first, range.Start.Value) - _headerSize + slotBytes - 1) & ~(slotBytes - 1);
        ulong end = range.End.Value - _headerSize;
        LinearReadCache metadataCache = new(_target);
        LinearReadCache countCache = new(_target);
        while (header < end)
        {
            ulong entry = header >> starts.LogBytes;
            ulong bitIndex = checked(entry * (ulong)bits);
            ulong wordAddress = checked(starts.Base.Value + (bitIndex / 64) * sizeof(ulong));
            if (!metadataCache.TryReadPointer(wordAddress, out TargetPointer raw))
                throw new InvalidOperationException($"Could not read LXR object-start metadata at {wordAddress:x}.");
            int shift = (int)(bitIndex % 64);
            ulong word = raw.Value >> shift;
            for (; shift < 64 && header < end; shift += bits, header += slotBytes, word = bits == 64 ? 0 : word >> bits)
            {
                if ((word & mask) == 0)
                    continue;
                if (!_walkStarts && ReadMetadata(counts, header, countCache) == 0)
                    continue;
                if (straddles is not null && (header & (_lineBytes - 1)) == 0 && ReadMetadata(straddles, header, countCache) != 0)
                    continue;
                // Copy sources keep their method table but lose their array/string length.
                if (!objectCache.TryReadUInt32(header + _headerSize - sizeof(uint), out uint sync) || (sync & engine.ForwardingMask) != 0)
                    continue;

                ulong blockEnd = checked((header & ~(_blockBytes - 1)) + _blockBytes + _headerSize);
                yield return ReadObject(objectCache, header + _headerSize, blockEnd);
            }
        }
    }

    private static void ValidateMetadata(Data.LxrMetadata metadata)
    {
        if (metadata.Base == TargetPointer.Null || metadata.LogBits > 6 || metadata.LogBytes > 15)
            throw new InvalidOperationException("Invalid LXR side-metadata accessor.");
    }

    private TargetPointer GetStraddlesAddress()
        => Heap.Engine + (ulong)_target.GetTypeInfo(DataType.LxrEngine).Fields["Straddles"].Offset;

    private static ulong ReadMetadata(Data.LxrMetadata metadata, ulong address, LinearReadCache cache)
    {
        ValidateMetadata(metadata);
        int bits = 1 << metadata.LogBits;
        ulong bit = checked((address >> metadata.LogBytes) * (ulong)bits);
        ulong wordAddress = checked(metadata.Base.Value + (bit / 64) * sizeof(ulong));
        if (!cache.TryReadPointer(wordAddress, out TargetPointer word))
            throw new InvalidOperationException($"Could not read LXR side metadata at {wordAddress:x}.");

        ulong mask = bits == 64 ? ulong.MaxValue : (1UL << bits) - 1;
        return (word.Value >> (int)(bit % 64)) & mask;
    }

    private List<GCHeapObject> GetYoungObjects()
    {
        if (_youngObjects is not null)
            return _youngObjects;

        SortedDictionary<ulong, GCHeapObject> objects = new();
        LinearReadCache cache = new(_target);
        foreach ((ulong start, ulong end) in GetYoungSpans())
        {
            for (ulong cursor = start; cursor < end;)
            {
                GCHeapObject obj = ReadObject(cache, checked(cursor + _headerSize), checked(end + _headerSize));
                objects[obj.Address.Value] = obj;
                if (!obj.IsValid)
                    break;
                cursor = checked(cursor + obj.Size);
            }
        }
        _youngObjects = objects.Values.ToList();
        return _youngObjects;
    }

    private List<(ulong Start, ulong End)> GetYoungSpans()
    {
        Data.LxrEngine engine = Engine;
        List<(ulong Start, ulong End)> spans = new();
        AddSpans(engine.YoungSpans);
        AddSpans(engine.DetachedSpans);
        ulong mutatorSize = _target.GetTypeInfo(DataType.LxrMutator).Size!.Value;
        if (engine.MutatorCount.Value > MaxEntries)
            throw new InvalidOperationException("Invalid LXR mutator count.");
        for (ulong i = 0; i < engine.MutatorCount.Value; i++)
        {
            Data.LxrMutator mutator = _target.ProcessedData.GetOrAdd<Data.LxrMutator>(checked(engine.Mutators.Value + i * mutatorSize));
            if (mutator.State != 2)
                continue;
            AddSpans(mutator.Spans);
            ulong cursor = mutator.Cursor.Value;
            if (mutator.PublishedLimit != TargetPointer.Null && mutator.Context != TargetPointer.Null)
            {
                Data.GCAllocContext context = _target.ProcessedData.GetOrAdd<Data.GCAllocContext>(mutator.Context);
                cursor = context.Pointer.Value >= _headerSize ? context.Pointer.Value - _headerSize : 0;
            }
            AddSpan(mutator.SpanStart.Value, cursor);
            AddSpan(mutator.OverflowStart.Value, mutator.OverflowCursor.Value);
        }
        AddSpan(engine.PinnedStart.Value, engine.PinnedCursor.Value);

        return spans;

        void AddSpan(ulong start, ulong end)
        {
            if (start == 0 || end <= start)
                return;
            if (start < engine.Arena.Value || end - engine.Arena.Value > engine.ImmixCapacity.Value ||
                (start & 7) != 0 || (end & 7) != 0 || (start / _blockBytes != (end - 1) / _blockBytes))
            {
                throw new InvalidOperationException("Invalid LXR young allocation span.");
            }
            spans.Add((start, end));
        }

        void AddSpans(TargetPointer address)
        {
            Data.LxrSpanList list = _target.ProcessedData.GetOrAdd<Data.LxrSpanList>(address);
            if (list.Count.Value > MaxEntries)
                throw new InvalidOperationException("Invalid LXR young span count.");
            ulong stride = _target.GetTypeInfo(DataType.LxrSpan).Size!.Value;
            for (ulong i = 0; i < list.Count.Value; i++)
            {
                Data.LxrSpan span = _target.ProcessedData.GetOrAdd<Data.LxrSpan>(checked(list.Data.Value + i * stride));
                AddSpan(span.Start.Value, span.End.Value);
            }
        }
    }

    private GCHeapObject ReadObject(LinearReadCache cache, TargetPointer address, TargetPointer end)
    {
        GCHeapObject invalid = new(address, TargetPointer.Null, 0);
        ulong mtOffset = (ulong)Data.Object.GetMethodTableOffset(_target);
        if (!cache.TryReadPointer(address + mtOffset, out TargetPointer mt) || mt == TargetPointer.Null)
            return invalid;
        mt = mt.Value & ~(ulong)_target.ReadGlobal<byte>(Constants.Globals.ObjectToMethodTableUnmask);
        try
        {
            IRuntimeTypeSystem rts = _target.Contracts.RuntimeTypeSystem;
            ITypeHandle type = rts.GetTypeHandle(mt);
            ulong size = rts.GetBaseSize(type);
            uint componentSize = rts.GetComponentSize(type);
            if (componentSize != 0)
            {
                uint lengthOffset = rts.IsString(type) ? (uint)Data.String.GetStringLengthOffset(_target) :
                    (uint)Data.Array.GetNumComponentsOffset(_target);
                if (!cache.TryReadUInt32(address + lengthOffset, out uint length))
                    return invalid;
                size = checked(size + (ulong)length * componentSize);
            }
            size = checked(size + 7) & ~7UL;
            return address <= end && size >= 3 * sizeof(ulong) && size <= end - address
                ? new GCHeapObject(address, mt, size) : invalid;
        }
        catch (System.Exception)
        {
            // An object-start entry may name a damaged or incompletely initialized object.
            return invalid;
        }
    }

    bool IGC.TryFindContainingObject(TargetPointer address, out GCHeapObject obj)
    {
        obj = default;
        IGC gc = this;
        if (!gc.TryGetHeapRange(address, out GCHeapRange range))
            return false;
        // Only Immix objects are guaranteed to start within the containing block.
        TargetPointer start = range.Kind != GCHeapRangeKind.Normal ? range.Start :
            Math.Max(range.Start.Value, ((address.Value - _headerSize) & ~(_blockBytes - 1)) + _headerSize);
        foreach (GCHeapObject candidate in gc.EnumerateObjects(range, start))
        {
            if (candidate.Address > address)
                break;
            if (candidate.IsValid && address - candidate.Address < candidate.Size)
            {
                obj = candidate;
                return true;
            }
        }
        return false;
    }
}
