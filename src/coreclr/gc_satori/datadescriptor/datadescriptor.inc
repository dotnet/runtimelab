// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
//
// No include guards. This file is included multiple times.
//
// This file is compiled using the target architecture.  Preprocessor defines for the target
// platform will be available.  It is ok to use `#ifdef`.
//
// The data descriptor of the Satori GC. It implements the "satori1" version of the GC contract.
// The heap is a map of pages, each page is a map of regions, each region is a sequence of objects.

CDAC_BASELINE("empty")
CDAC_TYPES_BEGIN()

CDAC_TYPE_BEGIN(SatoriGC)
CDAC_TYPE_INDETERMINATE(SatoriGC)
CDAC_TYPE_FIELD(SatoriGC, T_POINTER, Heap, cdac_data<SatoriGC>::Heap)
CDAC_TYPE_FIELD(SatoriGC, T_POINTER, FrozenSegments, cdac_data<SatoriGC>::FrozenSegments)
CDAC_TYPE_END(SatoriGC)

CDAC_TYPE_BEGIN(SatoriFrozenSegment)
CDAC_TYPE_INDETERMINATE(SatoriFrozenSegment)
CDAC_TYPE_FIELD(SatoriFrozenSegment, T_POINTER, Next, offsetof(cdac_data<SatoriGC>::FrozenSegment, next))
CDAC_TYPE_FIELD(SatoriFrozenSegment, T_POINTER, Start, offsetof(cdac_data<SatoriGC>::FrozenSegment, start))
CDAC_TYPE_FIELD(SatoriFrozenSegment, T_POINTER, Allocated, offsetof(cdac_data<SatoriGC>::FrozenSegment, allocated))
CDAC_TYPE_FIELD(SatoriFrozenSegment, T_POINTER, Committed, offsetof(cdac_data<SatoriGC>::FrozenSegment, committed))
CDAC_TYPE_END(SatoriFrozenSegment)

CDAC_TYPE_BEGIN(SatoriHeap)
CDAC_TYPE_INDETERMINATE(SatoriHeap)
CDAC_TYPE_FIELD(SatoriHeap, T_NUINT, UsedMapLength, cdac_data<SatoriHeap>::UsedMapLength)
CDAC_TYPE_FIELD(SatoriHeap, T_POINTER, FinalizationQueue, cdac_data<SatoriHeap>::FinalizationQueue)
CDAC_TYPE_FIELD(SatoriHeap, T_POINTER, OutOfMemoryInfo, cdac_data<SatoriHeap>::OutOfMemoryInfo)
CDAC_TYPE_END(SatoriHeap)

CDAC_TYPE_BEGIN(SatoriOutOfMemoryInfo)
CDAC_TYPE_SIZE(sizeof(SatoriOutOfMemoryInfo))
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_UINT32, Sequence, cdac_data<SatoriOutOfMemoryInfo>::Sequence)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_UINT32, Reason, cdac_data<SatoriOutOfMemoryInfo>::Reason)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_UINT32, Flags, cdac_data<SatoriOutOfMemoryInfo>::Flags)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_UINT32, DetailCount, cdac_data<SatoriOutOfMemoryInfo>::DetailCount)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_NUINT, RequestedSize, cdac_data<SatoriOutOfMemoryInfo>::RequestedSize)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_NUINT, GcCount, cdac_data<SatoriOutOfMemoryInfo>::GcCount)
CDAC_TYPE_FIELD(SatoriOutOfMemoryInfo, T_ARRAY(T_NUINT), Details, cdac_data<SatoriOutOfMemoryInfo>::Details)
CDAC_TYPE_END(SatoriOutOfMemoryInfo)

CDAC_TYPE_BEGIN(SatoriPage)
CDAC_TYPE_INDETERMINATE(SatoriPage)
CDAC_TYPE_FIELD(SatoriPage, T_POINTER, End, cdac_data<SatoriPage>::End)
CDAC_TYPE_FIELD(SatoriPage, T_POINTER, FirstRegion, cdac_data<SatoriPage>::FirstRegion)
CDAC_TYPE_FIELD(SatoriPage, T_POINTER, RegionMap, cdac_data<SatoriPage>::RegionMap)
CDAC_TYPE_END(SatoriPage)

CDAC_TYPE_BEGIN(SatoriRegion)
CDAC_TYPE_INDETERMINATE(SatoriRegion)
CDAC_TYPE_FIELD(SatoriRegion, T_INT32, Generation, cdac_data<SatoriRegion>::Generation)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, End, cdac_data<SatoriRegion>::End)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, AllocStart, cdac_data<SatoriRegion>::AllocStart)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, AllocEnd, cdac_data<SatoriRegion>::AllocEnd)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, Committed, cdac_data<SatoriRegion>::Committed)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, LocalBitmap, cdac_data<SatoriRegion>::LocalBitmap)
CDAC_TYPE_FIELD(SatoriRegion, T_INT32, UnfinishedAllocationCount, cdac_data<SatoriRegion>::UnfinishedAllocationCount)
CDAC_TYPE_FIELD(SatoriRegion, T_ARRAY(T_UINT8), FirstObject, cdac_data<SatoriRegion>::FirstObject)
CDAC_TYPE_FIELD(SatoriRegion, T_POINTER, FinalizableTrackers, cdac_data<SatoriRegion>::FinalizableTrackers)
CDAC_TYPE_FIELD(SatoriRegion, T_INT32, FinalizableTrackersLock, cdac_data<SatoriRegion>::FinalizableTrackersLock)
CDAC_TYPE_END(SatoriRegion)

CDAC_TYPE_BEGIN(SatoriWorkChunk)
CDAC_TYPE_INDETERMINATE(SatoriWorkChunk)
CDAC_TYPE_FIELD(SatoriWorkChunk, T_NUINT, Top, cdac_data<SatoriWorkChunk>::Top)
CDAC_TYPE_FIELD(SatoriWorkChunk, T_POINTER, Next, cdac_data<SatoriWorkChunk>::Next)
CDAC_TYPE_FIELD(SatoriWorkChunk, T_ARRAY(T_POINTER), Data, cdac_data<SatoriWorkChunk>::Data)
CDAC_TYPE_END(SatoriWorkChunk)

CDAC_TYPE_BEGIN(SatoriFinalizationQueue)
CDAC_TYPE_INDETERMINATE(SatoriFinalizationQueue)
CDAC_TYPE_FIELD(SatoriFinalizationQueue, T_NUINT, Enqueue, cdac_data<SatoriFinalizationQueue>::Enqueue)
CDAC_TYPE_FIELD(SatoriFinalizationQueue, T_NUINT, Dequeue, cdac_data<SatoriFinalizationQueue>::Dequeue)
CDAC_TYPE_FIELD(SatoriFinalizationQueue, T_NUINT, SizeMask, cdac_data<SatoriFinalizationQueue>::SizeMask)
CDAC_TYPE_FIELD(SatoriFinalizationQueue, T_POINTER, Data, cdac_data<SatoriFinalizationQueue>::Data)
CDAC_TYPE_END(SatoriFinalizationQueue)

CDAC_TYPE_BEGIN(SatoriFinalizationEntry)
CDAC_TYPE_SIZE(sizeof(cdac_data<SatoriFinalizationQueue>::Entry))
CDAC_TYPE_FIELD(SatoriFinalizationEntry, T_POINTER, Value, cdac_data<SatoriFinalizationQueue>::EntryValue)
CDAC_TYPE_FIELD(SatoriFinalizationEntry, T_NUINT, Version, cdac_data<SatoriFinalizationQueue>::EntryVersion)
CDAC_TYPE_END(SatoriFinalizationEntry)

CDAC_TYPE_BEGIN(HandleTableMap)
CDAC_TYPE_INDETERMINATE(HandleTableMap)
CDAC_TYPE_FIELD(HandleTableMap, T_POINTER, BucketsPtr, offsetof(HandleTableMap, pBuckets))
CDAC_TYPE_FIELD(HandleTableMap, T_POINTER, Next, offsetof(HandleTableMap, pNext))
CDAC_TYPE_END(HandleTableMap)

CDAC_TYPE_BEGIN(HandleTableBucket)
CDAC_TYPE_INDETERMINATE(HandleTableBucket)
CDAC_TYPE_FIELD(HandleTableBucket, T_POINTER, Table, offsetof(HandleTableBucket, pTable))
CDAC_TYPE_END(HandleTableBucket)

CDAC_TYPE_BEGIN(HandleTable)
CDAC_TYPE_INDETERMINATE(HandleTable)
CDAC_TYPE_FIELD(HandleTable, T_POINTER, SegmentList, offsetof(HandleTable, pSegmentList))
CDAC_TYPE_END(HandleTable)

CDAC_TYPE_BEGIN(TableSegment)
CDAC_TYPE_INDETERMINATE(TableSegment)
CDAC_TYPE_FIELD(TableSegment, T_POINTER, NextSegment, offsetof(TableSegment, pNextSegment))
CDAC_TYPE_FIELD(TableSegment, T_ARRAY(T_UINT8), RgAllocation, offsetof(TableSegment, rgAllocation))
CDAC_TYPE_FIELD(TableSegment, T_ARRAY(T_UINT8), RgTail, offsetof(TableSegment, rgTail))
CDAC_TYPE_FIELD(TableSegment, T_ARRAY(T_UINT8), RgValue, offsetof(TableSegment, rgValue))
CDAC_TYPE_FIELD(TableSegment, T_ARRAY(T_UINT8), RgUserData, offsetof(TableSegment, rgUserData))
CDAC_TYPE_END(TableSegment)

CDAC_TYPES_END()

CDAC_GLOBALS_BEGIN()

CDAC_GLOBAL(SatoriPageBits, T_UINT32, (uint32_t)Satori::PAGE_BITS)
CDAC_GLOBAL(SatoriRegionBits, T_UINT32, (uint32_t)Satori::REGION_BITS)
CDAC_GLOBAL(SatoriMinFreeSize, T_UINT32, (uint32_t)Satori::MIN_FREE_SIZE)
CDAC_GLOBAL(SatoriWorkChunkCapacity, T_UINT32, (uint32_t)SatoriWorkChunk::Capacity())
CDAC_GLOBAL(MethodTableHasCriticalFinalizerFlag, T_UINT32, MTFlag_HasCriticalFinalizer)
// The page map follows the page byte map in SatoriHeap, its offset does not fit a type field offset.
CDAC_GLOBAL(SatoriHeapPageMapOffset, T_UINT32, (uint32_t)cdac_data<SatoriHeap>::PageMap)
CDAC_GLOBAL_POINTER(SatoriGCInstance, &g_theGCHeap)

CDAC_GLOBAL(InitialHandleTableArraySize, T_UINT32, INITIAL_HANDLE_TABLE_ARRAY_SIZE)
#ifdef DEBUG_DestroyedHandleValue
CDAC_GLOBAL(DebugDestroyedHandleValue, T_NUINT, (uintptr_t)DEBUG_DestroyedHandleValue)
#else
CDAC_GLOBAL(DebugDestroyedHandleValue, T_NUINT, (uintptr_t)(0))
#endif
CDAC_GLOBAL(HandleSegmentSize, T_UINT32, HANDLE_SEGMENT_SIZE)
CDAC_GLOBAL(HandleBlocksPerSegment, T_UINT32, HANDLE_BLOCKS_PER_SEGMENT)
CDAC_GLOBAL(HandleMaxInternalTypes, T_UINT32, HANDLE_MAX_INTERNAL_TYPES)
CDAC_GLOBAL(HandlesPerBlock, T_UINT32, HANDLE_HANDLES_PER_BLOCK)
CDAC_GLOBAL(BlockInvalid, T_UINT8, BLOCK_INVALID)
CDAC_GLOBAL_POINTER(HandleTableMap, &g_HandleTableMap)
CDAC_GLOBAL_POINTER(HandleTableSlotCount, cdac_data<SatoriGC>::HandleTableSlotCount)

CDAC_GLOBAL_STRING(GCIdentifiers, satori)

CDAC_GLOBAL_POINTER(MaxGeneration, &::g_max_generation)
CDAC_GLOBAL_POINTER(StructureInvalidCount, &GCScan::m_GcStructuresInvalidCnt)

CDAC_GLOBAL_CONTRACT(GC, satori1)

CDAC_GLOBALS_END()
