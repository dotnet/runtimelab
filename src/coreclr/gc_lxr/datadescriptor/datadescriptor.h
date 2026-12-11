// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "gcenv.h"
#include "gc.h"
#include "gchandletableimpl.h"
#include "handletablepriv.h"
#include "objecthandle.h"
#include "lxr_gc.h"
#include "lxr_finalizer_registry.h"

template<> struct cdac_data<LxrGcHeap>
{
    using FrozenSegment = LxrGcHeap::FrozenSegment;
    static constexpr size_t FrozenSegments = offsetof(LxrGcHeap, m_frozen);
    static constexpr uint32_t FrozenSegmentCount = LxrGcHeap::MaximumFrozenSegments;
    static constexpr size_t Engine = offsetof(LxrGcHeap, m_engine);
    static constexpr size_t InGC = offsetof(LxrGcHeap, m_in_gc);
    static constexpr size_t FinalizerRegistry = offsetof(LxrGcHeap, m_registry);
    static constexpr size_t OutOfMemoryInfo = offsetof(LxrGcHeap, m_oom_info);
};

template<> struct cdac_data<LxrOutOfMemoryInfo>
{
    static constexpr size_t Sequence = offsetof(LxrOutOfMemoryInfo, sequence);
    static constexpr size_t Reason = offsetof(LxrOutOfMemoryInfo, reason);
    static constexpr size_t Flags = offsetof(LxrOutOfMemoryInfo, flags);
    static constexpr size_t DetailCount = offsetof(LxrOutOfMemoryInfo, detailCount);
    static constexpr size_t RequestedSize = offsetof(LxrOutOfMemoryInfo, requestedSize);
    static constexpr size_t GcCount = offsetof(LxrOutOfMemoryInfo, gcCount);
    static constexpr size_t Details = offsetof(LxrOutOfMemoryInfo, details);
};

template<> struct cdac_data<LxrAppendList>
{
    using Chunk = LxrAppendList::Chunk;
    static constexpr size_t Head = offsetof(LxrAppendList, m_head);
    static constexpr size_t Chunks = offsetof(LxrAppendList, m_chunks);
    static constexpr size_t ChunkNext = offsetof(Chunk, next);
    static constexpr size_t ChunkCount = offsetof(Chunk, count);
    static constexpr size_t ChunkEntries = offsetof(Chunk, entries);
    static constexpr size_t ChunkCapacity = LxrAppendList::ChunkCapacity;
};

template<> struct cdac_data<LxrWordArray>
{
    static constexpr size_t Data = offsetof(LxrWordArray, m_data);
    static constexpr size_t Size = offsetof(LxrWordArray, m_size);
    static constexpr size_t Capacity = offsetof(LxrWordArray, m_capacity);
};

template<> struct cdac_data<LxrFinalizerRegistry>
{
    static constexpr size_t New = offsetof(LxrFinalizerRegistry, m_new);
    static constexpr size_t Released = offsetof(LxrFinalizerRegistry, m_released);
    static constexpr size_t Entries = offsetof(LxrFinalizerRegistry, m_entries);
    static constexpr size_t Ready = offsetof(LxrFinalizerRegistry, m_ready);
    static constexpr size_t ReadyHead = offsetof(LxrFinalizerRegistry, m_ready_head);
};

template<> struct cdac_data<SideMetadataAccessor>
{
    static constexpr size_t Base = offsetof(SideMetadataAccessor, m_base);
    static constexpr size_t LogBytes = offsetof(SideMetadataAccessor, m_log_bytes_per_value);
    static constexpr size_t LogBits = offsetof(SideMetadataAccessor, m_log_bits_per_value);
};

template<> struct cdac_data<ImmixBumpAllocator>
{
    static constexpr size_t Cursor = offsetof(ImmixBumpAllocator, m_cursor);
};

template<> struct cdac_data<LxrSpanList>
{
    static constexpr size_t Data = offsetof(LxrSpanList, m_data);
    static constexpr size_t Count = offsetof(LxrSpanList, m_size);
};

template<> struct cdac_data<LxrRcMutator>
{
    static constexpr size_t State = offsetof(LxrRcMutator, state);
    static constexpr size_t Context = offsetof(LxrRcMutator, identity);
    static constexpr size_t SpanStart = offsetof(LxrRcMutator, spanStart);
    static constexpr size_t PublishedLimit = offsetof(LxrRcMutator, publishedLimit);
    static constexpr size_t Cursor = offsetof(LxrRcMutator, allocator) + cdac_data<ImmixBumpAllocator>::Cursor;
    static constexpr size_t OverflowStart = offsetof(LxrRcMutator, overflowSpanStart);
    static constexpr size_t OverflowCursor = offsetof(LxrRcMutator, overflowAllocator) + cdac_data<ImmixBumpAllocator>::Cursor;
    static constexpr size_t Spans = offsetof(LxrRcMutator, spans);
};

template<> struct cdac_data<LxrLargeObjectSpace>
{
    using Span = LxrLargeObjectSpace::Span;
    static constexpr size_t ActiveSpans = offsetof(LxrLargeObjectSpace, m_active_spans);
    static constexpr size_t Version = offsetof(Span, version);
    static constexpr size_t State = offsetof(Span, state);
    static constexpr size_t Object = offsetof(Span, object);
    static constexpr size_t ObjectBytes = offsetof(Span, object_bytes);
    static constexpr size_t PageStart = offsetof(Span, page_start);
    static constexpr size_t PageCount = offsetof(Span, page_count);
    static constexpr size_t Next = offsetof(Span, next);
    static constexpr uint8_t Active = static_cast<uint8_t>(LxrLargeObjectSpace::SpanState::Active);
};

template<> struct cdac_data<LxrReferenceCounting>
{
    static constexpr size_t Arena = offsetof(LxrReferenceCounting, m_arena);
    static constexpr size_t ImmixCapacity = offsetof(LxrReferenceCounting, m_immix_capacity);
    static constexpr size_t Phase = offsetof(LxrReferenceCounting, m_phase);
    static constexpr size_t Counts = offsetof(LxrReferenceCounting, m_rc_metadata);
    static constexpr size_t Starts = offsetof(LxrReferenceCounting, m_valid_metadata);
#ifdef LXR_OBJECT_START_WALK
    static constexpr size_t Straddles = offsetof(LxrReferenceCounting, m_straddle_metadata);
#endif // LXR_OBJECT_START_WALK
    static constexpr size_t PinnedStart = offsetof(LxrReferenceCounting, m_pinned_span_start);
    static constexpr size_t Mutators = offsetof(LxrReferenceCounting, m_mutators);
    static constexpr size_t MutatorCount = offsetof(LxrReferenceCounting, m_configuration) + offsetof(LxrRcConfiguration, maximumMutators);
    static constexpr size_t ForwardingMask = offsetof(LxrReferenceCounting, m_configuration) + offsetof(LxrRcConfiguration, forwardingMask);
    static constexpr size_t YoungSpans = offsetof(LxrReferenceCounting, m_young_spans);
    static constexpr size_t DetachedSpans = offsetof(LxrReferenceCounting, m_detached_spans);
    static constexpr size_t PinnedCursor = offsetof(LxrReferenceCounting, m_pinned_allocator) + cdac_data<ImmixBumpAllocator>::Cursor;
    static constexpr size_t LargeSpans = offsetof(LxrReferenceCounting, m_large) + cdac_data<LxrLargeObjectSpace>::ActiveSpans;
};
