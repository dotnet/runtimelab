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
// SatoriRegion.h
//

#ifndef __SATORI_REGION_H__
#define __SATORI_REGION_H__

#include "common.h"
#include "../gc.h"
#include "SatoriHeap.h"
#include "SatoriUtil.h"
#include "SatoriObject.h"
#include "ThreadLocalCollection.h"
#include "SatoriPrefetchQueue.h"

class SatoriAllocator;
class SatoriRegionQueue;
class SatoriObject;
class SatoriAllocationContext;
struct ThreadLocalRootCache;
struct ThreadLocalStayRuns;

// The write barriers go to the stub when an object escapes, and the stub calls the worker. The stub is in assembly, it preserves
// the registers that the barriers use after that or must not change.
// NB: C++ code must not call the stub, it may have a calling convention of its own. (see SatoriEscapeStub.asm, SatoriEscapeStub.S)
extern "C" void SatoriEscapeStub(SatoriObject** dst, SatoriObject* src, SatoriRegion* region);
extern "C" void SatoriEscapeWorker(SatoriObject** dst, SatoriObject* src, SatoriRegion* region);

// The Region contains objects and their metadata.
class SatoriRegion
{
    friend class SatoriObject;
    friend class SatoriRegionQueue;
    friend class SatoriQueue<SatoriRegion>;
    friend void SatoriEscapeWorker(SatoriObject** dst, SatoriObject* src, SatoriRegion* region);

public:
    SatoriRegion() = delete;
    ~SatoriRegion() = delete;

    static const size_t MAX_LARGE_OBJ_SIZE;

    static SatoriRegion* InitializeAt(SatoriPage* containingPage, size_t address, size_t regionSize, size_t committed, size_t used);
    void MakeBlank();
    bool ValidateBlank();

    void RearmCardsForTenured();
    bool RearmCardsForStillTenured();
    void ResetCardsForEphemeral();

    bool TryDecommitAbove(size_t address);
    bool TryCommitTightTo(size_t address);
    bool TryDecommitTightAbove(size_t address);
    void TryCommit();

    void ZeroInitAndLink(SatoriRegion* prev);

    static size_t RegionSizeForAlloc(size_t allocSize);
    // How much of a region of the given size, from its start, is always committed. (see SatoriPage::FormatClaimed)
    static size_t MinCommitSize(size_t regionSize);
    // Where AllocateHuge places a huge object of the given size in a blank region of the given size, from the start of the region.
    static size_t HugeObjectOffset(size_t regionSize, size_t size);
    // How much of a region of the given size, from its start, a huge object of the given size needs committed.
    // The claim of the region commits that much, so that AllocateHuge has nothing to commit. (see SatoriAllocator::AllocHuge)
    static size_t HugeCommitSize(size_t regionSize, size_t size);
    // How much of a blank region, from its start, its first allocation of the given size needs committed. (see AllocateDirty)
    static size_t CommitSizeForAlloc(size_t allocSize);
    // Same, at HugeCommitGranularity, for a region that AllocOnHeap allocates from. (see TryCommitTightTo)
    static size_t TightCommitSizeForAlloc(size_t allocSize);

    size_t GetAllocStart();
    size_t GetAllocRemaining();
    size_t GetTlgcAllocRemaining();
    bool ShouldCollectAtTlgcLimit(size_t allocBytes);
    size_t GetAllocZeroedRemaining();
    size_t Allocate(size_t size, bool zeroInitialize);
    size_t AllocateDirty(size_t size, size_t* dirtyStart, size_t* dirtyEnd);
    size_t AllocateHuge(size_t size, bool zeroInitialize);

    size_t StartAllocating(size_t minSize, size_t allocBytes = 0);
    // The caller may know that [allocPtr, zeroedEnd) contains zeroes,
    // like the unused part of an allocation context does.
    void StopAllocating(size_t allocPtr, size_t zeroedEnd = 0);
    void StopAllocating();
    bool IsAllocating();

    void AddFreeSpace(SatoriObject* freeObj, size_t size);
    void ReturnFreeSpace(SatoriObject * freeObj, size_t size);

    // The smallest capacity of a free span that goes on the free lists. When memory is low, the spans of
    // Satori::MIN_FREELIST_CAPACITY to Satori::REGULAR_MIN_FREELIST_CAPACITY go on them too: allocating there keeps more
    // of the free space of the heap in use, at the cost of more refills of allocation contexts.
    // The recycler sets it in the blocking phase, before the sweeping of the GC. (see SatoriRecycler::AdjustHeuristics)
    static void SetMinFreeListCapacity(size_t capacity);

    int GetMaxFreeBucket();
    bool HasFreeSpaceInTopBucket();
    size_t FreeSpaceInTopNBuckets(int n);

    // Whether an allocation of the given size can be served from the current allocation span
    // or is guaranteed to fit a free list object (a hint, no side effects).
    bool CanFitAllocation(size_t size);

    // Free space that allocations can use: the rest of the current allocation span and the free lists.
    // (fragments that are too small for the free lists are not usable)
    size_t UsableCapacity();

    void StartEscapeTrackingRelease(size_t threadTag, size_t allocBytes = 0, size_t minAllocSize = 0);
    void StopEscapeTracking();
    // NB: called from the write barrier - must not use TLS or call anything outside, see SatoriEscapeWorker.
    void StopEscapeTrackingFromBarrier();
    // Clears marks left by StopEscapeTrackingFromBarrier, if any.
    // Returns true if there were such marks.
    bool ClearStaleEscapeMarks();
    bool IsEscapeTracking();
    bool MaybeEscapeTrackingAcquire();
    bool IsEscapeTrackedByCurrentThread();

#ifdef _DEBUG
    // Makes the write barriers use a stub that checks SatoriEscapeStub. Must be called before there are any regions.
    static void InitializeEscapeStub();
#endif

    // Per-thread history of escape tracking outcomes. A thread whose tracked regions keep
    // ending without a productive thread-local GC backs off and allocates some regions untracked.
    // Called by the owning thread when attaching an eligible region.
    static bool ShouldStartEscapeTracking();
    // Called by the owning thread when detaching a region that ran out of space while it was
    // tracked, or when it finds that the barrier stopped tracking because of too many escapes.
    // NB: not from the write barrier - uses TLS.
    // When outOfSpace is true, the region ran out of space. If no thread-local GC was even attempted in it,
    // that tells nothing about whether tracking pays off, so the history is left as is.
    static void OnEscapeTrackingEnded(bool outOfSpace = false);
    // Called by the owning thread when a no-GC region stopped the tracking of its region. That tells nothing about whether
    // tracking pays off, so there is no backoff. (see SatoriAllocator::GatedThreadLocalCollectAndRetry)
    static void OnEscapeTrackingSuppressed();

    // Thread-local GC paid off in this region: in the current accounting period it returned at least
    // REGION_SIZE_GRANULARITY / 4 of usable space to the free lists. (reclaimed fragments too small to reuse do not count)
    bool IsTlgcProductive(size_t allocBytes);

    // Attaching starts an accounting period for the gen1 budget. (see TakeBudgetCharge)
    void AttachToAllocatingOwner(SatoriRegion** attachementPoint);
    void DetachFromAlocatingOwnerRelease();
    // Returns how much of the gen1 budget the region spent in the current accounting period.
    // Called when the region is handed to the recycler. (see SatoriRecycler::AddEphemeralRegion)
    size_t TakeBudgetCharge(bool gcIsStarting);
    // Called by the allocating owner before it resumes allocating from the region.
    // If a GC took the region while it stayed attached, starts a new accounting period.
    void RebaselineUsableIfStale(size_t allocBytes);
    bool IsAttachedToAllocatingOwner();
    bool MaybeAllocatingAcquire();
    void SetHasFinalizables();

    void ResetReusableForRelease();

    bool IsReuseCandidate();
    bool IsDemotionCandidate(bool nextGcIsFullGC);
    bool IsPromotionCandidate();
    size_t ReclaimSizeIfRelocated(bool assumeFullGC);

    bool TryDemote(bool nextGcIsFullGc);
    bool IsDemoted();
    SatoriWorkChunk* &DemotedObjects();
    bool& HasUnmarkedDemotedObjects();
    void FreeDemotedTrackers();

    int Generation();
    int GenerationAcquire();
    void SetGeneration(int generation);
    void SetGenerationRelease(int generation);

    size_t Start();
    size_t End();
    size_t Size();
    // The end of the committed prefix of the region.
    size_t CommittedEnd();
    bool IsFullyCommitted();
    // Everything from here to the end of the committed prefix is known to be zero.
    size_t UsedEnd();
    bool IsLarge();

    SatoriObject* FirstObject();
    SatoriObject* FindObject(size_t location, SatoriObject* hint = nullptr);
    // In a region that is being marked, finds the marked object that contains the location,
    // or the first marked object after it, up to the limit. Uses only the mark bitmap and the index,
    // except for reading the size of a candidate that starts before the location.
    SatoriObject* FindMarkedObjectFrom(size_t location, size_t limit, SatoriObject* hint);
    size_t LocationToIndex(size_t location);
    void SetIndicesForObject(SatoriObject* o, size_t end);
    void SetIndicesForObjectCore(size_t start, size_t end);
    void ClearIndicesForAllocRange();

    int IncrementUnfinishedAlloc();
    void DecrementUnfinishedAlloc();

    SatoriObject* SkipUnmarked(SatoriObject* from);
    SatoriObject* SkipUnmarkedThreadLocal(SatoriObject* from);
    SatoriObject* SkipUnmarkedAndClear(SatoriObject* from);
    SatoriObject* SkipUnmarked(SatoriObject* from, size_t upTo);

    // Walks the mark bitmap ahead of a sweep and prefetches upcoming live objects.
    // It moves by mark bytes - a mark byte covers one 64 byte cache line of the heap,
    // thus it prefetches every line that has live objects once, and counts the distance in such lines.
    struct SweepPrefetcher
    {
        size_t m_index;
        size_t m_word;
        // the heap cache line of the last live object the sweep has reached
        size_t m_line;
    };

    void SweepPrefetchStart(SweepPrefetcher& prefetcher, SatoriObject* from);
    void SweepPrefetchAdvance(SweepPrefetcher& prefetcher, SatoriObject* o);

    void TakeFinalizerInfoFrom(SatoriRegion* other);
    void IndividuallyPromote();
    void UpdateFinalizableTrackers();
    void UpdatePointers();
    void UpdatePointersPreSwept();
    void UpdatePointersInObject(SatoriObject* o, size_t size, SatoriRelocatedRefQueue<16>& updateQueue);
    void SetCardsForObject(SatoriObject* o, size_t size);

    template <bool promotingAllRegions>
    void UpdatePointersInPromotedObjects();

    template <bool updatePointers>
    bool Sweep();

    bool IsPreSweepCandidate(bool assumeFullGC);
    void PreSweep();
    void FinishSweepForPreSwept();

    // When memory is low, the sweeping and relocation of a GC count the bytes that died in the regions since their last sweep,
    // and the next GC takes the count. A gen1 GC counts all of them, and a full GC counts, in each region, at most as many as were
    // in the objects that the last sweep found alive. (see SatoriRecycler::AdjustHeuristics)
    enum class DeadBytes : uint8_t
    {
        None,
        All,
        InSweptObjects,
    };

    // occupancyBefore is the occupancy as of the last sweep, with what was allocated since, and sweptOccupancy is the part
    // that the last sweep found alive.
    static void CountDeadBytes(DeadBytes what);
    static size_t TakeDeadBytes();
    static void NoteDeadBytes(size_t occupancyBefore, size_t occupancyAfter, size_t sweptOccupancy);
    size_t SweptOccupancy();

    bool IsExposed(SatoriObject** location);
    bool AnyExposed(size_t from, size_t length);
    bool CheckEscapeRange(size_t dst, size_t src, size_t len);
    void EscapeRecursively(SatoriObject* obj);
    void EscapeAll();
    void EscapeShallow(SatoriObject* o, size_t size);

    template <typename F>
    void ForEachFinalizable(F lambda);
    template <typename F>
    void ForEachFinalizableThreadLocal(F lambda);

    template <typename F>
    bool PendFinalizables(F markFn, int condemnedGeneration);
    void PendCfFinalizables(int condemnedGeneration);

    // used for exclusive access to trackers when accessing concurrently with user threads
    void LockFinalizableTrackers();
    void UnlockFinalizableTrackers();

    bool RegisterForFinalization(SatoriObject* finalizable);
    void RegisterForFinalization(SatoriObject* finalizable, SatoriWorkChunk* tracker);
    bool HasFinalizables();
    size_t PreSweptFinalizableBytes();
    bool& HasPendingFinalizables();

    void SetOccupancy(size_t occupancy, int32_t objCount);
    void SetOccupancy(size_t occupancy);
    size_t Occupancy();
    int32_t ObjCount();
    size_t DemotedOccupancy();

    bool HasPinnedObjects();
    void SetHasPinnedObjects();
    bool IsPinnedByMark();
    void SetPinnedByMark();
    bool WasPinnedByMark();
    void NotePinnedForNextMark();
    bool IsUnmovable();
    bool& DoNotSweep();
    bool& IsPreSwept();
    bool& IsRelocated();
    uint16_t& RelocationCandidateIndex();
    bool& AcceptedPromotedObjects();
    bool& AcceptedRelocatedFinalizables();
    bool& IndividuallyPromoted();

    uint32_t SweepsSinceLastAllocation();

    enum class ReuseLevel : uint8_t
    {
        None,
        Gen1,
        Gen0,
    };

    ReuseLevel& ReusableFor();
    bool IsReusable();

    SatoriQueue<SatoriRegion>* ContainingQueue();

#if _DEBUG
    bool& HasMarksSet();
#endif

    bool NothingMarked();
    void ClearMarks();
    void ClearIndex();
    void ClearFreeLists();

    // we tell where we are in terms of alloc bytes, so we do not collect too soon
    static bool ThreadLocalCollectionEventEnabled();
    // Diagnostic data is optional; rejected calls do not acquire a collection index.
    ThreadLocalCollectionOutcome ThreadLocalCollect(size_t allocBytes, bool atTlgcLimit,
        ThreadLocalCollectionData* data);
    void ReportThreadLocalCollection(const ThreadLocalCollectionData& data, size_t requestedBytes,
        ThreadLocalCollectionTrigger trigger, ThreadLocalCollectionOutcome outcome, ThreadLocalCollectionRetry retry);

    SatoriPage* ContainingPage();
    SatoriRegion* NextInPage();

    void Verify(bool allowMarked = false);

    SatoriAllocator* Allocator();
    SatoriRecycler* Recycler();

private:
    typedef void (*EscapeFunc)(SatoriObject** dst, SatoriObject* src, SatoriRegion* region);

    // What goes into m_escapeFunc.
#ifdef _DEBUG
    static EscapeFunc s_escapeStub;
#else
    static constexpr EscapeFunc s_escapeStub = SatoriEscapeStub;
#endif

    static const int BITMAP_LENGTH = Satori::REGION_SIZE_GRANULARITY / sizeof(size_t) / sizeof(size_t) / 8;

    static const int SWEEP_PREFETCH_LINES = 8;

    // see SetMinFreeListCapacity
    static size_t s_minFreeListCapacity;
    // see CountDeadBytes
    static DeadBytes s_deadBytesToCount;
    static size_t s_deadBytes;

    // unreachable finalizables wait this many to a FIFO while their memory is prefetched (see PendFinalizables)
    static const int FINALIZABLE_PREFETCH_QUEUE = 16;
    // the mark bits of tracked finalizables are prefetched this many trackers ahead of checking
    static const int FINALIZABLE_MARK_PREFETCH_DISTANCE = 16;

    void SweepPrefetchNext(SweepPrefetcher& prefetcher);

    // The first actually useful index is offsetof(m_firstObject) / sizeof(size_t) / 8,
    // which is the map itself (BITMAP_LENGTH + 1 words), the index and the syncblock.
    static const int BITMAP_START = (BITMAP_LENGTH + 1 + (Satori::INDEX_LENGTH + 2) / 2 + 1) / sizeof(size_t) / 8;

    union
    {
        // object metadata - one bit per size_t
        // due to the minimum size of an object we can store 3 bits per object, but we use 2: {Marked, Escaped}
        // it may be possible to repurpose the bit for other needs as we see fit.
        // NB: a thread-local GC does not use the bitmap for pinned objects and sizes, see m_localBitmap.
        //     In a region that is escape tracked an object that is not escaped has no bits in the bitmap other than the mark
        //     (if it is marked by a thread-local GC), while an escaped object has a bit for every one of its words.
        //     Thus escaped objects are runs of marks, where the first bit is the mark, the second is the escape bit and
        //     the bits of the reference fields are the "exposed" bits. (see SetEscapedExtent, SkipEscapedThreadLocal)
        //
        // we will overlap the map and the header for simplicity of map operations.
        // it is ok because the first BITMAP_START elements of the map cover the header/map itself and thus will not be used.
        // +1 to include End(), it will always be 0, but it is convenient to make it legal map index.
        //
        // The map is not volatile - nearly always one thread has the map of a region to itself:
        //  - in a region that is escape tracked, the owning thread: the write barrier, escaping and thread-local GC.
        //    Concurrent marking does not mark in such region (see MaybeEscapeTrackingAcquire) and a blocking GC has
        //    the owner suspended. The map changes hands through the owner tag and the stale marks flag - the map is
        //    cleared before the tag is cleared (see StopEscapeTracking), or, when the barrier stops tracking, the flag
        //    is set before the tag is cleared and reset after the map is cleared (see ClearStaleEscapeMarks).
        //  - after marking is done, the thread that relocates, updates or sweeps the region. It took the region from a queue
        //    and nothing is marked until all regions are swept.
        // While the global GC marks, the map of a region that is not escape tracked is shared - many threads set marks
        // at once (see SetMarkedAtomic) and look at the marks that others set. The code that can run at such time reads
        // the map with volatile loads: IsMarkedAtomic, FindMarkedObjectFrom and SkipUnmarked that takes "upTo".
        // NB: the escape path stores to the map as volatile for another reason, see SetEscapedExtent.
        size_t m_bitmap[BITMAP_LENGTH + 1];

        // Header.(can be up to 72 size_t)
        struct
        {
            // just some thread-specific value that is easy to get.
            // TEB address could be used on Windows, for example
            size_t m_ownerThreadTag;
            // NB: only the write barriers use this, see SatoriEscapeStub.
            EscapeFunc m_escapeFunc;
            int m_generation;
            // above fields are accessed from asm helpers
            // NB: the write barrier reads this cache line on nearly every reference store, and concurrent marking
            //     reads it for every child. Keep it free of frequently written fields, even though there is room
            //     after m_generation. (e.g. m_unfinishedAllocationCount, which is updated with interlocked operations
            //     while allocating in shared regions, would cause false sharing here)

            // the following fields change rarely or not at all.

            // Non-zero on regions selected for incremental relocation, while references to them are being recorded.
            // The value is 1 + the index in the recycler's list of candidates.
            // Read by the marker for every reference, so it shares the cache line with the generation.
            // Written only when candidates are selected and when recording ends.
            uint16_t m_relocationCandidateIndex;
            size_t m_end;
            SatoriPage* m_containingPage;

            ReuseLevel m_reusableFor;
            // escape tracking was stopped by the barrier and the mark bitmap still has escape bits.
            // concurrent marking must treat the region as escape tracking until the owner clears the marks.
            // NB: MaybeEscapeTrackingAcquire reads this, m_reusableFor and m_ownerThreadTag for every child that
            //     concurrent marking looks at. Keep them in the same cache line. (this one fits in the padding)
            //     It changes when escape tracking stops, together with m_ownerThreadTag.
            bool m_staleEscapeMarks;

            SatoriRegion** m_allocatingOwnerAttachmentPoint;
            SatoriWorkChunk* m_gen2Objects;

            // ===== 64 bytes boundary

            // Active allocation may happen in the following range.
            // The range may not be parseable as sequence of objects
            // The range is in terms of objects, there is embedded off-by-one error for syncblocks.
            size_t m_allocStart;
            size_t m_allocEnd;
            // While allocating, [m_allocStart, m_allocZeroedEnd) is known to contain zeroes
            // in addition to everything above m_used. Allocations do not need to zero that again.
            size_t m_allocZeroedEnd;

            // dirty and comitted watermarks
            size_t m_used;
            size_t m_committed;

            // counting escaped objects
            // when size goes too high, we stop escaping and do not do local GC.
            int32_t m_escapedSize;
            // misc uses in thread-local regions
            int32_t m_markStack;
            // alloc bytes at last threadlocal collect
            size_t m_allocBytesAtCollect;

            SatoriWorkChunk* m_finalizableTrackers;
            int m_finalizableTrackersLock;

            uint32_t m_sweepsSinceLastAllocation;
            // Bit N is set when free list N is not empty.
            uint16_t m_nonEmptyFreeLists;
            // Bytes of the live objects of types with finalizers, as PreSweep found them. Valid while the region is preswept.
            uint32_t m_preSweptFinalizableBytes;

            // ===== 128  bytes boundary
            SatoriRegion* m_prev;
            SatoriRegion* m_next;
            SatoriQueue<SatoriRegion>* m_containingQueue;

            size_t m_occupancy;
            size_t m_demotedOccupancy;
            // The occupancy as of the last count of the live objects: a sweep, a thread-local GC, or relocation into the region.
            // (see NoteDeadBytes)
            size_t m_sweptOccupancy;
            // End of the current allocation window (<= m_allocEnd) when escape-tracking.
            size_t m_tlgcAllocEnd;
            // Upper bound on the end of all non-free objects in the region, bounds thread-local bitmap and index scans.
            size_t m_maxParseableEnd;
            // Bytes in [FirstObject(), m_maxParseableEnd) not in >= MinZeroInitSize() free spans after the last collect.
            size_t m_unusableInPrefix;
            // Usable capacity at the start of the current accounting period for the gen1 budget - when the region
            // was attached to an allocating owner, or when the owner resumed allocating after a GC.
            // (see TakeBudgetCharge)
            size_t m_usableAtAttach;
            // The owner's alloc bytes at the start of the current accounting period. (see IsTlgcProductive)
            size_t m_allocBytesAtAttach;
            // Extra per-object information of a thread-local GC in progress, null otherwise.
            // The layout is the same as in the mark bitmap - a bit for every size_t, but the storage is owned
            // by the running ThreadLocalCollect. It has bits for the objects that are marked and not escaped:
            //  - the last word of the object, thus the size of the object can be found without reading the object
            //  - the first word of the object, if the stack pins it
            // An object is at least 3 words, so these are different words and, other than that, there are
            // no bits inside of such objects. Escaped objects are marked before the thread-local GC starts and are not in here.
            // NB: when compaction clears the mark of an object that moves, it removes the last word of the object from here as well.
            //     The old copy is ahead of the sweep, where a leftover bit could be taken for the end of an object that follows
            //     escaped objects. (see SkipEscapedThreadLocal)
            //     An object that stays is unmarked when the sweep gets to it, one by one or a run at a time, and keeps its bit.
            //     Nothing looks at what is behind the sweep.
            size_t* m_localBitmap;
            uint32_t m_escapedSizeAtCollect;
            uint32_t m_lastStackSlots;
            int32_t m_objCount;
            // The number of survivors that are not escaped (they are marked, updated and copied by every
            // thread-local collection) as of the last collection. The rest of m_objCount is escaped or pinned.
            uint32_t m_movableCountAtCollect;

            int32_t m_unfinishedAllocationCount;

            // The region may contain pinned object heap objects. Allocating one sets this.
            // Sweeping recomputes it from the objects that survived, so it is exact after sweeping.
            bool m_hasPinnedObjects;
            bool m_hasFinalizables;
            bool m_hasPendingFinalizables;
            bool m_doNotSweep;
            bool m_isPreSwept;
            bool m_isRelocated;

            bool m_acceptedPromotedObjects;
            bool m_acceptedRelocatedFinalizables;
            bool m_individuallyPromoted;
            bool m_hasUnmarkedDemotedObjects;
            // A GC took the region while it stayed attached to an allocating owner.
            // The owner starts a new accounting period when it resumes allocating. (see RebaselineUsableIfStale)
            bool m_usableBaselineStale;
            // TODO: VS can fold with m_doNotSweep?
            bool m_hasMarksSet;
            // Marking found an object in the region pinned by a root. Sweeping clears it.
            bool m_pinnedByMark;
            // m_pinnedByMark as of the most recent marking of the region. Survives sweeping.
            // Handles often pin an object for its lifetime, while stack pins are brief.
            // Incremental relocation takes this as a sign that the region is likely pinned again.
            bool m_wasPinnedByMark;

            // The free space of a region fits in uint32_t. (it is smaller than size_t, so that all the buckets fit in the header)
            uint32_t m_freeListCapacities[Satori::FREELIST_COUNT];
            SatoriFreeListObject* m_freeLists[Satori::FREELIST_COUNT];
            SatoriFreeListObject* m_freeListTails[Satori::FREELIST_COUNT];
        };
    };

    volatile int m_index[Satori::INDEX_LENGTH + 2];

    size_t m_syncBlock;
    SatoriObject m_firstObject;

private:
    static size_t CurrentStackDepth();
    bool TryDecommitFrom(size_t decommitStart);
    size_t ComputeTlgcWindow();
    size_t ComputeTlgcAllocEnd(size_t minAllocSize, size_t allocBytes);
    size_t ParseableBitmapLimit();

    template <bool isConservative>
    static void MarkFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags);

    template <bool isConservative>
    static void UpdateFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags);

    // These are in SatoriEscape.cpp.
    static void EscapeFn(SatoriObject** dst, SatoriObject* src, SatoriRegion* region);
    NOINLINE void EscapeReachable(SatoriObject* o);

    bool ThreadLocalMark(ThreadLocalRootCache* rootCache, size_t* localStorage);
    void ThreadLocalPropagateMarks(size_t maxSurv, size_t maxCount, size_t maxPointerBytes, size_t& pointerBytes);
    size_t ThreadLocalPlan(ThreadLocalStayRuns* stayRuns);
    void ThreadLocalUpdatePointers(ThreadLocalRootCache* rootCache);
    void ThreadLocalCompact(size_t denseEnd, ThreadLocalStayRuns* stayRuns);
    void ThreadLocalPendFinalizables();
    size_t FindUnmovableThreadLocal(size_t from, size_t to, bool includePinned);
    size_t SkipDenseThreadLocal(size_t from, int32_t* objCount, size_t* searchFrom);
    void ClearMarksOfDenseThreadLocal(size_t from, size_t to, size_t* searchFrom);
    size_t SkipEscapedThreadLocal(size_t from, size_t* nextMarked);
    size_t MarkedSizeThreadLocal(SatoriObject* o, size_t* searchFrom);
    bool StartsObjectAtEndOfRunThreadLocal(size_t lastBit, size_t* nextMark);
#ifdef _DEBUG
    void VerifyLocalBitmap();
    void VerifyIndexThreadLocal();
    bool IsAllMarked(size_t first, size_t length);
#endif

    bool PushToMarkStackIfHasPointers(SatoriObject* obj);
    SatoriObject* PopFromMarkStack();
    SatoriObject* ObjectForMarkBit(size_t bitmapIndex, int offset);
    void CompactFinalizableTrackers();

    enum MarkOffset: int
    {
        Marked,
        Escaped,
    };

    // These use the bitmap as ordinary memory.
    // Only for the code that has the bitmap of the region to itself. (see m_bitmap)
    bool IsMarked(SatoriObject* o);
    void SetMarked(SatoriObject* o);
    void ClearMarked(SatoriObject* o);
    bool CheckAndClearMarked(SatoriObject* o);
    // These are for use while the global GC marks, when other threads may be setting marks in the region:
    // the mark is read with a volatile load and set with an interlocked operation. (see m_bitmap)
    bool IsMarkedAtomic(SatoriObject* o);
    void SetMarkedAtomic(SatoriObject* o);
    // Sets the mark like SetMarkedAtomic. Returns true if this call set it, false if it was set already.
    // When threads race to mark an object, only one of them wins and needs to trace it.
    // Telling that costs more than SetMarkedAtomic when marking waits on memory (~3% of marking a large random graph),
    // so this is only for where each object must be seen once.
    bool TrySetMarkedAtomic(SatoriObject* o);

    bool IsPinnedLocal(SatoriObject* o);
    void SetPinnedLocal(SatoriObject* o);
    void SetEndLocal(SatoriObject* o, size_t size);
    void ClearEndLocal(SatoriObject* o, size_t size);
    size_t AddSurvivorLocal(SatoriObject* o);
    size_t SizeLocal(SatoriObject* o);
    bool IsEscaped(SatoriObject* o);
    void SetEscaped(SatoriObject* o);
    void SetEscapedExtent(SatoriObject* o, size_t size);
    bool IsEscapedOrPinned(SatoriObject* o);

    bool ValidateIndexEmpty();

    template <bool updatePointers, bool individuallyPromoted, bool isEscapeTracking>
    bool Sweep();
};

#endif
