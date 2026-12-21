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
// SatoriRegion.cpp
//

#include "common.h"

#include "gcenv.h"
#include "../env/gcenv.os.h"
#include "../env/gcenv.ee.h"
#include "../gcenv.inl"
#include "../gceventstatus.h"

#if !defined(_DEBUG)
//#pragma optimize("gty", on)
#endif

#include "SatoriGC.h"
#include "SatoriAllocator.h"
#include "SatoriRecycler.h"
#include "SatoriUtil.h"
#include "SatoriObject.h"
#include "SatoriObject.inl"
#include "SatoriRegion.h"
#include "SatoriRegion.inl"
#include "SatoriHeap.h"
#include "SatoriPage.h"
#include "SatoriPage.inl"
#include "SatoriQueue.h"
#include "SatoriPrefetchQueue.h"
#include "SatoriWorkChunk.h"

const int SatoriRegion::MAX_LARGE_OBJ_SIZE = Satori::REGION_SIZE_GRANULARITY - Satori::MIN_FREE_SIZE - offsetof(SatoriRegion, m_firstObject);
size_t SatoriRegion::s_minFreeListCapacity = Satori::REGULAR_MIN_FREELIST_CAPACITY;
SatoriRegion::DeadBytes SatoriRegion::s_deadBytesToCount = SatoriRegion::DeadBytes::None;
size_t SatoriRegion::s_deadBytes = 0;

// Prefetch queue for traversals of thread-local object graphs (marking and escaping).
// On Roslyn, lengths 4 and 8 performed the same, 16 and 32 were worse.
typedef SatoriPrefetchQueue<8> ThreadLocalPrefetchQueue;

// Root slots recorded while marking a thread-local region, so that updating pointers
// can fix them up directly instead of walking the stack a second time.
//
// A stack walk for relocation reports the same slots as the stack walk for marking, minus pinned slots
// (pinned objects do not move) and minus some reports made only when marking, which pass addresses
// of the stack walker's locals (those point to handle-held, thus escaped and unmovable objects).
struct ThreadLocalRootCache
{
    static const int CAPACITY = 4096 / (2 * sizeof(size_t));

    // number of recordable roots seen, can exceed CAPACITY, then the cache cannot be used.
    int count;

    PTR_PTR_Object slots[CAPACITY];
    SatoriObject* objects[CAPACITY];

    bool IsUsable()
    {
        return count <= CAPACITY;
    }

    void Record(PTR_PTR_Object ppObject, SatoriObject* o)
    {
        // The cache lives in ThreadLocalCollect frame. Anything between us and the cache is in
        // the frames of the stack walker, which will be gone after the walk.
        size_t slot = (size_t)ppObject;
        if (slot < (size_t)this && slot > (size_t)&slot)
        {
            return;
        }

        int i = count++;
        if (i < CAPACITY)
        {
            slots[i] = ppObject;
            objects[i] = o;
        }
    }
};

struct ThreadLocalScanContext : ScanContext
{
    ThreadLocalRootCache* rootCache;
    uint32_t stackSlots;
    size_t pointerBytes;
};

// The runs of survivors that planning has found in the middle of the region, which stay where they are:
// [start, end) are marked objects that follow each other without free space, none of them moves.
// "next" is where to look for the next marked object after the run - there are no marks between the end and there.
// When the run ends with escaped objects, it is the next marked object, found when skipping them, or End().
// Otherwise it is the end. (see SkipDenseThreadLocal)
// Compaction can skip such a run at once instead of looking at the objects. The list is ascending.
// When it is full, planning stops recording. Compaction then walks the runs that are not in the list
// like any other objects that do not move, which is slower, but gives the same result.
struct ThreadLocalStayRuns
{
    static const int CAPACITY = 16;

    int count;
    size_t starts[CAPACITY];
    size_t ends[CAPACITY];
    size_t nexts[CAPACITY];

    void Add(size_t start, size_t end, size_t next)
    {
        _ASSERTE(start < end);
        _ASSERTE(end <= next);
        _ASSERTE(count == 0 || nexts[count - 1] <= start);

        if (count < CAPACITY)
        {
            starts[count] = start;
            ends[count] = end;
            nexts[count] = next;
            count++;
        }
    }

    // The end of the run that starts at "start", or 0 if there is no such run. "next" gets the next of the run.
    // The lookups must go in the order of the addresses, "cursor" is where the previous one stopped.
    size_t EndOfRunAt(int* cursor, size_t start, size_t* next)
    {
        int i = *cursor;
        while (i < count && starts[i] < start)
        {
            i++;
        }

        if (i < count && starts[i] == start)
        {
            *cursor = i + 1;
            *next = nexts[i];
            return ends[i];
        }

        *cursor = i;
        return 0;
    }
};

SatoriRegion* SatoriRegion::InitializeAt(SatoriPage* containingPage, size_t address, size_t regionSize, size_t committed, size_t used)
{
    _ASSERTE(used <= committed);
    _ASSERTE(regionSize % Satori::REGION_SIZE_GRANULARITY == 0);

    SatoriRegion* result = (SatoriRegion*)address;

    // The claim has committed what the region needs. (see SatoriPage::FormatClaimed)
    _ASSERTE(committed >= address + offsetof(SatoriRegion, m_firstObject));
    used = max(address, used);

    _ASSERTE(BITMAP_START * sizeof(size_t) == offsetof(SatoriRegion, m_firstObject) / sizeof(size_t) / 8);

    // The header overlaps the mark bitmap and must fit in the part of the bitmap that maps
    // the header itself (i.e. below BITMAP_START), otherwise it would corrupt live mark bits.
    // NB: this is not implied by the assert above - that one ties BITMAP_START to the location
    //     of the first object, it does not constrain the size of the header.
    static_assert(offsetof(SatoriRegion, m_freeListTails) + sizeof(SatoriRegion::m_freeListTails) <= BITMAP_START * sizeof(size_t),
        "SatoriRegion header does not fit in the unused part of the mark bitmap.");

    // What the marker reads for every reference is on the first line of the header.
    static_assert(offsetof(SatoriRegion, m_generation) < Satori::CACHE_LINE_GRANULARITY &&
        offsetof(SatoriRegion, m_relocationCandidateIndex) < Satori::CACHE_LINE_GRANULARITY &&
        offsetof(SatoriRegion, m_reusableFor) < Satori::CACHE_LINE_GRANULARITY &&
        offsetof(SatoriRegion, m_staleEscapeMarks) < Satori::CACHE_LINE_GRANULARITY &&
        offsetof(SatoriRegion, m_gen2Objects) < Satori::CACHE_LINE_GRANULARITY,
        "Fields read by the marker for every reference are expected to be on the first cache line of the header.");

    static_assert(Satori::FREELIST_COUNT <= sizeof(SatoriRegion::m_nonEmptyFreeLists) * 8,
        "m_nonEmptyFreeLists has a bit for every free list.");

    // regions are aligned, so the first 64 bytes of the header are one cache line.
    static_assert(offsetof(SatoriRegion, m_reusableFor) < 64 && offsetof(SatoriRegion, m_staleEscapeMarks) < 64,
        "the fields that MaybeEscapeTrackingAcquire reads are in the first cache line of the header.");

    // clear the header if was used before
    size_t zeroUpTo = min(used, (size_t)&result->m_syncBlock);
    memset((void*)address, 0, zeroUpTo - address);

    // consider the header dirty for the future zeroing.
    used = max((size_t)&result->m_syncBlock, used);

    result->m_end = address + regionSize;
    result->m_committed = min(committed, address + regionSize);
    result->m_used = min(used, address + regionSize);
    result->m_containingPage = containingPage;

    result->m_allocStart = (size_t)&result->m_firstObject;
    result->m_allocEnd = result->End();
    result->m_tlgcAllocEnd = result->m_allocEnd;
    result->m_maxParseableEnd = result->m_allocStart;
    result->m_unusableInPrefix = 0;
    result->m_escapedSizeAtCollect = 0;
    result->m_movableCountAtCollect = 0;
    result->m_usableAtAttach = 0;
    result->m_allocBytesAtAttach = 0;
    result->m_usableBaselineStale = false;
    result->m_lastStackSlots = 0;
    result->m_allocZeroedEnd = 0;
    result->m_occupancy = result->m_allocEnd - result->m_allocStart;
    result->m_demotedOccupancy = 0;
    result->m_escapeFunc = nullptr;
    result->m_generation = -1;

    result->m_containingPage->OnRegionInitialized(result);
    return result;
}

SatoriAllocator* SatoriRegion::Allocator()
{
    return m_containingPage->Heap()->Allocator();
}

SatoriRecycler* SatoriRegion::Recycler()
{
    return m_containingPage->Heap()->Recycler();
}

// rearm cards for a tenured region (ex: after en-masse promotion)
void SatoriRegion::RearmCardsForTenured()
{
    _ASSERTE(Generation() == 2);
    m_containingPage->ResetCardsForRange(Start(), End(), /* tenured */ true);
    HasUnmarkedDemotedObjects() = false;

    FreeDemotedTrackers();
}

// Same as RearmCardsForTenured, for a region that has been tenured since its cards were last rearmed.
// Cards of such region are BLANK, REMEMBERED or DIRTY, and its card groups become blank only when the cards are reset:
//  - every writer, including the write barriers, sets or dirties a card before its group,
//  - cleaners never make a group of a tenured region blank, and set scan tickets only in groups that are not blank.
// Thus if the groups are still as the last reset left them - blank and without a ticket, so are the cards.
// Returns true if the cards did not need rearming.
// NB: that does not hold for a region that becomes tenured - its cards could be EPHEMERAL, or REMEMBERED under blank groups.
bool SatoriRegion::RearmCardsForStillTenured()
{
    _ASSERTE(Generation() == 2);
    if (!m_containingPage->CardGroupsAreWipedForRange(Start(), End()))
    {
        RearmCardsForTenured();
        return false;
    }

    _ASSERTE(m_containingPage->CardsAreBlankForRange(Start(), End()));
    HasUnmarkedDemotedObjects() = false;
    FreeDemotedTrackers();
    return true;
}

void SatoriRegion::FreeDemotedTrackers()
{
    // the trackers are a chain already, we return it at once. (chunks do not need to be cleared, see ReturnWorkChunks)
    SatoriWorkChunk* gen2Objects = DemotedObjects();
    if (gen2Objects)
    {
        DemotedObjects() = nullptr;
        Allocator()->ReturnWorkChunks(gen2Objects);
    }

    m_demotedOccupancy = 0;
}

// reset all cards when the region will no longer be tenured.
void SatoriRegion::ResetCardsForEphemeral()
{
    _ASSERTE(Generation() == 2);
    m_containingPage->ResetCardsForRange(Start(), End(), /* tenured */ false);
}

void SatoriRegion::MakeBlank()
{
    _ASSERTE(NothingMarked());
    _ASSERTE(!m_staleEscapeMarks);

    if (m_generation == 2)
    {
        this->ResetCardsForEphemeral();
    }
    else
    {
        m_containingPage->WipeGroupsForRange(Start(), End());
    }

    m_ownerThreadTag = 0;
    m_escapeFunc = EscapeFn;
    m_generation = -1;
    m_usableAtAttach = 0;
    m_allocBytesAtAttach = 0;
    m_usableBaselineStale = false;

    // m_end                    stays the same
    // m_containingPage         stays the same

    m_reusableFor = ReuseLevel::None;
    _ASSERTE(!m_allocatingOwnerAttachmentPoint);
    _ASSERTE(!m_gen2Objects);

    m_allocStart = (size_t)&m_firstObject;
    m_allocEnd = End();
    m_tlgcAllocEnd = m_allocEnd;
    m_maxParseableEnd = m_allocStart;
    m_unusableInPrefix = 0;
    m_escapedSizeAtCollect = 0;
    m_movableCountAtCollect = 0;
    m_lastStackSlots = 0;
    m_allocZeroedEnd = 0;

    // m_used                    stays the same
    // m_committed               stays the same

    m_escapedSize = 0;
    _ASSERTE(!m_markStack);

    m_allocBytesAtCollect = 0;

    _ASSERTE(!m_finalizableTrackers);
    _ASSERTE(!m_finalizableTrackersLock);

    m_sweepsSinceLastAllocation = 0;

    // m_prev
    // m_next
    // m_containingQueue        all stay the same

    // assume all space reserved to allocations will be used
    // (we will revert what will be unused)
    m_occupancy = m_allocEnd - m_allocStart;
    m_sweptOccupancy = 0;
    // this may be not 0 if we demoted without creating trackers before Gen2 gc
    // and then all objects died in Gen2, so we clear this here.
    m_demotedOccupancy = 0;
    m_objCount = 0;

    m_unfinishedAllocationCount = 0;

    m_hasPinnedObjects = false;
    m_hasFinalizables = false;
    _ASSERTE(!m_hasPendingFinalizables);
    m_doNotSweep = false;
    m_isPreSwept = false;
    m_isRelocated = false;
    // planning or cancelling untags every candidate before any region is freed.
    _ASSERTE(m_relocationCandidateIndex == 0);
    m_pinnedByMark = false;
    m_wasPinnedByMark = false;
    _ASSERTE(!m_acceptedPromotedObjects);
    _ASSERTE(!m_acceptedRelocatedFinalizables);
    _ASSERTE(!m_individuallyPromoted);
    _ASSERTE(!m_hasUnmarkedDemotedObjects);

#if _DEBUG
    m_hasMarksSet = false;
#endif

    //clear index and free list
    ClearFreeLists();
    ClearIndex();

#ifdef JUNK_FILL_FREE_SPACE
    memset(&m_syncBlock, 0xFE, m_used - (size_t)&m_syncBlock);
#endif
}

bool SatoriRegion::ValidateBlank()
{
    if (!IsAllocating())
    {
        _ASSERTE(false);
        return false;
    }

    if (Start() < m_containingPage->RegionsStart() || End() > m_containingPage->End())
    {
        _ASSERTE(false);
        return false;
    }

    if (Size() % Satori::REGION_SIZE_GRANULARITY != 0)
    {
        _ASSERTE(false);
        return false;
    }

    if (m_committed > End() || m_committed < (size_t)&m_syncBlock)
    {
        _ASSERTE(false);
        return false;
    }

    if (m_used > m_committed || m_used < (size_t)&m_syncBlock)
    {
        _ASSERTE(false);
        return false;
    }

    if (m_allocStart != (size_t)&m_firstObject || m_allocEnd != m_end || m_tlgcAllocEnd != m_allocEnd)
    {
        _ASSERTE(false);
        return false;
    }

    if (!ValidateIndexEmpty())
    {
        return false;
    }

    if (m_finalizableTrackers)
    {
        _ASSERTE(false);
        return false;
    }

    return true;
}

bool SatoriRegion::ValidateIndexEmpty()
{
    for (int i = 0; i < Satori::INDEX_LENGTH; i += Satori::INDEX_LENGTH / 4)
    {
        _ASSERTE(m_index[i] == 0);
        if (m_index[i] != 0)
        {
            return false;
        }
    }

    return true;
}

size_t SatoriRegion::StartAllocating(size_t minAllocSize, size_t allocBytes)
{
    _ASSERTE(!IsAllocating());

    SatoriFreeListObject* freeObj = nullptr;
    DWORD bucket;

    // Free list objects are bucketized by capacity (not by size!).
    // A free list obj of capacity X can accept allocation
    // of an object of size X with MIN_FREE_SIZE remaining
    // for the parseability terminator.

    // skip buckets that certainly will not fit.
    if (minAllocSize <= Satori::MIN_FREELIST_CAPACITY)
    {
        bucket = 0;
    }
    else
    {
        BitScanReverse64(&bucket, minAllocSize);
        bucket = bucket - Satori::MIN_FREELIST_CAPACITY_BITS;
        _ASSERTE(bucket >= 0 && bucket < Satori::FREELIST_COUNT);

        // this bucket _may_ contain large enough free objects.
        // we will opportunistically test the first one, but will not go further.
        freeObj = m_freeLists[bucket];
        if (freeObj)
        {
            size_t capacity = freeObj->FreeObjCapacity();
            if (capacity >= minAllocSize)
            {
                goto hasObj;
            }
        }

        // skip to the next bucket, which will certainly fit if nonempty
        bucket++;
    }

    {
        // Find the lowest nonempty bucket from here on. The mask has a bit for every nonempty bucket.
        _ASSERTE(bucket <= Satori::FREELIST_COUNT);
        size_t nonEmpty = (size_t)m_nonEmptyFreeLists >> bucket;
        if (nonEmpty == 0)
        {
            return 0;
        }

        DWORD offset;
        BitScanForward64(&offset, nonEmpty);
        bucket += offset;
        freeObj = m_freeLists[bucket];
        _ASSERTE(freeObj != nullptr);
    }

hasObj:
    SatoriFreeListObject* next = freeObj->m_nextInFreeList;
    m_freeLists[bucket] = next;
    if (next == nullptr)
    {
        m_freeListTails[bucket] = nullptr;
        m_nonEmptyFreeLists &= (uint16_t)~(1u << bucket);
    }

    size_t freeObjSize = freeObj->FreeObjSize();
    _ASSERTE(freeObjSize >= minAllocSize + Satori::MIN_FREE_SIZE);
    _ASSERTE(freeObj->FreeObjCapacity() ==  freeObjSize - Satori::MIN_FREE_SIZE);
    size_t zeroedEnd = freeObj->ZeroedEnd();

    m_freeListCapacities[bucket] -= (uint32_t)(freeObjSize - Satori::MIN_FREE_SIZE);
    _ASSERTE(m_freeLists[bucket] != nullptr || m_freeListCapacities[bucket] == 0);
    m_allocStart = freeObj->Start();
    m_allocEnd = m_allocStart + freeObjSize;
    m_allocZeroedEnd = 0;

    if (zeroedEnd > m_allocStart + sizeof(SatoriFreeListObject))
    {
        _ASSERTE(zeroedEnd <= m_allocEnd);

        // The free space after the free list header is known to be zeroed.
        // Zero the header too, then the whole range up to zeroedEnd will not need zeroing.
        memset((void*)m_allocStart, 0, sizeof(SatoriFreeListObject));
        m_allocZeroedEnd = zeroedEnd;

#ifdef _DEBUG
        for (size_t i = m_allocStart; i < m_allocZeroedEnd; i += sizeof(size_t))
        {
            _ASSERTE(*(size_t*)i == 0);
        }
#endif
    }

    // Assume all will be used.
    // We will deduct back the unused part when we stop allocating.
    SetOccupancy(m_occupancy + freeObjSize);
    m_tlgcAllocEnd = ComputeTlgcAllocEnd(minAllocSize, allocBytes);
    ClearIndicesForAllocRange();
    _ASSERTE(GetAllocRemaining() >= minAllocSize);
    _ASSERTE(GetTlgcAllocRemaining() >= minAllocSize);
    m_sweepsSinceLastAllocation = 0;

    return m_allocStart;
}

void SatoriRegion::StopAllocating(size_t allocPtr, size_t zeroedEnd)
{
    _ASSERTE(IsAllocating());
    _ASSERTE(allocPtr != 0);
    _ASSERTE(zeroedEnd <= m_allocStart);

    m_maxParseableEnd = max(m_maxParseableEnd, allocPtr);

    // Make unused allocation span parseable
    // Unbuffered allocs like Huge, will consume whole allocation.
    // Buffered/FreeList allocs will have extra space enough to fit a terminator.
    if (allocPtr != m_allocEnd)
    {
        // The unused span starts with [allocPtr, zeroedEnd) that the caller knows to be zeroed.
        // If that reaches m_allocStart, it continues with what we know to be zeroed.
        // Remember that, so that we would not zero it again when we allocate from this span.
        zeroedEnd = max(zeroedEnd, allocPtr);
        if (zeroedEnd == m_allocStart)
        {
            zeroedEnd = max(zeroedEnd, m_allocZeroedEnd);
        }

        if (zeroedEnd <= allocPtr + sizeof(SatoriFreeListObject))
        {
            // nothing worth remembering
            zeroedEnd = 0;
        }

#ifdef _DEBUG
        for (size_t i = allocPtr; i < zeroedEnd; i += sizeof(size_t))
        {
            _ASSERTE(*(size_t*)i == 0);
        }
#endif

        m_used = max(m_used, allocPtr + Satori::MIN_FREE_SIZE);
        size_t unused = m_allocEnd - allocPtr;
        _ASSERTE(m_occupancy >= unused);
        SetOccupancy(m_occupancy - unused);
        SatoriObject* freeObj = SatoriObject::FormatAsFree(allocPtr, unused, zeroedEnd);
        ReturnFreeSpace(freeObj, unused);
    }

    m_allocStart = m_allocEnd = m_tlgcAllocEnd = 0;
    m_allocZeroedEnd = 0;
}

void SatoriRegion::StopAllocating()
{
    StopAllocating(m_allocStart);
}

void SatoriRegion::SetMinFreeListCapacity(size_t capacity)
{
    _ASSERTE(capacity == Satori::MIN_FREELIST_CAPACITY || capacity == Satori::REGULAR_MIN_FREELIST_CAPACITY);
    s_minFreeListCapacity = capacity;
}

// The recycler takes the count and sets what to count next in the blocking phase, when nothing sweeps or relocates.
// The sweeping that the GC before left is done by then, so all of it is counted as that GC set.
void SatoriRegion::CountDeadBytes(DeadBytes what)
{
    s_deadBytesToCount = what;
}

size_t SatoriRegion::TakeDeadBytes()
{
    size_t dead = s_deadBytes;
    s_deadBytes = 0;
    return dead;
}

void SatoriRegion::NoteDeadBytes(size_t occupancyBefore, size_t occupancyAfter, size_t sweptOccupancy)
{
    DeadBytes what = s_deadBytesToCount;
    if (what != DeadBytes::None && occupancyBefore > occupancyAfter)
    {
        size_t dead = occupancyBefore - occupancyAfter;
        if (what == DeadBytes::InSweptObjects)
        {
            dead = min(dead, sweptOccupancy);
        }

        if (dead != 0)
        {
            Interlocked::ExchangeAdd64(&s_deadBytes, dead);
        }
    }
}

size_t SatoriRegion::SweptOccupancy()
{
    return m_sweptOccupancy;
}

void SatoriRegion::AddFreeSpace(SatoriObject* freeObj, size_t size)
{
    _ASSERTE(freeObj->Size() == size);
    _ASSERTE(size >= Satori::MIN_FREE_SIZE);
    // capacity is smaller than size to make sure the span can always be made parseable
    // after allocating objects in it.
    size_t capacity = size - Satori::MIN_FREE_SIZE;
    if (capacity < s_minFreeListCapacity)
    {
        return;
    }

    SatoriFreeListObject* freeListObj = (SatoriFreeListObject*)freeObj;
    DWORD bucket;
    BitScanReverse64(&bucket, capacity);
    bucket -= (Satori::MIN_FREELIST_CAPACITY_BITS);
    _ASSERTE(bucket >= 0);
    _ASSERTE(bucket < Satori::FREELIST_COUNT);

    _ASSERTE(m_freeLists[bucket] != nullptr || m_freeListCapacities[bucket] == 0);
    _ASSERTE(capacity == freeListObj->FreeObjCapacity());
    // Space found by sweeping or compacting is not known to be zeroed. (see FormatAsFree)
    _ASSERTE(freeListObj->ZeroedEnd() <= freeListObj->Start());
    m_freeListCapacities[bucket] += (uint32_t)capacity;

    // insert at the tail
    freeListObj->m_nextInFreeList = nullptr;
    if (m_freeLists[bucket] == nullptr)
    {
        m_freeLists[bucket] = m_freeListTails[bucket] = freeListObj;
        m_nonEmptyFreeLists |= (uint16_t)(1u << bucket);
        return;
    }

    SatoriFreeListObject* tailObj = m_freeListTails[bucket];
    _ASSERTE(tailObj);
    tailObj->m_nextInFreeList = freeListObj;
    m_freeListTails[bucket] = freeListObj;
}

void SatoriRegion::ReturnFreeSpace(SatoriObject* freeObj, size_t size)
{
    _ASSERTE(freeObj->Size() == size);
    _ASSERTE(size >= Satori::MIN_FREE_SIZE);
    // capacity is smaller than size to make sure the span can always be made parseable
    // after allocating objects in it.
    size_t capacity = size - Satori::MIN_FREE_SIZE;
    if (capacity < s_minFreeListCapacity)
    {
        return;
    }

    SatoriFreeListObject* freeListObj = (SatoriFreeListObject*)freeObj;
    DWORD bucket;
    BitScanReverse64(&bucket, capacity);
    bucket -= (Satori::MIN_FREELIST_CAPACITY_BITS);
    _ASSERTE(bucket >= 0);
    _ASSERTE(bucket < Satori::FREELIST_COUNT);

    _ASSERTE(m_freeLists[bucket] != nullptr || m_freeListCapacities[bucket] == 0);
    _ASSERTE(capacity == freeListObj->FreeObjCapacity());
    m_freeListCapacities[bucket] += (uint32_t)capacity;

    // insert at the head, since we are returning what we recently took.
    freeListObj->m_nextInFreeList = m_freeLists[bucket];

    if (m_freeLists[bucket] == nullptr)
    {
        m_freeListTails[bucket] = freeListObj;
        m_nonEmptyFreeLists |= (uint16_t)(1u << bucket);
    }

    m_freeLists[bucket] = freeListObj;
}

bool SatoriRegion::HasFreeSpaceInTopBucket()
{
    return (m_nonEmptyFreeLists & (1u << (Satori::FREELIST_COUNT - 1))) != 0;
}

bool SatoriRegion::CanFitAllocation(size_t size)
{
    if (GetAllocRemaining() >= size)
    {
        return true;
    }

    int32_t bucket = SatoriUtil::BucketForAlloc(size);
    return bucket < Satori::FREELIST_COUNT && ((size_t)m_nonEmptyFreeLists >> bucket) != 0;
}

size_t SatoriRegion::FreeSpaceInTopNBuckets(int n)
{
    size_t result = 0;
    for (int bucket = Satori::FREELIST_COUNT -  n; bucket < Satori::FREELIST_COUNT; bucket++)
    {
        result += m_freeListCapacities[bucket];
    }

    return result;
}

size_t SatoriRegion::UsableCapacity()
{
    return GetAllocRemaining() + FreeSpaceInTopNBuckets(Satori::FREELIST_COUNT);
}

size_t SatoriRegion::TakeBudgetCharge(bool gcIsStarting)
{
    // The usable capacity at the start of the current accounting period.
    // If a GC took the region while it stayed attached and the owner has not allocated from it since,
    // the period has not started yet. It would start with what the region has now.
    size_t usableAtStart = m_usableBaselineStale ? UsableCapacity() : m_usableAtAttach;

    if (!gcIsStarting)
    {
        // The allocating owner retired the region. Whatever is left in it cannot be allocated from until
        // a GC sweeps the region, thus the region is charged for all the usable capacity it had, used or not.
        _ASSERTE(!IsAttachedToAllocatingOwner());
        return usableAtStart;
    }

    // A GC is starting and deactivates the region. The GC will reclaim what is left, so charge only what was used.
    // If the region stays attached, the owner starts a new period when it resumes allocating.
    size_t usableNow = UsableCapacity();
    m_usableBaselineStale = true;

    // NB: thread-local GC may turn fragments that were too small to be usable into usable space,
    //     so the region may have more usable capacity than it started with.
    return usableAtStart > usableNow ? usableAtStart - usableNow : 0;
}

int SatoriRegion::GetMaxFreeBucket()
{
#if _DEBUG
    for (int bucket = 0; bucket < Satori::FREELIST_COUNT; bucket++)
    {
        _ASSERTE(((m_nonEmptyFreeLists >> bucket) & 1) == (m_freeLists[bucket] != nullptr));
    }
#endif

    DWORD bucket;
    if (!BitScanReverse64(&bucket, m_nonEmptyFreeLists))
    {
        return -1;
    }

    return (int)bucket;
}

SatoriPage* SatoriRegion::ContainingPage()
{
    return m_containingPage;
}

SatoriRegion* SatoriRegion::NextInPage()
{
    return m_containingPage->NextInPage(this);
}

// What every region has committed from its start: the header, and the memory that its first allocations zero.
// The claim commits it, and nothing decommits it while the region is a region. (see SatoriPage::FormatClaimed and TryDecommitAbove)
// The exception is a region that AllocOnHeap allocates from, which nothing else uses: it commits only what it uses. (see TryDecommitTightAbove)
// Regions are aligned to 2 MB, which the commit granularity divides, so this is the same from the start of any region.
size_t SatoriRegion::MinCommitSize(size_t regionSize)
{
    return min(ALIGN_UP(offsetof(SatoriRegion, m_syncBlock) + SatoriUtil::MinZeroInitSize(), SatoriUtil::CommitGranularity()), regionSize);
}

// Decommits what the region has committed above the address, rounded up to the commit granularity,
// but not what every region keeps committed. (see MinCommitSize)
// The finalization queue does that with its regions: a claimed region can come
// committed beyond what it needs.
bool SatoriRegion::TryDecommitAbove(size_t address)
{
    _ASSERTE(address >= (size_t)&m_syncBlock && address <= End());
    size_t decommitStart = max(ALIGN_UP(address, SatoriUtil::CommitGranularity()), Start() + MinCommitSize(Size()));
    if (decommitStart >= m_committed)
    {
        return false;
    }

    return TryDecommitFrom(decommitStart);
}

// Decommits what the region has committed from decommitStart.
bool SatoriRegion::TryDecommitFrom(size_t decommitStart)
{
    _ASSERTE(decommitStart < m_committed);

    // The decommit stays inside the last granule, above its start, so the start of every granule
    // of the region stays committed. A granule start is where the header of a region that was freed could have been, and a thread may still
    // be reading it. (see SatoriPage::EnterUnownedHeaderRead, and TryPopDrainOnly in SatoriQueue.h)
    _ASSERTE(decommitStart > End() - Satori::REGION_SIZE_GRANULARITY);

    size_t decommitSize = m_committed - decommitStart;
    if (GCToOSInterface::VirtualDecommit((void*)decommitStart, decommitSize))
    {
        m_committed = decommitStart;
        m_used = min(m_used, decommitStart);
        m_containingPage->Heap()->DecBytesCommitted(decommitSize);
        return true;
    }

    return false;
}

// For a region that AllocOnHeap allocates from. Such a region commits and decommits at HugeCommitGranularity: with THP the commit
// granularity is the whole region, and Allocate would commit all of it. Its commit can be below MinCommitSize, since nothing else
// allocates in it, and the GC does not look past its header. (it has generation -1)

// How much of a blank region, from its start, its first allocation of the given size needs committed. (see CommitSizeForAlloc)
size_t SatoriRegion::TightCommitSizeForAlloc(size_t allocSize)
{
    _ASSERTE(SatoriUtil::HugeCommitGranularity() % Satori::WATERMARK_UNIT == 0);
    return ALIGN_UP(offsetof(SatoriRegion, m_firstObject) + allocSize + Satori::MIN_FREE_SIZE, SatoriUtil::HugeCommitGranularity());
}

// Commits the region up to the address, rounded up to HugeCommitGranularity, so that Allocate below the address has nothing to commit.
bool SatoriRegion::TryCommitTightTo(size_t address)
{
    _ASSERTE(address <= End());
    size_t commitEnd = ALIGN_UP(address, SatoriUtil::HugeCommitGranularity());
    if (commitEnd <= m_committed)
    {
        return true;
    }

    size_t toCommit = commitEnd - m_committed;
    if (!m_containingPage->Heap()->Commit((void*)m_committed, toCommit))
    {
        return false;
    }

    m_committed = commitEnd;
    return true;
}

// Decommits what the region has committed above the address, rounded up to HugeCommitGranularity, but not its header
// or the start of a granule. (see TryDecommitFrom)
bool SatoriRegion::TryDecommitTightAbove(size_t address)
{
    _ASSERTE(address >= (size_t)&m_firstObject && address <= End());
    size_t granularity = SatoriUtil::HugeCommitGranularity();
    size_t keep = ALIGN_UP(offsetof(SatoriRegion, m_firstObject), granularity);
    size_t decommitStart = max(ALIGN_UP(address, granularity), End() - Satori::REGION_SIZE_GRANULARITY + keep);
    if (decommitStart >= m_committed)
    {
        return false;
    }

    return TryDecommitFrom(decommitStart);
}

void SatoriRegion::TryCommit()
{
    if (m_committed < m_end)
    {
        size_t toCommit =  m_end - m_committed;
        if (m_containingPage->Heap()->Commit((void*)m_committed, toCommit))
        {
            m_committed = m_end;
        }
    }
}

void SatoriRegion::ZeroInitAndLink(SatoriRegion* prev)
{
    if (m_used > (size_t)&m_syncBlock)
    {
        memset(&m_syncBlock, 0, m_used - (size_t)&m_syncBlock);
    }

    m_next = prev;
    if (prev)
    {
        prev->m_prev = this;
    }
}

size_t SatoriRegion::Allocate(size_t size, bool zeroInitialize)
{
    size_t dirtyStart, dirtyEnd;
    size_t chunkStart = AllocateDirty(size, &dirtyStart, &dirtyEnd);
    if (chunkStart && zeroInitialize && dirtyEnd > dirtyStart)
    {
        memset((void*)dirtyStart, 0, dirtyEnd - dirtyStart);
    }

    return chunkStart;
}

// Same as Allocate without zeroing. [dirtyStart, dirtyEnd) is the part of the allocated chunk that is not known
// to contain zeroes. (it may be empty)
// This is for allocating under a lock - the caller zeroes after leaving the lock, and only what needs it.
size_t SatoriRegion::AllocateDirty(size_t size, size_t* dirtyStart, size_t* dirtyEnd)
{
    _ASSERTE(m_containingQueue == nullptr);

    size_t chunkStart = m_allocStart;
    size_t chunkEnd = chunkStart + size;
    if (chunkEnd <= m_allocEnd - Satori::MIN_FREE_SIZE)
    {
        // commit a bit more - in case we need to append a parseability terminator.
        size_t ensureCommitted = chunkEnd + Satori::MIN_FREE_SIZE;
        if (ensureCommitted > m_committed)
        {
            size_t newComitted = SatoriUtil::CommitTarget((size_t)this, m_committed, ensureCommitted);
            if (!m_containingPage->Heap()->Commit((void*)m_committed, newComitted - m_committed))
            {
                // Near the hard limit, the step may not fit when what the chunk needs does. Then commit only that.
                // The step is a multiple of the commit granularity, so this is never more than the step.
                size_t minCommitted = ALIGN_UP(ensureCommitted, SatoriUtil::CommitGranularity());
                if (minCommitted == newComitted ||
                    !m_containingPage->Heap()->Commit((void*)m_committed, minCommitted - m_committed))
                {
                    return 0;
                }

                newComitted = minCommitted;
            }

            m_committed = newComitted;
        }

        // what is below m_allocZeroedEnd or above m_used is already zeroed.
        // NB: this must be computed before m_used moves past the chunk.
        *dirtyStart = max(chunkStart, m_allocZeroedEnd);
        *dirtyEnd = min(m_used, chunkEnd);

#ifdef _DEBUG
        for (size_t i = chunkStart; i < min(chunkEnd, m_allocZeroedEnd); i += sizeof(size_t))
        {
            _ASSERTE(*(size_t*)i == 0);
        }
#endif

        m_allocStart = chunkEnd;
        m_used = max(m_used, chunkEnd);
        return chunkStart;
    }

    return 0;
}

// In rare cases a huge object would not cross into the last granule of its region: when the allocation is huge only because
// of parseability padding, or when the object ends exactly where the last granule starts. Such an object is padded in front.
size_t SatoriRegion::HugeObjectOffset(size_t regionSize, size_t size)
{
    _ASSERTE(regionSize > Satori::REGION_SIZE_GRANULARITY);
    size_t offset = offsetof(SatoriRegion, m_firstObject);
    if (offset + size <= regionSize - Satori::REGION_SIZE_GRANULARITY)
    {
        offset += Satori::MIN_FREE_SIZE;
    }

    return offset;
}

// The region contains one object, so only the pages for the object and its filler are committed.
// HugeCommitGranularity is a whole number of watermark units that divides a granule, so the commit of the region stays
// a whole number of watermark units. (see SatoriPage::FreeRegion)
size_t SatoriRegion::HugeCommitSize(size_t regionSize, size_t size)
{
    _ASSERTE(Satori::REGION_SIZE_GRANULARITY % SatoriUtil::HugeCommitGranularity() == 0);
    _ASSERTE(SatoriUtil::HugeCommitGranularity() % Satori::WATERMARK_UNIT == 0);
    size_t commitSize = ALIGN_UP(HugeObjectOffset(regionSize, size) + size + Satori::MIN_FREE_SIZE, SatoriUtil::HugeCommitGranularity());
    _ASSERTE(commitSize <= regionSize);
    // The object crosses into the last granule, so the first one is committed in full.
    _ASSERTE(commitSize >= MinCommitSize(regionSize));
    return commitSize;
}

// The allocation starts at the first object and needs MIN_FREE_SIZE more committed after it, as AllocateDirty does.
// Not less than what every region has committed. (see MinCommitSize)
// The commit granularity is a whole number of watermark units.
size_t SatoriRegion::CommitSizeForAlloc(size_t allocSize)
{
    _ASSERTE(SatoriUtil::CommitGranularity() % Satori::WATERMARK_UNIT == 0);
    size_t commitSize = ALIGN_UP(offsetof(SatoriRegion, m_firstObject) + allocSize + Satori::MIN_FREE_SIZE, SatoriUtil::CommitGranularity());
    return max(commitSize, MinCommitSize(Satori::REGION_SIZE_GRANULARITY));
}

size_t SatoriRegion::AllocateHuge(size_t size, bool zeroInitialize)
{
    _ASSERTE(ValidateBlank());
    _ASSERTE(GetAllocRemaining() >= size);
    _ASSERTE(m_allocEnd > Start() + Satori::REGION_SIZE_GRANULARITY);
    _ASSERTE(m_allocStart == (size_t)&m_firstObject);

    size_t chunkStart = Start() + HugeObjectOffset(Size(), size);
    size_t chunkEnd = chunkStart + size;

    // huge allocation should cross the end of the first granule.
    _ASSERTE(chunkEnd > Start() + Satori::REGION_SIZE_GRANULARITY);
    _ASSERTE(chunkStart <= Start() + Satori::REGION_SIZE_GRANULARITY);

    // The claim of the region committed the pages for the object and its filler, before it published the region.
    _ASSERTE(m_committed >= Start() + HugeCommitSize(Size(), size));

    if (zeroInitialize)
    {
        size_t zeroInitStart = chunkStart;
        size_t zeroUpTo = min(m_used, chunkEnd);
        ptrdiff_t zeroInitCount = zeroUpTo - zeroInitStart;
        if (zeroInitCount > 0)
        {
            memset((void*)zeroInitStart, 0, zeroInitCount);
        }
    }

    m_used = max(m_used, chunkEnd);
    m_maxParseableEnd = max(m_maxParseableEnd, chunkEnd);

    // if did not allocate from start, there could be MIN_FREE_SIZE fillable space before the obj.
    m_allocEnd = chunkStart;

    // space after chunkEnd is a waste, no normal object can start there.
    // if there is dirty space after the chunkEnd,
    // zero-out what would be the next obj MT in debug - to catch if we walk there by accident.
#ifdef _DEBUG
    if (m_used - chunkEnd > sizeof(size_t))
    {
        *((size_t*)chunkEnd) = 0;
    }
#endif
    _ASSERTE(m_allocEnd < Start() + Satori::REGION_SIZE_GRANULARITY);
    return chunkStart;
}

// Finds an object that contains the given location.
//
// Assumptions that caller must arrange or handle:
//  - we may return a Free object here.
//  - locations before the first object and after the last object match to the First/Last objects
//  - location must not be inside unparseable unconsumed budget when actively allocating.
//
// Typical uses:
//  - precise root marking.
//         not in allocating mode (not attached to allocation context, parsable)
//         always provides real refs into real objects.
//  - conservative root marking
//         not in allocating mode
//         can give refs pointing to Free
//  - escape checks for array copying.
//         always provides refs into real objects
//         may be in allocation mode, but uses the region owned by current thread, thus no allocations could happen concurrently.
//  - iterating over card table - 
//         not in allocating mode
//         can give refs pointing to Free. (because of card granularity)
//
// hint, if not null, is a known object start. It is used as the starting point if it is closer
// to the location than what we would otherwise find. (Ex: where a walk over a preceding range stopped)
SatoriObject* SatoriRegion::FindObject(size_t location, SatoriObject* hint)
{
    _ASSERTE(m_generation >= 0);
    _ASSERTE(location >= Start());
    _ASSERTE(location < End());
    _ASSERTE(m_unfinishedAllocationCount == 0);

    location = min(location, Start() + Satori::REGION_SIZE_GRANULARITY);

    // start search from the first object or after unparseable alloc gap
    SatoriObject* o = (IsAllocating() && (location >= m_allocEnd)) ?
                                 (SatoriObject*)m_allocEnd :
                                 FirstObject();

    if (hint != nullptr && hint->Start() > o->Start() && hint->Start() <= location)
    {
        _ASSERTE(hint->SameRegion(this));
        o = hint;
    }

    // use a better start obj if we have one in the index
    size_t limit = LocationToIndex(o->Start());
    for (size_t current = LocationToIndex(location); current > limit; current--)
    {
        int offset = m_index[current];
        if (offset)
        {
            SatoriObject* indexed = (SatoriObject*)(Start() + offset);
            if (indexed->Start() > o->Start())
            {
                o = indexed;
                if (o->End() > location)
                {
                    return o;
                }
            }

            break;
        }
    }

    // walk to the location and update index on the way
    SatoriObject* next = o->Next();
    while (next->Start() <= location)
    {
        SetIndicesForObject(o, next->Start());

        o = next;
        next = next->Next();
    }

    return o;
}

SatoriObject* SatoriRegion::FindMarkedObjectFrom(size_t location, size_t limit, SatoriObject* hint)
{
    // the bitmap covers only the first granule, a huge region has only one object anyways.
    // NB: the limit is clipped to the first granule too, so the location may be past the limit.
    if (location >= Start() + Satori::REGION_SIZE_GRANULARITY)
    {
        return FindObject(location, hint);
    }

    _ASSERTE(location < limit);

    location = max(location, FirstObject()->Start());

    // Only marked objects have bits (at their starts), so the last bit at or before the location
    // is the last marked object that starts before the location.
    // If it does not reach the location, the object at the location, if any, is not marked.
    // NB: the region is being marked - other threads may be setting marks while we look, thus every word of the bitmap
    //     is read once, with a volatile load. An object that gets its mark after we have looked is not missed:
    //     it is traced through the mark queues, or, on overflow, dirties the cards after the mark is set.
    //     (see SatoriPage::DirtyCardsForRange)
    const size_t MAX_BACK_WORDS = 64;
    size_t bitmapIndex;
    int offset = ((SatoriObject*)location)->GetMarkBitAndWord(&bitmapIndex);
    size_t lowest = bitmapIndex > BITMAP_START + MAX_BACK_WORDS ? bitmapIndex - MAX_BACK_WORDS : BITMAP_START;
    size_t word = VolatileLoadWithoutBarrier(&m_bitmap[bitmapIndex]) & (((size_t)2 << offset) - 1);
    while (word == 0)
    {
        if (bitmapIndex <= lowest)
        {
            if (bitmapIndex > BITMAP_START)
            {
                // Nothing is marked in the scanned window, but a marked object that contains the location
                // may start further back. The index can tell us where objects start without walking them.
                // An indexed object covers the start of its granule, thus the object that contains the location
                // starts at or after the indexed object.
                size_t windowStart = ObjectForMarkBit(bitmapIndex, 0)->Start();
                for (size_t current = LocationToIndex(location); current > LocationToIndex(windowStart); current--)
                {
                    int indexOffset = m_index[current];
                    if (indexOffset)
                    {
                        SatoriObject* indexed = (SatoriObject*)(Start() + indexOffset);
                        if (indexed->Start() < windowStart &&
                            indexed->Start() + indexed->Size() > location &&
                            IsMarkedAtomic(indexed))
                        {
                            // a marked object from before the window contains the location
                            return indexed;
                        }

                        // otherwise the object that contains the location starts in the window
                        // (or is the indexed object that is not marked), thus it is not marked.
                        return SkipUnmarked((SatoriObject*)location, limit);
                    }
                }

                // do it the slow way.
                return FindObject(location, hint);
            }

            // nothing is marked before the location
            return SkipUnmarked((SatoriObject*)location, limit);
        }

        word = VolatileLoadWithoutBarrier(&m_bitmap[--bitmapIndex]);
    }

    DWORD bit;
    BitScanReverse64(&bit, word);
    SatoriObject* candidate = ObjectForMarkBit(bitmapIndex, bit);
    if (candidate->Start() + candidate->Size() > location)
    {
        return candidate;
    }

    return SkipUnmarked((SatoriObject*)location, limit);
}

template <bool isConservative>
void SatoriRegion::MarkFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    ((ThreadLocalScanContext*)sc)->stackSlots++;
    SatoriRegion* region = (SatoriRegion*)sc->_unused1;
    size_t location = (size_t)*ppObject;

    // ignore objects outside of the current region.
    // this also rejects nulls and byrefs pointing to stack.
    if (location < (size_t)region->FirstObject() || location >= region->End())
    {
        return;
    }

    SatoriObject* o = (SatoriObject*)location;
    if (flags & GC_CALL_INTERIOR)
    {
        o = region->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }

    // pinned objects do not move, the relocation walk does not report pinned slots.
    if (!(flags & GC_CALL_PINNED))
    {
        ((ThreadLocalScanContext*)sc)->rootCache->Record(ppObject, o);
    }

    if (!region->IsMarked(o))
    {
        region->SetMarked(o);
        size_t size = region->AddSurvivorLocal(o);
        if (region->PushToMarkStackIfHasPointers(o))
        {
            ((ThreadLocalScanContext*)sc)->pointerBytes += size;
        }
    }

    if (flags & GC_CALL_PINNED)
    {
        // escaped objects do not move, no need to remember that they are pinned.
        if (!region->IsEscaped(o))
        {
            region->SetPinnedLocal(o);
        }
    }
}

inline bool SatoriRegion::PushToMarkStackIfHasPointers(SatoriObject* obj)
{
    _ASSERTE(obj->SameRegion(this));
    _ASSERTE(!obj->GetNextInLocalMarkStack());

    if (obj->RawGetMethodTable()->ContainsGCPointersOrCollectible())
    {
        obj->SetNextInLocalMarkStack(m_markStack);
        _ASSERTE(m_markStack == obj->GetNextInLocalMarkStack());
        m_markStack = (int32_t)(obj->Start() - this->Start());
        return true;
    }

    return false;
}

inline SatoriObject* SatoriRegion::PopFromMarkStack()
{
    if (m_markStack != 0)
    {
        SatoriObject* o = (SatoriObject*)(this->Start() + m_markStack);
        m_markStack = o->GetNextInLocalMarkStack();
        o->ClearNextInLocalMarkStack();
        return o;
    }

    return nullptr;
}

bool SatoriRegion::AnyExposed(size_t first, size_t length)
{
    _ASSERTE(length % 8 == 0);

    size_t last = first + length - sizeof(size_t);
    _ASSERTE(((SatoriObject*)first)->SameRegion(this));
    _ASSERTE(((SatoriObject*)last)->SameRegion(this));

    size_t bitmapIndexF;
    size_t maskF = (size_t)-1 << ((SatoriObject*)first)->GetMarkBitAndWord(&bitmapIndexF);

    size_t bitmapIndexL;
    size_t maskL = (size_t)-1 >> (63 - ((SatoriObject*)last)->GetMarkBitAndWord(&bitmapIndexL));

    if (bitmapIndexF == bitmapIndexL)
    {
        return m_bitmap[bitmapIndexF] & (maskF & maskL);
    }

    if (m_bitmap[bitmapIndexF] & maskF)
    {
        return true;
    }

    for (size_t i = bitmapIndexF + 1; i < bitmapIndexL; i++)
    {
        if (m_bitmap[i])
        {
            return true;
        }
    }

    return m_bitmap[bitmapIndexL] & maskL;
}

void SatoriRegion::EscapeRecursively(SatoriObject* o)
{
    _ASSERTE(this->IsEscapeTrackedByCurrentThread());
    _ASSERTE(o->SameRegion(this));

    if (IsEscaped(o))
    {
        return;
    }

    size_t size = o->Size();
    SetEscapedExtent(o, size);
    m_escapedSize += (int32_t)size;

    if (!o->RawGetMethodTable()->ContainsGCPointers())
    {
        return;
    }

    EscapeReachable(o);
}

// Escapes everything reachable from an escaped object.
// NB: not inlined, so that the queue (and the stack protection that comes with a local array)
//     is not on the more common paths in EscapeRecursively.
NOINLINE void SatoriRegion::EscapeReachable(SatoriObject* o)
{
    // now recursively mark all the objects reachable from escaped object.
    ThreadLocalPrefetchQueue queue;
    while (true)
    {
        _ASSERTE(IsEscaped(o));
        o->ForEachObjectRef(
            [&](SatoriObject** ref)
            {
                // recursively escape all currently reachable objects
                SatoriObject* child = *ref;
                if (child->SameRegion(this) && !IsEscaped(child))
                {
                    // This is enough to know that the child is escaped. The other bits are set when the size is known.
                    // (not reading the object here is the point of the queue)
                    SetEscaped(child);
                    if (SatoriObject* oldest = queue.Push(child))
                    {
                        size_t size = oldest->Size();
                        SetEscapedExtent(oldest, size);
                        m_escapedSize += (int32_t)size;
                        PushToMarkStackIfHasPointers(oldest);
                    }
                }
            }
        );

        o = PopFromMarkStack();
        while (o == nullptr)
        {
            // the mark stack is empty, take the oldest queued object.
            SatoriObject* queued = queue.Pop();
            if (queued == nullptr)
            {
                // everything reachable is escaped.
                return;
            }

            size_t size = queued->Size();
            SetEscapedExtent(queued, size);
            m_escapedSize += (int32_t)size;
            PushToMarkStackIfHasPointers(queued);
            o = PopFromMarkStack();
        }
    }
}

// Checks whether assigning [src, src+len) into [dst, dst+len) is a thread-local
// assignment, i.e. nothing becomes reachable from outside of the current thread.
// "this" is the current thread's escape-tracking (gen0) region.
// As a side effect records escapes for anything that does become reachable.
bool SatoriRegion::CheckEscapeRange(size_t dst, size_t src, size_t len)
{
    _ASSERTE(IsEscapeTrackedByCurrentThread());

    // dst is current region
    if ((dst ^ Start()) < Satori::REGION_SIZE_GRANULARITY)
    {
        // if dst is not exposed, we are done
        if (!AnyExposed(dst, len))
        {
            // thread-local assignment
            return true;
        }

        // The destination is in this region and is exposed, thus whatever lands there becomes
        // reachable from outside and must be escaped.
        // The destination is a real object in our own region, so we can get its ref map and
        // know exactly which of the copied words are references - no need to guess and no need
        // to validate the values, they are references by construction.
        SatoriObject* containingDstObj = FindObject(dst);
        containingDstObj->ForEachObjectRef(
            [&](SatoriObject** dstRef)
            {
                // the value that will land in this slot comes from the same offset in src
                SatoriObject* child = *(SatoriObject**)((size_t)dstRef - dst + src);
                if (child->SameRegion(this))
                {
                    EscapeRecursively(child);
                }
            },
            containingDstObj->Size(),
            dst,
            dst + len,
            /* includeCollectibleAllocator */ false
        );

        return false;
    }

    // dst is in the heap - the caller has checked that before getting here.
    _ASSERTE(SatoriHeap::IsInHeap(dst));

    // src is in current region. dst is some other region
    if ((src ^ Start()) < Satori::REGION_SIZE_GRANULARITY)
    {
        // if src is not yet exposed, escape ref children in the copy range
        if (!AnyExposed(src, len))
        {
            SatoriObject* containingSrcObj = FindObject(src);
            containingSrcObj->ForEachObjectRef(
                [&](SatoriObject** ref)
                {
                    SatoriObject* child = *ref;
                    if (child->SameRegion(this))
                    {
                        EscapeRecursively(child);
                    }
                },
                containingSrcObj->Size(),
                src,
                src + len,
                /* includeCollectibleAllocator */ false
            );
        }

        return false;
    }

    if (SatoriHeap::IsInHeap(src))
    {
        // This is heap-to-heap move and source is accessible to other threads already. 
        // No worries about escaping and this is not a thread-local assignment.
        return false;
    }

    // This is a case where we are copying refs out of non-heap area like stack or native heap.
    // We do not know which of the copied words are refs, so we conservatively escape any value
    // that matches a live object in this region. A non-ref word that happens to have a matching
    // bit pattern may cause an extra escape, which is safe - it only costs some tracking
    // precision, and is much cheaper than giving up escape tracking for the whole region.
    //
    // Note: we only ever probe this region, which is owned by the current thread, so walking it
    // (and updating its index in FindObject) is safe here.
    //
    // FindObject must not be given a location inside the unconsumed allocation budget, since
    // that range is not parseable as a sequence of objects. A real object ref can never point
    // there, but an arbitrary word can, so we have to exclude that range explicitly.
    // No allocation can happen concurrently in this region, so the range is stable here.
    // m_allocStart is the end of the reserved buffer, not the end of its initialized objects.
    gc_alloc_context* context = GCToEEInterface::GetAllocContext();
    _ASSERTE((SatoriRegion*)context->gc_reserved_1 == this);
    size_t allocGapStart = IsAllocating() ? (size_t)context->alloc_ptr : 0;
    size_t allocGapEnd = IsAllocating() ? m_allocEnd : 0;

    // hoisted out of the loop - EscapeRecursively does not change these, but the compiler
    // can't know that and would have to reload them on every iteration.
    size_t firstObject = FirstObject()->Start();
    // leave a word of headroom so that probing the escape bit (which is at +1 word) stays in region.
    size_t candidateLimit = min(End(), Start() + Satori::REGION_SIZE_GRANULARITY) - sizeof(size_t);

    for (size_t i = 0; i < len; i += sizeof(size_t))
    {
        SatoriObject* candidate = *(SatoriObject**)(src + i);
        size_t candidateLocation = (size_t)candidate;
        if (candidateLocation >= firstObject &&
            candidateLocation < candidateLimit &&
            // cheap bitmap check - if it is already escaped there is nothing to do.
            !IsEscaped(candidate) &&
            !(candidateLocation >= allocGapStart && candidateLocation < allocGapEnd) &&
            // NB: this is nearly always a hit - a value within the region range is nearly always a pointer to a live object.
            FindObject(candidateLocation) == candidate &&
            !candidate->IsFree())
        {
            EscapeRecursively(candidate);
        }
    }

    return false;
}

void SatoriRegion::EscapeAll()
{
    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    size_t lastEscapedEnd = FirstObject()->Start();
    size_t largeFree = 0;
    size_t pendingLargeFree = 0;
    for (SatoriObject* o = FirstObject(); o->Start() < objLimit;)
    {
        size_t size = o->Size();
        if (!o->IsFree())
        {
            EscapeShallow(o, size);
            lastEscapedEnd = o->Start() + size;
            largeFree += pendingLargeFree;
            pendingLargeFree = 0;
        }
        else if (size >= SatoriUtil::MinZeroInitSize() + Satori::MIN_FREE_SIZE)
        {
            pendingLargeFree += size;
        }

        o = (SatoriObject*)(o->Start() + size);
    }

    m_maxParseableEnd = lastEscapedEnd;
    m_unusableInPrefix = (lastEscapedEnd - FirstObject()->Start()) - largeFree;

    size_t firstIndex = LocationToIndex(lastEscapedEnd) + 1;
    memset((void*)&m_index[firstIndex], 0, (Satori::INDEX_LENGTH + 2 - firstIndex) * sizeof(int));
}

// do not recurse into children
// used when escaping all objects in the region anyways
void SatoriRegion::EscapeShallow(SatoriObject* o, size_t size)
{
    _ASSERTE(o->SameRegion(this));
    _ASSERTE(!IsEscaped(o));

    //NB: we are not checking if we exceed the escape limit here.
    //    it is possible, if we have a lot of stack roots, but highly unlikely and otherwise ok.
    //    typically objects have died and we have fewer escapes than before the GC,
    //    so we do not bother to check
    SetEscapedExtent(o, size);
    m_escapedSize += (int32_t)size;
}

void SatoriRegion::SetOccupancy(size_t occupancy, int32_t objCount)
{
    _ASSERTE(objCount == 0 || occupancy != 0);
    _ASSERTE(occupancy <= (Size() - offsetof(SatoriRegion, m_firstObject)));
    m_occupancy = occupancy;
    m_sweptOccupancy = occupancy;
    m_objCount = objCount;
}

void SatoriRegion::SetOccupancy(size_t occupancy)
{
    _ASSERTE(m_objCount == 0 || occupancy != 0);
    _ASSERTE(occupancy <= (Size() - offsetof(SatoriRegion, m_firstObject)));
    m_occupancy = occupancy;
}

namespace
{
    struct EscapeTrackingHistory
    {
        size_t stackBase;
        // length of the current untracked span, doubles on every unproductive probe
        uint8_t backoff;
        // eligible regions to attach untracked before the next probe
        uint8_t skip;
        // a tracked region is attached and its outcome is not known yet
        bool tracking;
        // thread-local GC paid off in the tracked region (see IsTlgcProductive)
        bool collected;
        // thread-local GC went beyond the refusal checks in the tracked region
        bool attempted;
    };

    thread_local EscapeTrackingHistory t_trackingHistory;
}

size_t SatoriRegion::CurrentStackDepth()
{
    size_t sp = (size_t)&sp;
    EscapeTrackingHistory& h = t_trackingHistory;
    if (sp > h.stackBase || h.stackBase - sp > Satori::REGION_SIZE_GRANULARITY)
    {
        h.stackBase = sp;
        return 0;
    }

    return h.stackBase - sp;
}

bool SatoriRegion::ShouldStartEscapeTracking()
{
    EscapeTrackingHistory& h = t_trackingHistory;
    if (h.tracking)
    {
        // Tracking of the previous region was stopped by GC, or the region was detached
        // for reasons other than running out of space. That says little about this thread
        // unless the region had a successful collection.
        h.tracking = false;
        if (h.collected)
        {
            h.backoff = 0;
        }
    }

    if (h.skip > 0 && SatoriUtil::TrackBackoffCap() > 0)
    {
        h.skip--;
        return false;
    }

    h.skip = 0;
    h.tracking = true;
    h.collected = false;
    h.attempted = false;
    return true;
}

void SatoriRegion::OnEscapeTrackingEnded(bool outOfSpace)
{
    EscapeTrackingHistory& h = t_trackingHistory;
    if (!h.tracking)
    {
        return;
    }

    h.tracking = false;
    if (h.collected)
    {
        h.backoff = 0;
    }
    else if (outOfSpace && !h.attempted)
    {
        // The region ran out of space and no thread-local GC was tried in it (the refill was too soon,
        // or the region was retired by a request that did not fit). No evidence that tracking does not pay off.
    }
    else
    {
        // the region ended without a productive thread-local GC, back off.
        int backoff = h.backoff == 0 ? 1 : h.backoff * 2;
        h.backoff = (uint8_t)min(backoff, SatoriUtil::TrackBackoffCap());
        h.skip = h.backoff;
    }
}

void SatoriRegion::OnEscapeTrackingSuppressed()
{
    t_trackingHistory.tracking = false;
}

bool SatoriRegion::IsTlgcProductive(size_t allocBytes)
{
    // Reclaimed occupancy is not a measure of success - reclaimed space may be too fragmented to reuse,
    // then thread-local GC does not help. What helps is reclaimed usable space.
    //
    // Allocating takes from the usable capacity as much as it adds to the alloc bytes, or more, if a remainder
    // too small to reuse is dropped. (bytes claimed by an allocation context, but not used yet, count on both sides)
    // Thus their sum can grow past the usable capacity at the start of the period only when thread-local GC returns
    // usable space to the free lists. The sum includes such space whether it is reused yet or not, and it is cumulative,
    // so holes that an earlier collection did not list count as soon as a later one lists them.
    if (allocBytes < m_allocBytesAtAttach)
    {
        return false;
    }

    size_t allocatedInPeriod = allocBytes - m_allocBytesAtAttach;
    return allocatedInPeriod + UsableCapacity() >= m_usableAtAttach + Satori::REGION_SIZE_GRANULARITY / 4;
}

// NB: dst is unused, it is just to avoid argument shuffle in x64 barriers
void SatoriRegion::EscapeFn(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
{
    region->EscapeRecursively(src);
    if (region->m_escapedSize > Satori::MAX_ESCAPE_SIZE)
    {
        // the owner thread clears the marks and updates the history on its next allocation slow path.
        // NB: no TLS here, see OnEscapeTrackingEnded.
        region->StopEscapeTrackingFromBarrier();
    }
}

ThreadLocalCollectionOutcome SatoriRegion::ThreadLocalCollect(size_t allocBytes, bool atTlgcLimit,
    ThreadLocalCollectionData* data)
{
    if (data != nullptr)
    {
        data->collectionIndex = 0;
        data->allocationProgress = allocBytes - m_allocBytesAtCollect;
        data->usableBefore = data->usableAfter = UsableCapacity();
        data->occupancyBefore = data->occupancyAfter = m_occupancy;
        data->escapedBytesBefore = data->escapedBytesAfter = m_escapedSize;
        data->durationNs = 0;
    }
    if (m_escapedSize > Satori::MAX_ESCAPE_SIZE)
    {
        return ThreadLocalCollectionOutcome::EscapedLimit;
    }

    size_t minProgress = atTlgcLimit ? 2 * SatoriUtil::MinZeroInitSize() : Satori::REGION_SIZE_GRANULARITY / 4;
    if (allocBytes - m_allocBytesAtCollect < minProgress)
    {
        // this is too soon. last collection did not buy us as much as we wanted
        // either due to fragmentation or unfortunate allocation pattern in this thread.
        // we will not collect this region, lest it keeps coming back.
        return ThreadLocalCollectionOutcome::InsufficientProgress;
    }

    m_allocBytesAtCollect = allocBytes;
    t_trackingHistory.attempted = true;

    size_t count = Recycler()->IncrementGen0Count();
    int64_t eventStartTicks = data != nullptr ? minipal_hires_ticks() : 0;
    size_t occupancyBefore = m_occupancy;

    // NB: not initializing the entries, only the count.
    ThreadLocalRootCache rootCache;
    rootCache.count = 0;

    // Filled in by planning, used by compaction. Like for the root cache, only the count is initialized.
    ThreadLocalStayRuns stayRuns;
    stayRuns.count = 0;

    // Storage for m_localBitmap, only the part that can have objects is initialized, see ThreadLocalMark.
    size_t localBitmap[BITMAP_LENGTH];
    _ASSERTE(m_localBitmap == nullptr);

    bool shouldCollect = ThreadLocalMark(&rootCache, localBitmap);
    if (shouldCollect)
    {
        // marking counted the survivors in m_objCount, planning will replace that with all that is live.
        uint32_t movableCount = (uint32_t)m_objCount;

        size_t denseEnd = ThreadLocalPlan(&stayRuns);
        ThreadLocalUpdatePointers(&rootCache);
        ThreadLocalCompact(denseEnd, &stayRuns);
        _ASSERTE(m_occupancy <= occupancyBefore);

        // Every next collection will carry the escaped objects (they are walked) and these (they are also moved).
        m_movableCountAtCollect = movableCount;

        // Within an accounting period, compacting is the only thing that returns reclaimed usable space,
        // so this is the one place to notice that thread-local GC paid off. (see IsTlgcProductive)
        // Once noted, it stays noted, however the tracking of this region ends.
        if (IsTlgcProductive(allocBytes))
        {
            t_trackingHistory.collected = true;
        }

        if (data != nullptr)
        {
            data->usableAfter = UsableCapacity();
        }
    }

    // the local bitmap goes away with this frame
    m_localBitmap = nullptr;

    // schedule pending finalizables if we have them
    // must be after compaction, since pend may escape objects.
    if (HasPendingFinalizables())
    {
        // We do not interrupt "checkFinalizables" if surv set is too large,
        // thus if we have unreachables, we have all of them and can pend them.
        ThreadLocalPendFinalizables();
    }

    if (data != nullptr)
    {
        data->durationNs = (double)(minipal_hires_ticks() - eventStartTicks) * 1e9 / (double)minipal_hires_tick_frequency();
        data->collectionIndex = (uint32_t)count;
        data->occupancyAfter = m_occupancy;
        data->escapedBytesAfter = m_escapedSize;
    }

    return shouldCollect ? ThreadLocalCollectionOutcome::Completed : ThreadLocalCollectionOutcome::SurvivalAbort;
}

void SatoriRegion::ReportThreadLocalCollection(const ThreadLocalCollectionData& data, size_t requestedBytes,
    ThreadLocalCollectionTrigger trigger, ThreadLocalCollectionOutcome outcome, ThreadLocalCollectionRetry retry)
{
    FIRE_EVENT(GCThreadLocalCollection, data.collectionIndex,
        (uint32_t)outcome, (uint32_t)trigger, (uint32_t)retry,
        t_trackingHistory.collected, (uint64_t)Start(), (uint64_t)requestedBytes,
        data.allocationProgress, data.usableBefore, data.usableAfter,
        data.occupancyBefore, data.occupancyAfter, data.escapedBytesBefore, data.escapedBytesAfter, data.durationNs);
}

// Transitively marks thread-local objects reachable from the mark stack.
// Stops early once maxSurv bytes, maxCount objects or maxPointerBytes of objects with pointers are found alive.
//
// Newly discovered objects go through a prefetch queue before their size and type are read,
// so marking does not stall on every discovered object. See SatoriPrefetchQueue.
void SatoriRegion::ThreadLocalPropagateMarks(size_t maxSurv, size_t maxCount, size_t maxPointerBytes, size_t& pointerBytes)
{
    ThreadLocalPrefetchQueue queue;
    while (m_occupancy < maxSurv && (size_t)m_objCount < maxCount && pointerBytes < maxPointerBytes)
    {
        SatoriObject* o = PopFromMarkStack();
        if (o == nullptr)
        {
            // the mark stack is empty, take the oldest queued object.
            SatoriObject* queued = queue.Pop();
            if (queued == nullptr)
            {
                break;
            }

            size_t size = AddSurvivorLocal(queued);
            if (PushToMarkStackIfHasPointers(queued))
            {
                pointerBytes += size;
            }

            continue;
        }

        _ASSERTE(IsMarked(o));
        _ASSERTE(!IsEscaped(o));
        _ASSERTE(!o->IsFree());
        o->ForEachObjectRef(
            [&](SatoriObject** ref)
            {
                SatoriObject* child = *ref;
                if (child->SameRegion(this) && !IsMarked(child))
                {
                    SetMarked(child);
                    if (SatoriObject* oldest = queue.Push(child))
                    {
                        size_t size = AddSurvivorLocal(oldest);
                        if (PushToMarkStackIfHasPointers(oldest))
                        {
                            pointerBytes += size;
                        }
                    }
                }
            },
            /* includeCollectibleAllocator */ true
        );
    }

    // NB: if we stopped because too much is alive, some marked objects may remain queued.
    //     that is ok - they are marked, but not linked into the mark stack.
}

bool SatoriRegion::ThreadLocalMark(ThreadLocalRootCache* rootCache, size_t* localStorage)
{
    Verify();

    bool checkFinalizables = m_finalizableTrackers != nullptr;

    // since this region is thread-local, we have only two kinds of live roots:
    //- those that are reachable from the current stack and
    //- those that are reachable from outside of the region (escaped)

    // escaped objects are already marked, see SetEscaped.
#ifdef _DEBUG
    // Planning clears the index for junk-filling, so check the bounded-clearing invariant before that.
    size_t lastIndex = LocationToIndex(min(m_maxParseableEnd, Start() + Satori::REGION_SIZE_GRANULARITY));
    for (size_t i = lastIndex + 1; i < Satori::INDEX_LENGTH + 2; i++)
    {
        _ASSERTE(m_index[i] == 0);
    }

    // nothing else should be marked yet.
    size_t escaped = 0;
    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    for (SatoriObject* o = FirstObject(); o->Start() < objLimit; o = o->Next())
    {
        _ASSERTE(IsMarked(o) == IsEscaped(o));
        // Pinned allocations are not made in the regions that are escape tracked, but a region that has them can be reused
        // as such, and then all objects that it has are escaped. (see EscapeAll)
        // Planning relies on this when it considers an object that is not escaped or pinned by the stack to be movable.
        _ASSERTE(o->IsFree() || IsEscaped(o) || !o->IsUnmovable());
        if (IsEscaped(o))
        {
            o->Validate();
            // all words of an escaped object are marked
            _ASSERTE(IsAllMarked(o->Start(), o->Size()));
            escaped += o->Size();
        }
    }

    _ASSERTE(escaped == this->m_escapedSize);
#endif

    // We expect high mortality rate of Gen0 objects.
    // The cost of a collection is mostly proportional to what is live - the escaped objects and the survivors,
    // and the benefit is the free space it leaves. If too much is live, the collection is not worth it and
    // the region is better left to the global GC.
    // Escaped objects are live (and already marked), thus they count against the limit.
    // (requiring 60% or less to be free accepted collections that made single-threaded allocation-heavy
    //  code much slower, 80% made many collections abort after marking)
    const size_t usableSize = Satori::REGION_SIZE_GRANULARITY - offsetof(SatoriRegion, m_firstObject);
    const size_t liveLimit = usableSize - Satori::REGION_SIZE_GRANULARITY / 100 * Satori::TLGC_MIN_FREE_PERCENT;
    const size_t maxSurv = liveLimit > (size_t)m_escapedSize ? liveLimit - (size_t)m_escapedSize : 0;

    // A collection also costs per live object, whatever its size, and per pointer in the survivors.
    // If the live objects are too many (see TLGC_MIN_WINDOW_PER_OBJECT) or the survivors have too much of pointers
    // (see TLGC_MAX_POINTER_BYTES), the collection is not worth it.
    // The escaped objects are known from the last collection, the survivors are counted while marking.
    const size_t maxLiveCount = usableSize / Satori::TLGC_MIN_WINDOW_PER_OBJECT;
    const size_t escapedCount = m_objCount > (int32_t)m_movableCountAtCollect ? m_objCount - m_movableCountAtCollect : 0;
    const size_t maxCount = maxLiveCount > escapedCount ? maxLiveCount - escapedCount : 0;
    const size_t maxPointerBytes = Satori::TLGC_MAX_POINTER_BYTES;
    if (maxCount == 0)
    {
        return false;
    }

    // Temporarily use m_occupancy and m_objCount to estimate surviving size and count.
    // If we proceed with collection, they will be recomputed anyways.
    size_t uncollectedOccupancy = m_occupancy;
    int32_t uncollectedObjCount = m_objCount;
    m_occupancy = 0;
    m_objCount = 0;

    // Objects have bits in the local bitmap only when they are marked here, thus it must be clean.
    // Only the part of the map that can have objects needs cleaning.
    size_t bitmapLimit = ParseableBitmapLimit();
    _ASSERTE(bitmapLimit >= BITMAP_START);
    memset(&localStorage[BITMAP_START], 0, (bitmapLimit - BITMAP_START) * sizeof(size_t));
    m_localBitmap = localStorage;

    // mark roots for the current stack
    ThreadLocalScanContext sc;
    sc.promotion = TRUE;
    sc._unused1 = this;
    sc.rootCache = rootCache;
    sc.stackSlots = 0;
    sc.pointerBytes = 0;

    if (SatoriUtil::IsConservativeMode())
        GCToEEInterface::GcScanCurrentStackRoots((promote_func*)MarkFn<true>, &sc);
    else
        GCToEEInterface::GcScanCurrentStackRoots((promote_func*)MarkFn<false>, &sc);

    m_lastStackSlots = sc.stackSlots;

    // now recursively mark all the objects reachable from the stack roots.
 propagateMarks:
    ThreadLocalPropagateMarks(maxSurv, maxCount, maxPointerBytes, sc.pointerBytes);

    if (m_occupancy >= maxSurv || (size_t)m_objCount >= maxCount || sc.pointerBytes >= maxPointerBytes)
    {
        // surviving set is too large.
        while (PopFromMarkStack()){};
        m_occupancy = uncollectedOccupancy;
        m_objCount = uncollectedObjCount;
        return false;
    }

    if (checkFinalizables)
    {
        // unreachable finalizables:
        // - if finalized eagerly or suppressed -> drop from the list, this is garbage now.
        // else
        // - mark ref as finalizer pending to be queued after compaction.
        // - mark obj as reachable
        // - push to mark stack
        // - trace through reachable again to mark children that are now F-reachable
        ForEachFinalizableThreadLocal(
            [this, &sc](SatoriObject* finalizable)
            {
                _ASSERTE(((size_t)finalizable & Satori::FINALIZATION_PENDING) == 0);
                if (!IsMarked(finalizable))
                {
                    // NOTE: if finalization is suppressed or runs eagerly, we do not need to track any longer.
                    //       The object was never scheduled (or it'd be escaped) and now unreachable so noone can re-register it.
                    if (finalizable->IsFinalizationSuppressed() ||
                        GCToEEInterface::EagerFinalized(finalizable))
                    {
                        // stop tracking
                        return (SatoriObject*)nullptr;
                    }
                    else
                    {
                        // keep alive
                        SetMarked(finalizable);
                        size_t size = AddSurvivorLocal(finalizable);
                        if (PushToMarkStackIfHasPointers(finalizable))
                        {
                            sc.pointerBytes += size;
                        }

                        (size_t&)finalizable |= Satori::FINALIZATION_PENDING_ANY;
                        HasPendingFinalizables() = true;
                    }
                }

                return finalizable;
            }
        );

        checkFinalizables = false;
        goto propagateMarks;
    }

#ifdef _DEBUG
    VerifyLocalBitmap();
#endif
    Verify(/*allowMarked*/ true);
    return true;
}

#ifdef _DEBUG
// Checks that the local bitmap has the last word of every object that is marked and not escaped,
// the first word of some of those (the pinned ones) and nothing else.
void SatoriRegion::VerifyLocalBitmap()
{
    size_t objLimit = min(m_maxParseableEnd, Start() + Satori::REGION_SIZE_GRANULARITY);
    for (SatoriObject* o = FirstObject(); o->Start() < objLimit; o = o->Next())
    {
        size_t start = o->Start();
        size_t size = o->Size();
        bool tracked = IsMarked(o) && !IsEscaped(o);
        for (size_t word = start; word < start + size; word += sizeof(size_t))
        {
            size_t bitmapIndex = (word >> 9) & (SatoriRegion::BITMAP_LENGTH - 1);
            bool set = m_localBitmap[bitmapIndex] & ((size_t)1 << ((word >> 3) & 63));
            if (word == start)
            {
                // the start is only for pinned objects
                _ASSERTE(!set || tracked);
            }
            else if (word == start + size - sizeof(size_t))
            {
                _ASSERTE(set == tracked);
            }
            else
            {
                _ASSERTE(!set);
            }
        }
    }
}
#endif

size_t SatoriRegion::ThreadLocalPlan(ThreadLocalStayRuns* stayRuns)
{
    // object can be in 3 states here:
    //  - Free:
    //      not marked (incl. free objects, which are never marked)
    //
    //  - Unmovable:
    //      escaped or pinned
    //
    //  - Movable
    //      marked, but not escaped or pinned
    //
    // we will slide all movable objects towards the region start - as long as they fit between unmovables
    //

    // planning will coalesce free objects.
    // that does not invalidate the index, but it will if we fill free objects with junk.
#ifdef JUNK_FILL_FREE_SPACE
    ClearIndex();
#endif

    // what we want to move
    SatoriObject* moveable;
    size_t moveableSize = 0;

    // space to move to
    size_t dstStart;
    size_t dstEnd = 0;

    // stats
    // (escaped objects that follow each other count as one, the count is used for heuristics)
    size_t occupancy = 0;
    int32_t objCount = 0;

    // moveable: starts at first movable and reachable, as long as there is any free space to slide in
    size_t lastMarkedEnd = FirstObject()->Start();
    // Where to look for the next marked object - there are no marks between lastMarkedEnd and there.
    // Finding where the objects end often finds the next marked object as well, then the search for it does not go
    // through the same part of the bitmap again. (see SkipEscapedThreadLocal) It can be End().
    size_t searchFrom;
    moveable = SkipUnmarkedThreadLocal(FirstObject());
    bool sawFree = false;

    // The objects that follow each other from the start of the region stay where they are,
    // there is no free space to slide into. Skip them without looking at the objects.
    size_t denseEnd = lastMarkedEnd;
    if (moveable->Start() == lastMarkedEnd)
    {
        denseEnd = SkipDenseThreadLocal(lastMarkedEnd, &objCount, &searchFrom);
        occupancy = denseEnd - lastMarkedEnd;

#ifdef _DEBUG
        {
            // the same by walking the objects
            // (escaped objects that follow each other count as one, see SkipDenseThreadLocal)
            size_t walkEnd = lastMarkedEnd;
            int32_t walkCount = 0;
            bool previousEscaped = false;
            while (walkEnd < m_maxParseableEnd && IsMarked((SatoriObject*)walkEnd))
            {
                bool escaped = IsEscaped((SatoriObject*)walkEnd);
                if (!escaped || !previousEscaped)
                {
                    walkCount++;
                }

                previousEscaped = escaped;
                walkEnd += ((SatoriObject*)walkEnd)->Size();
            }

            _ASSERTE(walkEnd == denseEnd);
            _ASSERTE(walkCount == objCount);
        }
#endif

        lastMarkedEnd = denseEnd;
        moveable = searchFrom < End() ? SkipUnmarkedThreadLocal((SatoriObject*)searchFrom) : (SatoriObject*)End();
    }

    while (true)
    {
        size_t skipped = moveable->Start() - lastMarkedEnd;
        if (skipped)
        {
            if (!sawFree)
            {
                // new gap from here
                dstEnd = lastMarkedEnd;
            }

            sawFree = true;
            SatoriObject::FormatAsFree(lastMarkedEnd, skipped);
        }

        if (moveable->Start() >= End())
        {
            // nothing left to move
            _ASSERTE(moveable->Start() == End());
            goto Exit;
        }

        moveableSize = MarkedSizeThreadLocal(moveable, &searchFrom);
        objCount++;
        occupancy += moveableSize;

        if (sawFree && !IsEscapedOrPinned(moveable))
        {
            // reachable and moveable and saw free space. we can move this one.
            break;
        }

        lastMarkedEnd = moveable->Start() + moveableSize;
        moveable = searchFrom < End() ? SkipUnmarkedThreadLocal((SatoriObject*)searchFrom) : (SatoriObject*)End();
    }

    while (true)
    {
        // dst start: skip unmovables
        dstStart = dstEnd;
        // where to look for the next unmovable, there are no marks between dstStart and there.
        size_t dstSearchFrom = dstStart;
        while (dstStart < End())
        {
            SatoriObject* unmovable = (SatoriObject*)dstStart;
            if (IsEscaped(unmovable))
            {
                dstStart = SkipEscapedThreadLocal(dstStart, &dstSearchFrom);
            }
            else if (IsPinnedLocal(unmovable))
            {
                dstStart += SizeLocal(unmovable);
                dstSearchFrom = dstStart;
            }
            else
            {
                break;
            }
        }

        if (dstStart >= End())
        {
            // no more space could be found
            goto Exit;
        }

        // dst end: skip until next unmovable
        dstEnd = dstSearchFrom < End() ?
            FindUnmovableThreadLocal(dstSearchFrom, End(), /* includePinned */ true) :
            End();

#ifdef _DEBUG
        {
            // the same by walking the objects
            size_t walkEnd = dstStart;
            while (walkEnd < End() && !IsEscapedOrPinned((SatoriObject*)walkEnd))
            {
                SatoriObject* next = ((SatoriObject*)walkEnd)->Next();
                walkEnd = next->Start() < End() ? SkipUnmarkedThreadLocal(next)->Start() : End();
            }

            _ASSERTE(walkEnd == dstEnd);
        }
#endif

        // plan relocs for movables as long as there is space
        while (dstEnd - dstStart >= moveableSize + Satori::MIN_FREE_SIZE ||
            dstEnd - dstStart == moveableSize)
        {
            _ASSERTE(moveable->Start() >= dstStart);
            size_t plannedEnd;
            if (moveable->Start() == dstStart)
            {
                // This one stays where it is, and so do the survivors that follow it without free space between them.
                // They are skipped at once, like the ones at the start of the region. This is what happens, for example,
                // when the gap before an unmovable object is too small for the movable object that follows that object.
                size_t runStart = moveable->Start();

                // the first object is counted already, the run counts it again
                objCount--;
                occupancy -= moveableSize;
#ifdef _DEBUG
                int32_t countBefore = objCount;
#endif
                plannedEnd = SkipDenseThreadLocal(runStart, &objCount, &searchFrom);
                occupancy += plannedEnd - runStart;
                _ASSERTE(plannedEnd > runStart && plannedEnd <= m_maxParseableEnd);

#ifdef _DEBUG
                {
                    // the same by walking the objects, and none of them has a relocation
                    // (escaped objects that follow each other count as one, see SkipDenseThreadLocal)
                    size_t walkEnd = runStart;
                    int32_t walkCount = 0;
                    bool previousEscaped = false;
                    while (walkEnd < m_maxParseableEnd && IsMarked((SatoriObject*)walkEnd))
                    {
                        SatoriObject* o = (SatoriObject*)walkEnd;
                        bool escaped = IsEscaped(o);
                        if (!escaped || !previousEscaped)
                        {
                            walkCount++;
                        }

                        previousEscaped = escaped;
                        _ASSERTE(o->GetLocalReloc() == 0);
                        walkEnd += o->Size();
                    }

                    _ASSERTE(walkEnd == plannedEnd);
                    _ASSERTE(walkCount == objCount - countBefore);
                }
#endif

                stayRuns->Add(runStart, plannedEnd, searchFrom);

                // The run can go through unmovable objects, thus it can end after dstEnd.
                // Then the next destination is searched from the end of the run.
                dstStart = plannedEnd;
                dstEnd = max(dstEnd, plannedEnd);
            }
            else
            {
                moveable->SetLocalReloc((int32_t)(moveable->Start() - dstStart));
                plannedEnd = moveable->Start() + moveableSize;
                // the object is not escaped, nothing is known about what follows it.
                searchFrom = plannedEnd;
                dstStart += moveableSize;
            }

            // moveable: skip unmarked or pinned
            lastMarkedEnd = plannedEnd;
            while (true)
            {
                moveable = searchFrom < End() ?
                    SkipUnmarkedThreadLocal((SatoriObject*)searchFrom) :
                    (SatoriObject*)End();

                size_t skipped = moveable->Start() - lastMarkedEnd;
                if (skipped)
                {
                    SatoriObject::FormatAsFree(lastMarkedEnd, skipped);
                }

                if (moveable->Start() >= End())
                {
                    // nothing left to move
                    _ASSERTE(moveable->Start() == End());
                    goto Exit;
                }

                moveableSize = MarkedSizeThreadLocal(moveable, &searchFrom);
                objCount++;
                occupancy += moveableSize;

                if (!IsEscapedOrPinned(moveable))
                {
                    // reachable and moveable. we can move this.
                    break;
                }

                lastMarkedEnd = moveable->Start() + moveableSize;
            }
        }

        // here we have something to move, but it does not fit in the current gap.
        // we need to find another gap
        // Note: gap will not cross ahead of the current moveable, because moveables are valid gaps.
        //       the gap may start at the current movable, then it stays where it is with the survivors that follow it.
    }

Exit:
    SetOccupancy(occupancy, objCount);
    return denseEnd;
}

template <bool isConservative>
void SatoriRegion::UpdateFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    SatoriRegion* region = (SatoriRegion*)sc->_unused1;
    size_t location = (size_t)*ppObject;

    // ignore objects otside of the current region.
    // this also rejects nulls and byrefs pointing to stack.
    if (location < (size_t)region->FirstObject() || location >= region->End())
    {
        return;
    }

    SatoriObject* o = (SatoriObject*)location;
    if (flags & GC_CALL_INTERIOR)
    {
        o = region->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }

    size_t reloc = o->GetLocalReloc();
    if (reloc)
    {
        *ppObject = (Object*)(((size_t)*ppObject) - reloc);
        _ASSERTE(((SatoriObject*)(*ppObject))->SameRegion(region));
    }
};

#ifdef _DEBUG
struct ThreadLocalRootCacheVerifyContext : ScanContext
{
    ThreadLocalRootCache* rootCache;
    bool failed;
    bool found[ThreadLocalRootCache::CAPACITY];
};

// Checks that a relocation walk reports exactly the slots recorded while marking.
template <bool isConservative>
static void VerifyLocalRootCacheFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    ThreadLocalRootCacheVerifyContext* ctx = (ThreadLocalRootCacheVerifyContext*)sc;
    SatoriRegion* region = (SatoriRegion*)sc->_unused1;
    size_t location = (size_t)*ppObject;

    // same filtering as in UpdateFn
    if (location < (size_t)region->FirstObject() || location >= region->End())
    {
        return;
    }

    SatoriObject* o = (SatoriObject*)location;
    if (flags & GC_CALL_INTERIOR)
    {
        o = region->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }

    if (flags & GC_CALL_PINNED)
    {
        return;
    }

    ThreadLocalRootCache* rootCache = ctx->rootCache;
    for (int i = 0; i < rootCache->count; i++)
    {
        if (rootCache->slots[i] == ppObject)
        {
            if (rootCache->objects[i] != o || ctx->found[i])
            {
                ctx->failed = true;
            }

            ctx->found[i] = true;
            return;
        }
    }

    ctx->failed = true;
}

static bool VerifyLocalRootCache(SatoriRegion* region, ThreadLocalRootCache* rootCache)
{
    ThreadLocalRootCacheVerifyContext ctx;
    ctx.promotion = FALSE;
    ctx._unused1 = region;
    ctx.rootCache = rootCache;
    ctx.failed = false;
    memset(ctx.found, 0, sizeof(ctx.found));

    if (SatoriUtil::IsConservativeMode())
        GCToEEInterface::GcScanCurrentStackRoots((promote_func*)VerifyLocalRootCacheFn<true>, &ctx);
    else
        GCToEEInterface::GcScanCurrentStackRoots((promote_func*)VerifyLocalRootCacheFn<false>, &ctx);

    for (int i = 0; i < rootCache->count; i++)
    {
        if (!ctx.found[i])
        {
            ctx.failed = true;
        }
    }

    return !ctx.failed;
}
#endif // _DEBUG

// The index of the first word in [index, limit) that is not 0, or "limit" if there is none. "word" reads a word.
// Checks 4 words at a time, and does not read at or after "limit" - the local bitmap is not cleared there.
template <typename F>
static inline size_t SkipZeroWords(size_t index, size_t limit, F word)
{
    while (index + 4 <= limit && (word(index) | word(index + 1) | word(index + 2) | word(index + 3)) == 0)
    {
        index += 4;
    }

    while (index < limit && word(index) == 0)
    {
        index++;
    }

    return index;
}

void SatoriRegion::ThreadLocalUpdatePointers(ThreadLocalRootCache* rootCache)
{
    // update stack roots
    bool useCache = rootCache->IsUsable();

#ifdef _DEBUG
    if (useCache && !VerifyLocalRootCache(this, rootCache))
    {
        _ASSERTE(!"thread-local root cache does not match the relocation walk");
        useCache = false;
    }
#endif

    if (useCache)
    {
        for (int i = 0; i < rootCache->count; i++)
        {
            size_t reloc = rootCache->objects[i]->GetLocalReloc();
            if (reloc)
            {
                PTR_PTR_Object ppObject = rootCache->slots[i];
                *ppObject = (Object*)(((size_t)*ppObject) - reloc);
                _ASSERTE(((SatoriObject*)(*ppObject))->SameRegion(this));
            }
        }
    }
    else
    {
        // too many roots to record, walk the stack again.
        ScanContext sc;
        sc.promotion = FALSE;
        sc._unused1 = this;

        if (SatoriUtil::IsConservativeMode())
            GCToEEInterface::GcScanCurrentStackRoots((promote_func*)UpdateFn<true>, &sc);
        else
            GCToEEInterface::GcScanCurrentStackRoots((promote_func*)UpdateFn<false>, &sc);
    }

    // go through all live objects and update pointers if targets are planned for relocation.
    size_t* bitmap = m_bitmap;
    size_t bitmapLimit = ParseableBitmapLimit();
    size_t bitmapIndex = BITMAP_START;
    int markBitOffset = 0;
    while (bitmapIndex < bitmapLimit)
    {
        DWORD step;
        if (BitScanForward64(&step, bitmap[bitmapIndex] >> markBitOffset))
        {
            // got reachable object
            markBitOffset += step;

            int escapedOffset = markBitOffset + 1;
            bool escaped = bitmap[bitmapIndex + (escapedOffset >> 6)] & ((size_t)1 << (escapedOffset & 63));
            SatoriObject* o = ObjectForMarkBit(bitmapIndex, markBitOffset);
            if (escaped)
            {
                _ASSERTE(o->GetLocalReloc() == 0);

                // skip the escaped objects, they have marks inside.
                // That finds the next marked object as well, so continue from it and do not go through the free space
                // after the escaped objects again.
                size_t nextMarked;
                SkipEscapedThreadLocal(o->Start(), &nextMarked);
                if (nextMarked >= End())
                {
                    break;
                }

                markBitOffset = ((SatoriObject*)nextMarked)->GetMarkBitAndWord(&bitmapIndex);
            }
            else
            {
                o->ForEachObjectRef(
                    [this](SatoriObject** ppObject)
                    {
                        SatoriObject* child = *ppObject;
                        // ignore objects otside of the current region, we are not relocating those.
                        // (this also rejects nulls)
                        if (child->SameRegion(this))
                        {
                            size_t reloc = child->GetLocalReloc();
                            if (reloc)
                            {
                                *ppObject = (SatoriObject*)((size_t)*ppObject - reloc);
                                _ASSERTE((*ppObject)->SameRegion(this));
                            }
                        }
                    },
                    SizeLocal(o)
                );

                // there are no other bits in the object, the next mark is after this one.
                markBitOffset = ((SatoriObject*)(o->Start() + sizeof(size_t)))->GetMarkBitAndWord(&bitmapIndex);
            }
        }
        else
        {
            // skip empty mark words
            markBitOffset = 0;
            bitmapIndex = SkipZeroWords(bitmapIndex + 1, bitmapLimit, [bitmap](size_t i) { return bitmap[i]; });
        }
    }

    // update finalizables if we have them
    if (m_finalizableTrackers)
    {
        ForEachFinalizableThreadLocal(
            [&](SatoriObject* finalizable)
            {
                // save the pending bit, will reapply back later
                size_t finalizePending = (size_t)finalizable & Satori::FINALIZATION_PENDING_ANY;
                (size_t&)finalizable &= ~Satori::FINALIZATION_PENDING_ANY;

                size_t reloc = finalizable->GetLocalReloc();
                if (reloc)
                {
                    finalizable = (SatoriObject*)((size_t)finalizable - reloc);
                    _ASSERTE(finalizable->SameRegion(this));
                }

                (size_t&)finalizable |= finalizePending;
                return finalizable;
            }
        );
    }
}

void SatoriRegion::ThreadLocalCompact(size_t denseEnd, ThreadLocalStayRuns* stayRuns)
{
    SatoriObject* s1;
    SatoriObject* s2 = FirstObject();
    SatoriObject* d1 = FirstObject();
    SatoriObject* d2 = FirstObject();

    // where s1 and d1 are in the list of the runs of survivors that stay
    int s1Run = 0;
    int d1Run = 0;

    size_t foundFree = 0;
    size_t oldMaxParseableEnd = m_maxParseableEnd;
    bool skipSmallFragments = (End() - oldMaxParseableEnd) >= Satori::REGION_SIZE_GRANULARITY / 4;
    size_t largeFreeInPrefix = 0;

    // we will be building new free lists
    ClearFreeLists();

    size_t lastSurvivorEnd = FirstObject()->Start();
    size_t firstIndexToClear = 0;

    // The objects that follow each other from the start of the region did not move and nothing changed around them,
    // (see planning) thus they only need to be unmarked, and their indices are still good.
    if (denseEnd > lastSurvivorEnd)
    {
        // when they end with escaped objects, that finds the next marked object as well. The walks below continue
        // from there and do not go through the free space after the escaped objects again.
        size_t searchFrom;
        ClearMarksOfDenseThreadLocal(lastSurvivorEnd, denseEnd, &searchFrom);
        lastSurvivorEnd = denseEnd;
        firstIndexToClear = LocationToIndex(denseEnd) + 1;
        d1 = (SatoriObject*)denseEnd;
        s2 = d2 = (SatoriObject*)searchFrom;
    }

    // compacting may invalidate indices, since objects move around.
    size_t lastIndex = LocationToIndex(min(m_maxParseableEnd, Start() + Satori::REGION_SIZE_GRANULARITY));
    if (firstIndexToClear <= lastIndex)
    {
        memset((void*)&m_index[firstIndexToClear], 0, (lastIndex + 1 - firstIndexToClear) * sizeof(int));
    }

    // when d1 reaches the end everything is copied or swept
    while (d1->Start() < End())
    {
        // find next relocatable object
        int32_t reloc = 0;
        // "Next" is ok here because we coalesce unmarked objs when planning.
        for (s1 = s2; s1->Start() < End();)
        {
            if (IsEscaped(s1))
            {
                // escaped objects do not move, skip those that follow each other at once.
                // That finds the next marked object as well, so go straight to it and do not go through the free space
                // after the escaped objects again.
                size_t nextMarked;
                SkipEscapedThreadLocal(s1->Start(), &nextMarked);
                s1 = (SatoriObject*)nextMarked;
                continue;
            }

            if (!IsMarked(s1))
            {
                // free space, the next survivor is in the bitmap
                s1 = SkipUnmarkedThreadLocal(s1);
                continue;
            }

            reloc = s1->GetLocalReloc();
            _ASSERTE(reloc >= 0);
            if (reloc != 0)
            {
                break;
            }

            // a run of objects that stay is skipped at once, and so is the free space after it, if planning knows
            // where the next marked object is.
            size_t runNext;
            size_t runEnd = stayRuns->EndOfRunAt(&s1Run, s1->Start(), &runNext);
            if (runEnd)
            {
                // nothing at or after s1 has been moved or unmarked yet, the marks after the run are as planning saw them
                _ASSERTE(runNext == runEnd ||
                    runNext == (runEnd < End() ? SkipUnmarkedThreadLocal((SatoriObject*)runEnd)->Start() : End()));
                s1 = (SatoriObject*)runNext;
                continue;
            }

            s1 = s1->Next();
        }

        // sweep all objects up to the relocation target
        size_t relocTarget = s1->Start() - reloc;
        while (d1->Start() < relocTarget)
        {
            _ASSERTE(d1->Start() <= d2->Start());
            // NB: d2 is already at the end when nothing is marked after the escaped objects that were just skipped,
            //     on their own or at the end of a run.
            if (d2->Start() < End())
            {
                d2 = SkipUnmarkedThreadLocal(d2);
            }

            if (d2->Start() > relocTarget)
            {
                d2 = (SatoriObject*)relocTarget;
            }

            if (d1 != d2)
            {
                size_t freeSpace = d2->Start() - d1->Start();
                SatoriObject* freeObj = SatoriObject::FormatAsFree(d1->Start(), freeSpace);
                if (d2->Start() < End())
                {
                    SetIndicesForObject(freeObj, d2->Start());
                    if (freeSpace >= SatoriUtil::MinZeroInitSize() + Satori::MIN_FREE_SIZE)
                    {
                        largeFreeInPrefix += freeSpace;
                        AddFreeSpace(freeObj, freeSpace);
                    }
                    else if (!skipSmallFragments)
                    {
                        AddFreeSpace(freeObj, freeSpace);
                    }
                }
                else
                {
                    AddFreeSpace(freeObj, freeSpace);
                }
                foundFree += freeSpace;

                d1 = d2;
                if (d1->Start() == relocTarget)
                {
                    break;
                }
            }

            // this object will stay around
            SatoriObject* next;
            // where to look for the next marked object, there are none between "next" and there.
            SatoriObject* nextSearch;
            if (IsEscaped(d1))
            {
                // escaped objects stay marked. Skip those that follow each other at once.
                // NB: not setting indices for them, they are unchanged, FindObject will fill in what it needs.
                // NB: that finds the next marked object as well, so that the free space after the escaped objects
                //     is not gone through again.
                size_t nextMarked;
                next = (SatoriObject*)SkipEscapedThreadLocal(d1->Start(), &nextMarked);
                nextSearch = (SatoriObject*)nextMarked;
            }
            else
            {
                size_t runNext;
                size_t runEnd = stayRuns->EndOfRunAt(&d1Run, d1->Start(), &runNext);
                if (runEnd)
                {
                    // a run of objects that stay. Unmark them at once, the escaped objects in the run keep their marks.
                    // NB: not setting indices for them. They are cleared, FindObject will fill in what it needs.
                    // NB: when the run ends with escaped objects, that finds the next marked object as well.
                    size_t searchFrom;
                    ClearMarksOfDenseThreadLocal(d1->Start(), runEnd, &searchFrom);
                    // the s1 walk has used what planning found, it must be the same
                    _ASSERTE(searchFrom == runNext);
                    next = (SatoriObject*)runEnd;
                    nextSearch = (SatoriObject*)searchFrom;
                }
                else
                {
                    // clear Mark, reloc should be 0
                    _ASSERTE(d1->GetLocalReloc() == 0);
                    ClearMarked(d1);

                    next = d1->Next();
                    // opportunistically mark the index if d1 is indexable
                    SetIndicesForObject(d1, next->Start());
                    nextSearch = next;
                }
            }

            lastSurvivorEnd = next->Start();
            d1 = next;
            d2 = nextSearch;
        }

        // find the end of the run of relocatable objects with the same reloc distance (we can copy all at once)
        s2 = s1;
        while (s2->Start() < End())
        {
            if (reloc != s2->GetLocalReloc())
            {
                break;
            }

            // clear mark and reloc. (escape should not be set, since we are relocating)
            // pre-relocation copy of object need to clear the mark, so that the object could be swept if not overwritten.
            // the relocated copy is not swept so clearing is also correct.
            size_t size = s2->Size();
            s2->ClearMarkCompactStateForRelocation(size);
            SatoriObject* next = (SatoriObject*)(s2->Start() + size);
            // opportunistically mark the index if s2 is indexable
            SetIndicesForObject((SatoriObject*)(s2->Start() - reloc), next->Start() - reloc);
            s2 = next;
        }

        // move d2 to the first object after the future end of the relocated run
        // [d1, d2) will be the gap that the run is targeting, but it may not fill the whole gap.
        // for our purposes the extra space is as good as a free object, we will move d1 to that
        size_t relocTargetEnd = s2->Start() - reloc;
        d1 = (SatoriObject*)relocTargetEnd;
        while (d2->Start() < relocTargetEnd)
        {
            d2 = d2->Next();
        }

        if (reloc)
        {
            lastSurvivorEnd = relocTargetEnd;
            // moving objects with syncblocks, thus the "- sizeof(size_t)" adjustment
            memmove(
                (void*)(relocTarget - sizeof(size_t)),
                (void*)(s1->Start() - sizeof(size_t)),
                s2->Start() - s1->Start());
        }
    }

    m_maxParseableEnd = lastSurvivorEnd;
    m_unusableInPrefix = (lastSurvivorEnd - FirstObject()->Start()) - largeFreeInPrefix;
    m_escapedSizeAtCollect = (uint32_t)m_escapedSize;

    Verify();
#ifdef _DEBUG
    VerifyIndexThreadLocal();
#endif

    _ASSERTE((Satori::REGION_SIZE_GRANULARITY - offsetof(SatoriRegion, m_firstObject) - foundFree) == m_occupancy);
}

#ifdef _DEBUG
// Checks that the index of a region that was just compacted does not have wrong entries. (see SetIndicesForObject)
// Entries may be missing, FindObject walks the objects then and fills them in, but an entry must be what the objects need.
void SatoriRegion::VerifyIndexThreadLocal()
{
    int expected[Satori::INDEX_LENGTH + 2] = {};
    for (SatoriObject* o = FirstObject(); o->Start() < m_maxParseableEnd; o = o->Next())
    {
        size_t start = o->Start();
        size_t end = start + o->Size();
        if ((start ^ end) >> Satori::INDEX_GRANULARITY_BITS)
        {
            for (size_t i = LocationToIndex(start) + 1; i <= LocationToIndex(end); i++)
            {
                expected[i] = (int)(start - Start());
            }
        }
    }

    size_t lastIndex = LocationToIndex(min(m_maxParseableEnd, Start() + Satori::REGION_SIZE_GRANULARITY));
    for (size_t i = 0; i <= lastIndex; i++)
    {
        _ASSERTE(m_index[i] == 0 || m_index[i] == expected[i]);
    }
}
#endif

NOINLINE void SatoriRegion::SetIndicesForObjectCore(size_t start, size_t end)
{
    size_t i = LocationToIndex(start) + 1;
    size_t lastIndex = LocationToIndex(end);
    int objOffset = (int)(start - Start());
    do
    {
        m_index[i++] = objOffset;
    } while (i <= lastIndex);
}

enum class FinalizationPendState
{
    PendRegular,
    HasCritical,
    PendCritical,
};

void SatoriRegion::ThreadLocalPendFinalizables()
{
    HasPendingFinalizables() = false;

    FinalizationPendState pendState = FinalizationPendState::PendRegular;
    bool missedRegularPend = false;
    SatoriFinalizationQueue* q = m_containingPage->Heap()->FinalizationQueue();

tryAgain:
    ForEachFinalizableThreadLocal(
        [&](SatoriObject* finalizable)
        {
            if ((size_t)finalizable & Satori::FINALIZATION_PENDING_ANY)
            {
                SatoriObject* o = (SatoriObject*)((size_t)finalizable & ~Satori::FINALIZATION_PENDING_ANY);
                if (pendState != FinalizationPendState::PendCritical && o->RawGetMethodTable()->HasCriticalFinalizer())
                {
                    // within the same finalization set CF must finalize after ordinary F objects
                    pendState = FinalizationPendState::HasCritical;
                    return finalizable;
                }

                // by enqueing we are making the object available to the finalization thread
                // we do not do this earlier when marking since we want give a chance
                // for the obj tree to be compacted.
                EscapeRecursively(o);

                // In a rare case when an F object could not pend, we cannot pend any CFs from the same finalization set
                // lest they may run earlier than F objects from the same set.
                // In such case we will just allow CFs to stay alive/escaped and finalization-tracked
                // until global GC sorts this out.
                if (missedRegularPend && o->RawGetMethodTable()->HasCriticalFinalizer())
                {
                    finalizable = o;
                }
                else if (q->TryScheduleForFinalization(o))
                {
                    // this tracker has served its purpose.
                    finalizable = nullptr;
                }
                else
                {
                    if (pendState != FinalizationPendState::PendCritical)
                    {
                        missedRegularPend = true;
                    }

                    finalizable = o;
                }
            }

            return finalizable;
        }
    );

    if (pendState == FinalizationPendState::HasCritical)
    {
        pendState = FinalizationPendState::PendCritical;
        goto tryAgain;
    }

    GCToEEInterface::EnableFinalization(true);
}

bool SatoriRegion::RegisterForFinalization(SatoriObject* finalizable)
{
    _ASSERTE(finalizable->SameRegion(this));
    _ASSERTE(this->m_hasFinalizables || this->IsAttachedToAllocatingOwner());

    LockFinalizableTrackers();

    if (!m_finalizableTrackers || !m_finalizableTrackers->TryPush(finalizable))
    {
        m_hasFinalizables = true;
        SatoriWorkChunk* WorkChunk = Allocator()->GetWorkChunk();
        if (!WorkChunk)
        {
            // OOM 
            UnlockFinalizableTrackers();
            return false;
        }

        WorkChunk->SetNext(m_finalizableTrackers);
        m_finalizableTrackers = WorkChunk;
        WorkChunk->Push(finalizable);
    }

    UnlockFinalizableTrackers();
    return true;
}

// The same, with a work chunk that the caller got for the tracking, so that it cannot fail.
// AllocHuge gets the chunk before it claims the region of a finalizable object. (see SatoriAllocator::AllocHuge)
void SatoriRegion::RegisterForFinalization(SatoriObject* finalizable, SatoriWorkChunk* tracker)
{
    _ASSERTE(finalizable->SameRegion(this));
    _ASSERTE(this->m_hasFinalizables || this->IsAttachedToAllocatingOwner());
    _ASSERTE(tracker->Count() == 0);

    LockFinalizableTrackers();

    m_hasFinalizables = true;
    tracker->SetNext(m_finalizableTrackers);
    m_finalizableTrackers = tracker;
    tracker->Push(finalizable);

    UnlockFinalizableTrackers();
}

// Finalizable trackers are generally accessed exclusively, when EE is stopped.
// The only case where we can have contention is when a user thread re-registers
// concurrently with another thread doing the same or
// concurrently with a thread local collection.
// It is extremely unlikely to have such contention, so a simplest spinlock is ok
void SatoriRegion::LockFinalizableTrackers()
{
    while (Interlocked::CompareExchange(&m_finalizableTrackersLock, 1, 0) != 0)
    {
        YieldProcessor();
    };
}

void SatoriRegion::UnlockFinalizableTrackers()
{
    VolatileStore(&m_finalizableTrackersLock, 0);
}

void SatoriRegion::CompactFinalizableTrackers()
{
    SatoriWorkChunk* oldTrackers = m_finalizableTrackers;
    m_finalizableTrackers = nullptr;

    while (oldTrackers)
    {
        SatoriWorkChunk* current = oldTrackers;
        oldTrackers = oldTrackers->Next();

        if (m_finalizableTrackers)
        {
            while (m_finalizableTrackers->HasSpace() && current->Count())
            {
                SatoriObject* o = current->Pop();
                if (o)
                {
                    m_finalizableTrackers->Push(o);
                }
            }
        }

        if (current->Count() > 0 && current->Compact() > 0)
        {
            current->SetNext(m_finalizableTrackers);
            m_finalizableTrackers = current;
            continue;
        }

        current->SetNext(nullptr);
        Allocator()->ReturnWorkChunk(current);
    }
}

// NB: this is for the stages after marking, when one thread works with the region (relocation, update, sweep)
//     and has the bitmap to itself. (see m_bitmap) While marking, use the overload that takes "upTo".
SatoriObject* SatoriRegion::SkipUnmarked(SatoriObject* from)
{
    //SatoriObject* tmp = from;
    //while (tmp->Start() < this->End() && !tmp->IsMarked())
    //    tmp = tmp->Next();

    //return tmp;

    _ASSERTE(from->Start() < End());
    _ASSERTE(HasMarksSet());
    size_t* bitmap = m_bitmap;
    size_t bitmapIndex;
    int markBitOffset = from->GetMarkBitAndWord(&bitmapIndex);

    DWORD offset;
    if (BitScanForward64(&offset, bitmap[bitmapIndex] >> markBitOffset))
    {
        // got mark bit
        markBitOffset += offset;
    }
    else
    {
        markBitOffset = 0;
        do
        {
            bitmapIndex++;
            if (BitScanForward64(&offset, bitmap[bitmapIndex]))
            {
                // got mark bit
                markBitOffset = offset;
                break;
            }
        } while (bitmapIndex < SatoriRegion::BITMAP_LENGTH);
    }

    return ObjectForMarkBit(bitmapIndex, markBitOffset);
}

SatoriObject* SatoriRegion::SkipUnmarkedThreadLocal(SatoriObject* from)
{
    _ASSERTE(from->Start() < End());
    if (from->Start() >= m_maxParseableEnd)
    {
        return (SatoriObject*)End();
    }

    size_t* bitmap = m_bitmap;
    size_t bitmapIndex;
    int markBitOffset = from->GetMarkBitAndWord(&bitmapIndex);

    DWORD offset;
    if (BitScanForward64(&offset, bitmap[bitmapIndex] >> markBitOffset))
    {
        markBitOffset += offset;
    }
    else
    {
        size_t limit = ParseableBitmapLimit();
        bitmapIndex = SkipZeroWords(bitmapIndex + 1, limit, [bitmap](size_t i) { return bitmap[i]; });
        if (bitmapIndex >= limit)
        {
#ifdef _DEBUG
            for (size_t i = limit; i < SatoriRegion::BITMAP_LENGTH; i++)
            {
                _ASSERTE(bitmap[i] == 0);
            }
#endif
            return (SatoriObject*)End();
        }

        BitScanForward64(&offset, bitmap[bitmapIndex]);
        markBitOffset = offset;
    }

    return ObjectForMarkBit(bitmapIndex, markBitOffset);
}

// Finds the first object that is not movable (escaped, and pinned if includePinned) at or after "from",
// or "to" or something after it if there is none. (the scan goes by whole bitmap words)
// "from" must be on an object boundary, but the object there does not need to be marked.
//
// This does not look at the objects, only at the maps.
// A marked object that is not escaped has no bits in the mark bitmap other than its mark, while
// an escaped object has its escape bit next to the mark. Any other bits of an escaped object are inside it,
// so after an object boundary the first mark with another bit right after it is the start of an escaped object.
// A pinned object has a bit in the local bitmap at the same word as its mark. (the other bits there are the ends of objects)
size_t SatoriRegion::FindUnmovableThreadLocal(size_t from, size_t to, bool includePinned)
{
    _ASSERTE(from < End());
    _ASSERTE(from < to && to <= End());

    size_t limit = min(ParseableBitmapLimit(), ((to - Start() - 1) >> 9) + 1);
    size_t bitmapIndex = (from >> 9) & (SatoriRegion::BITMAP_LENGTH - 1);
    // ignore the bits before "from"
    size_t mask = ~(size_t)0 << ((from >> 3) & 63);
    size_t* bitmap = m_bitmap;
    size_t* localBitmap = m_localBitmap;

    for (; bitmapIndex < limit; bitmapIndex++, mask = ~(size_t)0)
    {
        size_t marks = bitmap[bitmapIndex] & mask;
        // the bit after the last one in a word is the first bit of the next word
        size_t unmovable = marks & ((marks >> 1) | (bitmap[bitmapIndex + 1] << 63));
        if (includePinned)
        {
            unmovable |= marks & localBitmap[bitmapIndex];
        }

        DWORD offset;
        if (BitScanForward64(&offset, unmovable))
        {
            return ObjectForMarkBit(bitmapIndex, offset)->Start();
        }
    }

    return End();
}

#if defined(_MSC_VER) && !defined(__clang__) && defined(HOST_ARM64)
#include <arm_neon.h>
#endif

// Tells if the bit "lastBit", which is the last of a run of marks, is the start of an object that is not escaped.
// (a thread-local GC marks such an object, and it may follow an escaped object directly)
//
// Such an object has no other bits in the mark bitmap, so it is the end of the run, and it has its last word in the local bitmap.
// (also its first word if it is pinned) Escaped objects have nothing in the local bitmap.
// So if the object that has the bit is not escaped, the local bitmap has a bit before the next mark.
// NB: this relies on the local bitmap having the ends of the objects that are marked only. Compaction clears the mark
//     of an object that it moves, and that is why it clears the end of the object as well.
//
// The two bitmaps are scanned together and the scan stops at the first bit in either of them, so it does not go further
// than it has to. "nextMark" gets the bit of the first marked object after the escaped objects: "lastBit" if it starts
// an object, otherwise the next bit in the mark bitmap, or (size_t)-1 if there is none.
// The caller typically wants that object next and does not need to scan for it again.
bool SatoriRegion::StartsObjectAtEndOfRunThreadLocal(size_t lastBit, size_t* nextMark)
{
    size_t limit = ParseableBitmapLimit();
    size_t index = lastBit >> 6;
    if (index >= limit)
    {
        *nextMark = (size_t)-1;
        return false;
    }

    size_t* bitmap = m_bitmap;
    size_t* localBitmap = m_localBitmap;

    // the marks after lastBit and the local bits at or after lastBit
    size_t marks = bitmap[index] & (~(size_t)1 << (lastBit & 63));
    size_t locals = localBitmap[index] & (~(size_t)0 << (lastBit & 63));
    if ((marks | locals) == 0)
    {
        index = SkipZeroWords(index + 1, limit, [bitmap, localBitmap](size_t i) { return bitmap[i] | localBitmap[i]; });
        if (index >= limit)
        {
            *nextMark = (size_t)-1;
            return false;
        }

        marks = bitmap[index];
        locals = localBitmap[index];
    }

    DWORD offset;
    if (!BitScanForward64(&offset, marks) || (locals & (((size_t)1 << offset) - 1)))
    {
        // there is a local bit before the next mark.
        // (a local bit at the mark does not count, that is the next object, which is pinned)
        *nextMark = lastBit;
        return true;
    }

    *nextMark = index * 64 + offset;
    return false;
}

// Finds where the escaped objects that follow each other end, without looking at the objects.
// "from" must be the start of an escaped object, and there must be no escaped object right before it.
//
// All words of an escaped object are marked, see SetEscapedExtent, thus the objects are a run of marks and
// the run ends at the first clear bit. If an object that is not escaped follows the last escaped object directly,
// the mark of that object is the last bit of the run, and the escaped objects end before it.
//
// Telling these cases apart finds the next mark after the run, so it is not wasted - "nextMarked" gets the first
// marked object at or after the end of the escaped objects, or End() if there is none. The caller can continue from
// there and does not need to go through the same part of the bitmap again.
size_t SatoriRegion::SkipEscapedThreadLocal(size_t from, size_t* nextMarked)
{
    _ASSERTE(from < End());
    _ASSERTE(IsEscaped((SatoriObject*)from));

    size_t* bitmap = m_bitmap;
    size_t firstBit = (from >> 3) & (SatoriRegion::BITMAP_LENGTH * 64 - 1);
    size_t index = firstBit >> 6;
    // find the first clear bit
    size_t word = ~bitmap[index] & (~(size_t)0 << (firstBit & 63));
    while (word == 0)
    {
        // NB: the map has an extra word at the end, which is always 0
        word = ~bitmap[++index];
    }

    DWORD offset;
    BitScanForward64(&offset, word);
    size_t clearBit = index * 64 + offset;
    size_t end = Start() + (clearBit << 3);
    size_t nextMark;
    if (StartsObjectAtEndOfRunThreadLocal(clearBit - 1, &nextMark))
    {
        end -= sizeof(size_t);
    }

    *nextMarked = nextMark == (size_t)-1 ? End() : Start() + (nextMark << 3);

#ifdef _DEBUG
    // the same by walking the objects
    size_t walkEnd = from;
    while (walkEnd < End() && IsEscaped((SatoriObject*)walkEnd))
    {
        _ASSERTE(IsAllMarked(walkEnd, ((SatoriObject*)walkEnd)->Size()));
        walkEnd += ((SatoriObject*)walkEnd)->Size();
    }

    _ASSERTE(walkEnd == end);
    // and the next marked object is what a search from the end finds
    _ASSERTE(*nextMarked == (end < End() ? SkipUnmarkedThreadLocal((SatoriObject*)end)->Start() : End()));
#endif

    return end;
}

// The size of a marked object. For an escaped object it is the size of the escaped objects that follow each other,
// and the object is the first of them. (see SkipEscapedThreadLocal)
// "searchFrom" gets where to look for the next marked object - there are no marks between the end of the object(s)
// and there. It can be End().
size_t SatoriRegion::MarkedSizeThreadLocal(SatoriObject* o, size_t* searchFrom)
{
    if (IsEscaped(o))
    {
        return SkipEscapedThreadLocal(o->Start(), searchFrom) - o->Start();
    }

    size_t size = SizeLocal(o);
    *searchFrom = o->Start() + size;
    return size;
}

#ifdef _DEBUG
bool SatoriRegion::IsAllMarked(size_t first, size_t length)
{
    for (size_t word = first; word < first + length; word += sizeof(size_t))
    {
        if (!IsMarked((SatoriObject*)word))
        {
            return false;
        }
    }

    return true;
}
#endif

// Finds the end of the run of marked objects that follow each other, without free space between them.
// "from" must be the start of a marked object. Adds the number of objects in the run to objCount.
// (every run of escaped objects counts as one object, the count is used for heuristics)
//
// This does not look at the objects.
// A marked object that is not escaped has the mark bit at its start and nothing else in the mark bitmap,
// and its last word is in the local bitmap. In a run of such objects every end is right before a start and
// every start, except for the first one, is right after an end. The first place where that is not true is where
// the free space starts. Escaped objects have more bits in the mark bitmap and no end in the local bitmap,
// the run goes through those, one run of escaped objects at a time.
//
// "searchFrom" gets where to look for the next marked object after the run - there are no marks between the end
// of the run and there. (see SkipEscapedThreadLocal) It can be End().
size_t SatoriRegion::SkipDenseThreadLocal(size_t from, int32_t* objCount, size_t* searchFrom)
{
    _ASSERTE(from < End());
    _ASSERTE(IsMarked((SatoriObject*)from));

    size_t* bitmap = m_bitmap;
    size_t* localBitmap = m_localBitmap;
    size_t limit = ParseableBitmapLimit();
    size_t pos = from;
    int32_t count = 0;

    while (true)
    {
        size_t bitmapIndex = (pos >> 9) & (SatoriRegion::BITMAP_LENGTH - 1);
        // ignore the bits before pos
        size_t mask = ~(size_t)0 << ((pos >> 3) & 63);
        // as if the object before pos has just ended
        size_t carry = (size_t)1 << ((pos >> 3) & 63);

        for (;; bitmapIndex++, mask = ~(size_t)0)
        {
            if (bitmapIndex >= limit)
            {
                // the run goes to the end of the part of the region that has objects
                _ASSERTE(carry != 0);
                *objCount += count;
                *searchFrom = ObjectForMarkBit(limit, 0)->Start();
                return *searchFrom;
            }

            size_t marks = bitmap[bitmapIndex];
            // the pinned objects have a bit at the start, that is also a mark
            size_t ends = localBitmap[bitmapIndex] & ~marks;
            size_t starts = marks & mask;
            size_t expected = ((ends << 1) | carry) & mask;
            // escaped object has a mark next to the mark
            size_t escaped = starts & ((starts >> 1) | (bitmap[bitmapIndex + 1] << 63));
            size_t events = (starts ^ expected) | escaped;
            if (events == 0)
            {
                count += SatoriUtil::PopCount64(starts);
                carry = ends >> 63;
                continue;
            }

            DWORD offset;
            BitScanForward64(&offset, events);
            size_t eventBit = (size_t)1 << offset;
            count += SatoriUtil::PopCount64(starts & (eventBit - 1));

            if (!((starts & expected & escaped) & eventBit))
            {
                // the object that ended right before does not have a next object.
                // (an object that starts without an end before it would be a gap too, but that can't be the first mismatch)
                _ASSERTE(!(starts & eventBit));
                *objCount += count;
                // nothing is known about what follows the free space
                *searchFrom = ObjectForMarkBit(bitmapIndex, offset)->Start();
                return *searchFrom;
            }

            // escaped objects, find where they end
            SatoriObject* o = ObjectForMarkBit(bitmapIndex, offset);
            count++;
            size_t nextMarked;
            pos = SkipEscapedThreadLocal(o->Start(), &nextMarked);
            if (pos >= m_maxParseableEnd || !IsMarked((SatoriObject*)pos))
            {
                *objCount += count;
                // the next marked object is known from skipping the escaped objects
                *searchFrom = nextMarked;
                return pos;
            }

            // the run goes on after the escaped objects
            break;
        }
    }
}

static inline void ClearBitRange(size_t* bitmap, size_t firstBit, size_t lastBit)
{
    // clears [firstBit, lastBit], bits are in bitmap, one per word
    size_t firstIndex = firstBit >> 6;
    size_t lastIndex = lastBit >> 6;
    size_t firstMask = ~(size_t)0 << (firstBit & 63);
    size_t lastMask = ~(size_t)0 >> (63 - (lastBit & 63));
    if (firstIndex == lastIndex)
    {
        bitmap[firstIndex] &= ~(firstMask & lastMask);
    }
    else
    {
        bitmap[firstIndex] &= ~firstMask;
        for (size_t i = firstIndex + 1; i < lastIndex; i++)
        {
            bitmap[i] = 0;
        }

        bitmap[lastIndex] &= ~lastMask;
    }
}

// Clears the marks of the objects in the run of objects that follow each other, [from, to).
// The escaped objects keep their marks and the bits inside, see SetEscaped.
// "searchFrom" gets where to look for the next marked object after the run - there are no marks between "to" and
// there. When the run ends with escaped objects, it is the next marked object, found when skipping them, or End().
// Otherwise it is "to".
void SatoriRegion::ClearMarksOfDenseThreadLocal(size_t from, size_t to, size_t* searchFrom)
{
    _ASSERTE(from < to);

    size_t pos = from;
    while (pos < to)
    {
        // all bits before the next escaped object are the marks of the objects that are not escaped
        size_t escaped = min(FindUnmovableThreadLocal(pos, to, /* includePinned */ false), to);
        if (escaped > pos)
        {
            // bit index in the mark bitmap is the index of a word in the region
            ClearBitRange(m_bitmap, (pos - Start()) >> 3, ((escaped - Start()) >> 3) - 1);
        }

        if (escaped >= to)
        {
            // the run ends with an object that is not escaped, nothing is known about what follows it
            *searchFrom = to;
            return;
        }

        // in the run, the next marked object is right at the end of the escaped objects.
        // after the last escaped objects it is the first marked object after the run.
        pos = SkipEscapedThreadLocal(escaped, searchFrom);
    }

    _ASSERTE(pos == to);
}

// clears the mark bit
// NB: this is for the sweep, which has the region to itself. (see m_bitmap)
SatoriObject* SatoriRegion::SkipUnmarkedAndClear(SatoriObject* from)
{
    _ASSERTE(from->Start() < End());
    _ASSERTE(HasMarksSet());
    size_t* bitmap = m_bitmap;
    size_t bitmapIndex;
    int markBitOffset = from->GetMarkBitAndWord(&bitmapIndex);

    DWORD offset;
    if (BitScanForward64(&offset, bitmap[bitmapIndex] >> markBitOffset))
    {
        // got mark bit
        markBitOffset += offset;
    }
    else
    {
        markBitOffset = 0;
        do
        {
            bitmapIndex++;
            if (BitScanForward64(&offset, bitmap[bitmapIndex]))
            {
                // got mark bit
                markBitOffset = offset;
                break;
            }
        } while (bitmapIndex < SatoriRegion::BITMAP_LENGTH);
    }

    bitmap[bitmapIndex] &= ~((size_t)1 << markBitOffset);
    return ObjectForMarkBit(bitmapIndex, markBitOffset);
}

// NB: this is used while the region is being marked, thus the bitmap is read with volatile loads. (see FindMarkedObjectFrom)
SatoriObject* SatoriRegion::SkipUnmarked(SatoriObject* from, size_t upTo)
{
    _ASSERTE(from->Start() < End());
    size_t bitmapIndex;
    int markBitOffset = from->GetMarkBitAndWord(&bitmapIndex);

    DWORD offset;
    if (BitScanForward64(&offset, VolatileLoadWithoutBarrier(&m_bitmap[bitmapIndex]) >> markBitOffset))
    {
        // got mark bit
        markBitOffset += offset;
    }
    else
    {
        size_t limit = (upTo - Start()) / Satori::BYTES_PER_CARD_BYTE;
        _ASSERTE(limit <= SatoriRegion::BITMAP_LENGTH);
        markBitOffset = 0;
        do
        {
            bitmapIndex++;
            if (BitScanForward64(&offset, VolatileLoadWithoutBarrier(&m_bitmap[bitmapIndex])))
            {
                // got mark bit
                markBitOffset = offset;
                break;
            }
        } while (bitmapIndex < limit);
    }

    SatoriObject* result = ObjectForMarkBit(bitmapIndex, markBitOffset);
    if (result->Start() > upTo)
    {
        result = (SatoriObject*)upTo;
    }

    _ASSERTE(result->Start() <= upTo);
    return result;
}


void SatoriRegion::UpdateFinalizableTrackers()
{
    // if any finalizable trackers point outside,
    // their objects have been relocated to this region, we need to update these trackers
    if (m_finalizableTrackers)
    {
        SatoriWorkChunk* chunk = m_finalizableTrackers;
        while (chunk)
        {
            size_t count = chunk->Count();
            for (size_t i = 0; i < count; i++)
            {
                SatoriObject* finalizable = chunk->Item(i);
                if (finalizable != nullptr)
                {
                    if (!finalizable->SameRegion(this))
                    {
                        finalizable = finalizable->RelocatedToUnchecked();
                        _ASSERTE(finalizable->SameRegion(this));
                        chunk->Item(i) = finalizable;
                    }
                }
            }

            chunk = chunk->Next();
        }
    }
}

void SatoriRegion::UpdatePointersInObject(SatoriObject* o, size_t size, SatoriRelocatedRefQueue<16>& updateQueue)
{
    if (!o->RawGetMethodTable()->ContainsGCPointers())
    {
        return;
    }

    // if the containing region is large, do not engage with the entire object,
    // schedule update of separate ranges.
    if (this->Size() == Satori::REGION_SIZE_GRANULARITY ||
        !Recycler()->ScheduleUpdateAsChildRanges(o))
    {
        o->ForEachObjectRef(
            [&updateQueue](SatoriObject** ppObject)
            {
                SatoriObject* child = *ppObject;
                // ignore common cases - child is null or in the same region
                if (child &&
                    (((size_t)ppObject ^ (size_t)child) >= Satori::REGION_SIZE_GRANULARITY) &&
                    child->IsRelocated())
                {
                    updateQueue.Push(ppObject, child);
                }
            },
            size
        );
    }
}

void SatoriRegion::UpdatePointers()
{
    _ASSERTE(!HasMarksSet());

    SatoriRelocatedRefQueue<16> updateQueue;
    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    SatoriObject* o = FirstObject();
    do
    {
        size_t size = o->Size();
        UpdatePointersInObject(o, size, updateQueue);
        o = (SatoriObject*)(o->Start() + size);
    } while (o->Start() < objLimit);

    updateQueue.Flush();
}

// PreSweep has formatted everything that is not marked as free space, so the marked objects
// are the only ones that may have references to update. (also the copies of relocated objects, they are marked)
// The marks let the walk skip the free space and prefetch the upcoming objects, like a sweep does.
void SatoriRegion::UpdatePointersPreSwept()
{
    _ASSERTE(IsPreSwept());
    _ASSERTE(HasMarksSet());

    SatoriRelocatedRefQueue<16> updateQueue;
    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    SatoriObject* o = FirstObject();
    SweepPrefetcher prefetcher;
    SweepPrefetchStart(prefetcher, o);
    do
    {
        o = SkipUnmarked(o);
        if (o->Start() >= objLimit)
        {
            _ASSERTE(o->Start() == objLimit);
            break;
        }

        SweepPrefetchAdvance(prefetcher, o);
        size_t size = o->Size();
        UpdatePointersInObject(o, size, updateQueue);
        o = (SatoriObject*)(o->Start() + size);
    } while (o->Start() < objLimit);

    updateQueue.Flush();

#ifdef _DEBUG
    for (SatoriObject* d = FirstObject(); d->Start() < objLimit; d = d->Next())
    {
        _ASSERTE(d->IsFree() || IsMarked(d));
    }
#endif
}

void SatoriRegion::TakeFinalizerInfoFrom(SatoriRegion* other)
{
    _ASSERTE(!other->IsUnmovable());
    m_hasFinalizables |= other->m_hasFinalizables;
    SatoriWorkChunk* otherFinalizables = other->m_finalizableTrackers;
    if (otherFinalizables)
    {
        SatoriWorkChunk* tail = otherFinalizables;
        while (tail->Next() != nullptr)
        {
            tail = tail->Next();
        }

        tail->SetNext(m_finalizableTrackers);
        m_finalizableTrackers = otherFinalizables;
        other->m_finalizableTrackers = nullptr;
    }
}

void SatoriRegion::IndividuallyPromote()
{
    _ASSERTE(m_generation == 1);
    _ASSERTE(!m_doNotSweep);

    if(IsAttachedToAllocatingOwner())
    {
        DetachFromAlocatingOwnerRelease();
    }

    SetGeneration(2);
    m_individuallyPromoted = true;
    RearmCardsForTenured();
}

// ideally, we just reuse the region for allocations.
// TUNING: any situations when we want to require more?
bool SatoriRegion::IsReuseCandidate()
{
    // just ask for enough of usable capaciity to make it worthwile.
    // taking a lock when adding/removing the region to reusables
    return FreeSpaceInTopNBuckets(Satori::FREELIST_COUNT) > Satori::REGION_SIZE_GRANULARITY / 32;
}

bool SatoriRegion::IsDemotionCandidate(bool nextGcIsFullGC)
{
    // If next gc is gen2, then demoted objects do not add to marking costs.
    // Everything will be gen2 anyways, thus we can demote anything that is reusable.
    if (!nextGcIsFullGC)
    {
        // We limit the occupancy, since it adds to gen1 costs.
        // We do not want more than 1/8x of gen2 ending up as a gen1 cost.
        // (we typically allow gen1 to be at least 1/8th of gen2 even if gen1 mortality is high.)
        // We also limit the number of demoted objects, since it consumes trackers.
        if (ObjCount() > Satori::MAX_DEMOTED_OBJECTS_IN_REGION ||
            Occupancy() > Satori::REGION_SIZE_GRANULARITY / 8)
        {
            return false;
        }
    }

    return IsReuseCandidate();
}

// regions that were not reused or relocated for a while could be tenured.
// unless it is a reuse candidate
bool SatoriRegion::IsPromotionCandidate()
{
    // If the region is heavy and has not seen an allocation for 4 cycles, perhaps should tenure it.
    // The goal is to make gen1 cheaper by moving expensive regions to gen2
    // Note that other uses for the region could be:
    //     reuse:   that evidently did not happen, either not reusable or gen1 has too may reusables.
    //     compact: that evidently did not happen, either not enough candidates, or it is pinned.
    return Generation() == 1 &&
        SweepsSinceLastAllocation() > 4 &&
        Occupancy() > Satori::REGION_SIZE_GRANULARITY / 2;
}

// how much unusable space is reclaimed if relocated.
// this is used to estimate goodness of overall and individual relocations.
size_t SatoriRegion::ReclaimSizeIfRelocated(bool assumeFullGC)
{
    // Demoted regions are movable in a full GC, which frees their trackers, so this does not use IsUnmovable().
    // Planning checks IsUnmovable() first.
    if (IsLarge() || HasPinnedObjects() || IsPinnedByMark())
        return 0;        // can't relocate

    if (IsDemoted() && !assumeFullGC)
        return 0;        // effectively pinned

    // with presweepables we do not know exact occupancy or free lists,
    // so make a guess at 1/2 region
    if (IsPreSweepCandidate(assumeFullGC))
        return Satori::REGION_SIZE_GRANULARITY / 2;

    if (Occupancy() > Satori::REGION_SIZE_GRANULARITY / 2)
        return 0;        // too full. we do not want to move this

    // max reclaim is all unoccupied space.
    size_t reclaim =
        Satori::REGION_SIZE_GRANULARITY - Occupancy() - sizeof(SatoriRegion);

    // nothing is reusable in gen2, so all unused is reclaimable
    // demotables are technically reusable, but we would rather relocate, than demote
    if (Generation() == 2 || assumeFullGC)
        return reclaim;

    // it was not reused in two GCs, just treat as not reusable.
    if (SweepsSinceLastAllocation() <= 2)
    {
        // reduce reclaim by reusable size in large buckets. Large buckets are certainly reusable
        reclaim -= FreeSpaceInTopNBuckets(Satori::LARGE_BUCKETS);
    }

    // if reclaim is too small compared to occupancy, do not relocate.
    if (reclaim * 2 < Occupancy())
        return 0;

    _ASSERTE(reclaim <= Satori::REGION_SIZE_GRANULARITY);
    return reclaim;
}

bool SatoriRegion::IsPreSweepCandidate(bool assumeFullGC)
{
    // Large do not participate in relocations.
    if (IsLarge())
        return false;

    // Attached regions will not participate in relocation, unless full GC
    if (!assumeFullGC && IsAttachedToAllocatingOwner())
        return false;

    if (this->IsPreSwept())
        return false;

    // If saw sweeps, then the free lists have seen the first attrition for given generation.
    // Otherwise the free data may be quite off.
    // NOTE: demoted will not relocate, but can accept relocations, so still can presweep.
    // NOTE: gen1 regions will be considered unswept for gen2 GC purposes.
    bool result = SweepsSinceLastAllocation() == 0 ||
        (assumeFullGC && Generation() != 2);

    _ASSERTE(!result || assumeFullGC || !IsPromotionCandidate());
    return result;
}

bool SatoriRegion::TryDemote(bool nextGcIsFullGc)
{
    _ASSERTE(!HasMarksSet());
    _ASSERTE(Generation() == 2);
    _ASSERTE(ObjCount() != 0);

    if (!IsDemotionCandidate(nextGcIsFullGc))
    {
        return false;
    }

    // if next GC is full, this will end up in gen2,
    // so no need to track gen2 objects.
    if (nextGcIsFullGc)
    {
        m_demotedOccupancy = Occupancy();
        // The following is not necessary as when next GC is a full GC, we do not do cards.
        // this->ResetCardsForEphemeral();
        this->SetGeneration(1);
        return true;
    }

    // TUNING: heuristic for demoting -  could consider occupancy, pinning, etc...
    //         the cost here is increasing  gen1, which is supposed to be short as 
    //         demoted objects will have to be marked regardless of cards.
    //         we can't have > MAX_DEMOTED_OBJECTS_IN_REGION objects, but the objects
    //         themselves can be big arrays.
    //
    //         the worst case is if this is a largest possible reusable region that is also
    //         pointer-dense. Thus we will limit the size, just in case.

    SatoriWorkChunk* gen2Objects = Allocator()->TryGetWorkChunk();
    if (!gen2Objects)
    {
        return false;
    }

    // fail if we can't get chunks
    bool failed = false;
    size_t demotedOccupancy = 0;
    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    for (SatoriObject* o = FirstObject(); o->Start() < objLimit; o = o->Next())
    {
        if (!o->IsFree())
        {
            if (!gen2Objects->TryPush(o))
            {
                SatoriWorkChunk* chunk = Allocator()->TryGetWorkChunk();
                if (!chunk)
                {
                    failed = true;
                    break;
                }

                chunk->SetNext(gen2Objects);
                gen2Objects = chunk;
                gen2Objects->Push(o);
            }

            demotedOccupancy += o->Size();
        }
    }

    this->m_gen2Objects = gen2Objects;
    if (failed)
    {
        this->FreeDemotedTrackers();
        return false;
    }

    m_demotedOccupancy = demotedOccupancy;
    this->HasUnmarkedDemotedObjects() = true;
    this->ResetCardsForEphemeral();
    this->SetGeneration(1);
    return true;
}

bool SatoriRegion::NothingMarked()
{
    for (size_t bitmapIndex = BITMAP_START; bitmapIndex < BITMAP_LENGTH; bitmapIndex++)
    {
        size_t chunk = m_bitmap[bitmapIndex];
        if (chunk)
        {
            return false;
        }
    }

    return true;
}

void SatoriRegion::ClearMarks()
{
    // Marks of a region with unmarked demoted objects can only be escape marks
    // (a demoted region reused for gen0), which we clear when escape tracking stops.
    _ASSERTE(this->HasUnmarkedDemotedObjects() == false || IsEscapeTracking() || m_staleEscapeMarks);
    memset((void*)&m_bitmap[BITMAP_START], 0, (BITMAP_LENGTH - BITMAP_START) * sizeof(size_t));
}

void SatoriRegion::ClearIndex()
{
    memset((void*)&m_index, 0, sizeof(m_index));
}

void SatoriRegion::ClearFreeLists()
{
    // clear free lists and free list tails
    // (by the address range, there may be padding after the capacities)
    memset((void*)m_freeListCapacities, 0, (size_t)((uint8_t*)(m_freeListTails + Satori::FREELIST_COUNT) - (uint8_t*)m_freeListCapacities));
    m_nonEmptyFreeLists = 0;
}

void SatoriRegion::PreSweep()
{
    // we should only sweep when we have marks
    _ASSERTE(HasMarksSet());
    _ASSERTE(!DoNotSweep());
    _ASSERTE(!IsLarge());
    _ASSERTE(!this->m_individuallyPromoted);

    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;

    // we will be building new free lists
    ClearFreeLists();

    // see NoteDeadBytes
    size_t occupancyBefore = m_occupancy;
    size_t sweptOccupancy = m_sweptOccupancy;

    size_t occupancy = 0;
    int32_t objCount = 0;
    // relocation that spreads the region over several targets needs this, see RelocateRegionSplit.
    size_t finalizableBytes = 0;
    // only a region that may have pinned objects needs to look for them
    bool checkUnmovable = m_hasPinnedObjects;
    bool hasUnmovable = false;
    SatoriObject* o = FirstObject();
    SweepPrefetcher prefetcher;
    SweepPrefetchStart(prefetcher, o);
    do
    {
        if (!IsMarked(o))
        {
            size_t lastMarkedEnd = o->Start();
            o = SkipUnmarked(o);
            size_t skipped = o->Start() - lastMarkedEnd;
            SatoriObject* free = SatoriObject::FormatAsFree(lastMarkedEnd, skipped);
            SetIndicesForObject(free, o->Start());
            AddFreeSpace(free, skipped);

            if (o->Start() >= objLimit)
            {
                _ASSERTE(o->Start() == objLimit);
                break;
            }
        }

        _ASSERTE(!o->IsFree());
        SweepPrefetchAdvance(prefetcher, o);

        size_t size = o->Size();

        // NB: the flags of the method table are already loaded for the size
        if (o->RawGetMethodTable()->HasFinalizer())
        {
            finalizableBytes += size;
        }

        if (checkUnmovable && o->IsUnmovable())
        {
            hasUnmovable = true;
            checkUnmovable = false;
        }

        objCount++; 
        occupancy += size;
        o = (SatoriObject*)(o->Start() + size);
    } while (o->Start() < objLimit);

    _ASSERTE(o->Start() == objLimit || End() > objLimit);

    this->m_hasFinalizables = finalizableBytes != 0;
    this->m_preSweptFinalizableBytes = (uint32_t)finalizableBytes;
    // planning that follows sees exactly whether live pinned objects keep the region in place.
    this->m_hasPinnedObjects = hasUnmovable;
    this->m_maxParseableEnd = objLimit;
    SetOccupancy(occupancy, objCount);
    NoteDeadBytes(occupancyBefore, occupancy, sweptOccupancy);
    this->IsPreSwept() = true;
}

void SatoriRegion::FinishSweepForPreSwept()
{
    // Do final things that Sweep would do for pre-swept regions.
    // That is mostly clearing marks and a few other things.

    // TUNING: could cleaning marks in presweep be a win?
    // 
    // We keep marks in presweep so that we could SkipUnmarked in
    // couple places related to relocation - like RelocateRegion and
    // UpdatePointersInPromotedObjects.
    
    // We could clear marks in presweep and introduce SkipUnmarkedOrFree to use in RelocateRegion.
    // Perhaps need to make HasMarksSet non-debug for that or fold with DoNotSweep.
    // Also would need to make RelocateRegion to sweep src.
    // Reloc sweeping may need to fix index, since scan may look through old objs (for both stack and cards)
    // (presweep already does)
    // 
    // In such model either sweep or reloc destroys marks.
    // It could be interesting if presweep is relatively common
    // (at least in relocating scenarios, as no-compact case does not care).
    ClearMarks();

#if _DEBUG
    HasMarksSet() = false;
#endif
    // PreSweep has computed m_hasPinnedObjects already.
    NotePinnedForNextMark();
    HasUnmarkedDemotedObjects() = IsDemoted();
    IsPreSwept() = false;
    DoNotSweep() = true;

    m_sweepsSinceLastAllocation++;
}

void SatoriRegion::Verify(bool allowMarked)
{
#ifdef _DEBUG
    for (size_t i = m_used; i < m_committed; i++)
    {
        _ASSERTE(*(uint8_t*)i == 0);
    }

    SatoriObject* prevPrevObj = nullptr;
    SatoriObject* prevObj = nullptr;
    SatoriObject* o = FirstObject();

    size_t objLimit = Start() + Satori::REGION_SIZE_GRANULARITY;
    while (o->Start() < objLimit)
    {
        o->Validate();

        if (o->Start() - Start() > Satori::REGION_SIZE_GRANULARITY)
        {
            _ASSERTE(o->IsFree());
        }
        else
        {
            // escaped objects are marked while the region is escape-tracking, see SetEscaped
            _ASSERTE(allowMarked || !IsMarkedAtomic(o) || IsEscaped(o));
        }

        prevPrevObj = prevObj;
        prevObj = o;
        o = o->Next();
    }

    _ASSERTE(o->Start() == End() ||
        (Size() > Satori::REGION_SIZE_GRANULARITY) && (End() - o->Start()) < Satori::REGION_SIZE_GRANULARITY);
#endif
}
