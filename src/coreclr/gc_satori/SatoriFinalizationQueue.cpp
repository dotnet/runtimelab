// Copyright (c) 2025 Vladimir Sadov
//
// Permission is hereby granted, free of charge, to any person
// obtaining a copy of this software and associated documentation
// files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use,
// copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following
// conditions:
//
// The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
// OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
// HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
// WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
// OTHER DEALINGS IN THE SOFTWARE.
//
// SatoriFinalizationQueue.cpp
//

#include "common.h"
#include "gcenv.h"
#include "../env/gcenv.os.h"
#include "../env/gcenv.interlocked.h"

#include "SatoriFinalizationQueue.h"
#include "SatoriObject.h"
#include "SatoriHeap.h"
#include "SatoriRegion.h"
#include "SatoriRegion.inl"
#include "SatoriObject.inl"

// limit the queue size to some large value just to have a limit.
// needing this many items is likely an indication that finalizer is not keeping up and nothing can help that.
static const size_t MAX_SIZE = 1 << 25;

// 4K items (65Kb) - roughly the size of 2 region headers
static const size_t DEFAULT_SIZE = 1 << 12;

#if _DEBUG
// smaller size in debug to have overflows
static const size_t INITIAL_SIZE = 1 << 5;
#else
static const size_t INITIAL_SIZE = DEFAULT_SIZE;
#endif

SatoriFinalizationQueue::Entry* SatoriFinalizationQueue::AllocateData(size_t size)
{
    size_t allocSize = size * sizeof(Entry);
    size_t regionSize = SatoriRegion::RegionSizeForAlloc(allocSize);

    // The queue lives as long as the process, so place its region at the highest free granules of a page.
    // The claim commits the array before it publishes the region, and gives the granules back if it cannot.
    SatoriRegion* region = m_heap->Allocator()->GetRegionLongLived(regionSize, SatoriRegion::CommitSizeForAlloc(allocSize));
    if (region == nullptr)
    {
        return nullptr;
    }

    // Nothing is left to commit, so this cannot fail.
    Entry* data = (Entry*)region->Allocate(allocSize, /*zeroInitialize*/false);
    _ASSERTE(data != nullptr);

    // The run could come committed beyond the array, and we need only the array.
    region->TryDecommitAbove((size_t)data + allocSize);

    // format as empty
    for (size_t i = 0; i < size; i++)
    {
        data[i].version = i;
    }

    return data;
}

void SatoriFinalizationQueue::ReplaceData(Entry* newData, size_t newSize)
{
    // transfer items from the old queue
    size_t dst = 0;
    for (size_t src = m_dequeue; src != m_enqueue; src++)
    {
        Entry* e = &newData[dst];
        e->value = m_data[src & m_sizeMask].value;
        _ASSERTE(e->version == dst);
        e->version = dst + 1;
        dst++;
    }

    SatoriRegion* oldRegion = ((SatoriObject*)m_data)->ContainingRegion();
    oldRegion->MakeBlank();
    m_heap->Allocator()->ReturnRegion(oldRegion);

    m_data = newData;
    m_sizeMask = newSize - 1;
    m_enqueue = dst;
    m_dequeue = 0;
}

bool SatoriFinalizationQueue::Initialize(SatoriHeap* heap)
{
    m_enqueue = 0;
    m_dequeue = 0;
    m_scanTicket = 0;
    m_overflowedGen = 0;
    m_heap = heap;
    m_newData = nullptr;
    m_sizeMask = INITIAL_SIZE - 1;
    m_data = AllocateData(INITIAL_SIZE);
    return m_data != nullptr;
}

int SatoriFinalizationQueue::OverflowedGen()
{
    return m_overflowedGen;
}

void SatoriFinalizationQueue::SetOverflow(int generation)
{
    if (generation > m_overflowedGen)
    {
        m_overflowedGen = generation;
    }
}

void SatoriFinalizationQueue::TryResizeIfOverflowing()
{
    if (!m_overflowedGen || m_newData != nullptr)
        return;

    // claim resizing
    if (Interlocked::CompareExchangePointer((void**)&m_newData, (void*)m_data, (void*)nullptr) != nullptr)
        return;

    // try resizing
    size_t size = (m_sizeMask + 1) * 2;
    if (size <= MAX_SIZE)
    {
        // May run on GC worker threads while other threads scan stacks; AllocateData commits before publishing and never frees a published region.
        Entry* newData = AllocateData(size);
        if (newData != nullptr)
        {
            m_newData = newData;
        }
    }
}

void SatoriFinalizationQueue::ResetOverflow(int generation)
{
    if (!m_overflowedGen || generation < m_overflowedGen)
    {
        // no overflow or a minor collection after a major overflow.
        // either way not our job to fix things up.
        return;
    }

    if (m_newData == m_data)
    {
        // someone claimed, but failed to resize.
        m_newData = nullptr;
    }

    if (m_newData == nullptr)
    {
        // we will be pending what last failed, try get more space.
        TryResizeIfOverflowing();
        if (m_newData == m_data)
        {
            m_newData = nullptr;
        }
    }

    // if there was a resize, move things over.
    if (m_newData != nullptr)
    {
        Entry* newData = m_newData;
        m_newData = nullptr;
        ReplaceData(newData, (m_sizeMask + 1) * 2);
    }

    // we are not in an overflow unless we see a full queue again.
    m_overflowedGen = 0;
}

#if _DEBUG
// Called while the runtime is suspended and no GC runs (see SatoriRecycler::StartNoGcRegion).
void SatoriFinalizationQueue::EnsureDefaultSize()
{
    size_t currentSize = m_sizeMask + 1;
    if (currentSize >= DEFAULT_SIZE)
    {
        return;
    }

    Entry* newData = nullptr;
    if (m_newData != nullptr && m_newData != m_data && currentSize * 2 == DEFAULT_SIZE)
    {
        newData = m_newData;
        m_newData = nullptr;
    }
    else
    {
        newData = AllocateData(DEFAULT_SIZE);
        if (newData == nullptr)
        {
            return;
        }

        if (m_newData != nullptr)
        {
            if (m_newData != m_data)
            {
                SatoriRegion* unusedRegion = ((SatoriObject*)m_newData)->ContainingRegion();
                unusedRegion->MakeBlank();
                m_heap->Allocator()->ReturnRegion(unusedRegion);
            }

            m_newData = nullptr;
        }
    }

    ReplaceData(newData, DEFAULT_SIZE);
}
#endif

bool SatoriFinalizationQueue::TryUpdateScanTicket(int currentScanTicket)
{
    int queueScanTicket = VolatileLoadWithoutBarrier(&m_scanTicket);
    if (queueScanTicket != currentScanTicket)
    {
        // claim the queue for scanning
        if (Interlocked::CompareExchange(&m_scanTicket, currentScanTicket, queueScanTicket) == queueScanTicket)
        {
            return true;
        }
    }

    return false;
}


// We are using MPSC circular queue with item versioning inspired by the algorithm outlined at:
// http://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue

// called by multiple producers concurrently with a consumer
bool SatoriFinalizationQueue::TryScheduleForFinalization(SatoriObject* finalizable)
{
    Entry* e;
    size_t enq = m_enqueue;
    size_t i = 0;
    for (;;)
    {
        e = &m_data[enq & m_sizeMask];
        size_t version = VolatileLoad(&e->version);
        ptrdiff_t diff = version - enq;

        if (diff == 0)
        {
            if (Interlocked::CompareExchange(&m_enqueue, enq + 1, enq) == enq)
            {
                break;
            }
        }
        else if (diff < 0)
        {
            return false;
        }

        i++;
        size_t lim = i * i;
        for (size_t j = 0; j < lim; j++)
        {
            YieldProcessor();
        }

        enq = m_enqueue;
    }

    e->value = finalizable;
    VolatileStore(&e->version, enq + 1);
    return true;
}

// called by multiple producers with no active consumers
bool SatoriFinalizationQueue::TryReserveSpace(size_t count, size_t* index)
{
    size_t deq = m_dequeue;
    size_t mask = m_sizeMask;
    size_t enq;

    do
    {
        enq = m_enqueue;
        if (enq + count - deq >= mask)
            return false; // overflow
    }
    while (Interlocked::CompareExchange(&m_enqueue, enq + count, enq) != enq);

    *index = enq;
    return true;
}

void SatoriFinalizationQueue::ScheduleForFinalizationAt(size_t index, SatoriObject* finalizable)
{
    Entry* e = &m_data[index & m_sizeMask];
    e->value = finalizable;
    _ASSERTE(e->version == index);
    e->version = index + 1;
}

// called by a single consuming thread with possibly active producers
SatoriObject* SatoriFinalizationQueue::TryGetNextItem()
{
    size_t deq = m_dequeue;
    Entry* e = &m_data[deq & m_sizeMask];

    size_t version = VolatileLoad(&e->version);
    SatoriObject* value = e->value;

    ptrdiff_t diff = version - (deq + 1);
    if (diff < 0)
    {
        value = nullptr;
    }
    else
    {
        // since there is only one dequeuer, it cannot fall behind another one.
        _ASSERTE(diff == 0);
        m_dequeue = deq + 1;
        VolatileStore(&e->version, deq + m_sizeMask + 1);
    }

    return value;
}

// returns whether the queue has items
// only makes sense in quiescent state
bool SatoriFinalizationQueue::HasItems()
{
    return m_enqueue != m_dequeue;
}

// Exact when quiescent; an estimate while producers or the consumer advance.
size_t SatoriFinalizationQueue::Count()
{
    size_t enq = VolatileLoad(&m_enqueue);
    size_t deq = VolatileLoadWithoutBarrier(&m_dequeue);
    // The consumer may pass the sampled enqueue position. Do not report unsigned underflow.
    // The difference can equal the full capacity, so the slot-index mask must not be applied.
    ptrdiff_t count = (ptrdiff_t)(enq - deq);
    return count > 0 ? (size_t)count : 0;
}
