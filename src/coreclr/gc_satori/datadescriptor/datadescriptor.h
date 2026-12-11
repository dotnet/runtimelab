// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include <stdint.h>
#include <stddef.h>

#include "common.h"
#include "gcenv.h"
#include "gc.h"
#include "gcscan.h"
#include "gchandletableimpl.h"
#include "handletablepriv.h"
#include "objecthandle.h"

#include "SatoriGC.h"
#include "SatoriHeap.h"
#include "SatoriPage.h"
#include "SatoriRegion.h"
#include "SatoriWorkChunk.h"

template<>
struct cdac_data<SatoriGC>
{
    using FrozenSegment = SatoriGC::FrozenSegment;
    static constexpr size_t Heap = offsetof(SatoriGC, m_heap);
    static constexpr size_t FrozenSegments = offsetof(SatoriGC, m_frozenSegments);
    static constexpr uint32_t* HandleTableSlotCount = &SatoriGC::s_handleTableSlotCount;
};

template<>
struct cdac_data<SatoriHeap>
{
    static constexpr size_t UsedMapLength = offsetof(SatoriHeap, m_usedMapLength);
    static constexpr size_t PageMap = offsetof(SatoriHeap, m_pageMap);
    static constexpr size_t FinalizationQueue = offsetof(SatoriHeap, m_finalizationQueue);
    static constexpr size_t OutOfMemoryInfo = offsetof(SatoriHeap, m_outOfMemoryInfo);
};

template<>
struct cdac_data<SatoriOutOfMemoryInfo>
{
    static constexpr size_t Sequence = offsetof(SatoriOutOfMemoryInfo, sequence);
    static constexpr size_t Reason = offsetof(SatoriOutOfMemoryInfo, reason);
    static constexpr size_t Flags = offsetof(SatoriOutOfMemoryInfo, flags);
    static constexpr size_t DetailCount = offsetof(SatoriOutOfMemoryInfo, detailCount);
    static constexpr size_t RequestedSize = offsetof(SatoriOutOfMemoryInfo, requestedSize);
    static constexpr size_t GcCount = offsetof(SatoriOutOfMemoryInfo, gcCount);
    static constexpr size_t Details = offsetof(SatoriOutOfMemoryInfo, details);
};

template<>
struct cdac_data<SatoriPage>
{
    static constexpr size_t End = offsetof(SatoriPage, m_end);
    static constexpr size_t FirstRegion = offsetof(SatoriPage, m_firstRegion);
    static constexpr size_t RegionMap = offsetof(SatoriPage, m_regionMap);
};

template<>
struct cdac_data<SatoriRegion>
{
    static constexpr size_t Generation = offsetof(SatoriRegion, m_generation);
    static constexpr size_t End = offsetof(SatoriRegion, m_end);
    static constexpr size_t AllocStart = offsetof(SatoriRegion, m_allocStart);
    static constexpr size_t AllocEnd = offsetof(SatoriRegion, m_allocEnd);
    static constexpr size_t Committed = offsetof(SatoriRegion, m_committed);
    static constexpr size_t LocalBitmap = offsetof(SatoriRegion, m_localBitmap);
    static constexpr size_t UnfinishedAllocationCount = offsetof(SatoriRegion, m_unfinishedAllocationCount);
    static constexpr size_t FirstObject = offsetof(SatoriRegion, m_firstObject);
    static constexpr size_t FinalizableTrackers = offsetof(SatoriRegion, m_finalizableTrackers);
    static constexpr size_t FinalizableTrackersLock = offsetof(SatoriRegion, m_finalizableTrackersLock);
};

template<>
struct cdac_data<SatoriWorkChunk>
{
    static constexpr size_t Top = offsetof(SatoriWorkChunk, m_top);
    static constexpr size_t Next = offsetof(SatoriWorkChunk, m_next);
    static constexpr size_t Data = offsetof(SatoriWorkChunk, m_data);
};

template<>
struct cdac_data<SatoriFinalizationQueue>
{
    using Entry = SatoriFinalizationQueue::Entry;
    static constexpr size_t Enqueue = offsetof(SatoriFinalizationQueue, m_enqueue);
    static constexpr size_t Dequeue = offsetof(SatoriFinalizationQueue, m_dequeue);
    static constexpr size_t SizeMask = offsetof(SatoriFinalizationQueue, m_sizeMask);
    static constexpr size_t Data = offsetof(SatoriFinalizationQueue, m_data);
    static constexpr size_t EntryValue = offsetof(Entry, value);
    static constexpr size_t EntryVersion = offsetof(Entry, version);
};
