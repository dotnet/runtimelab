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
// SatoriRecycler.h
//

#ifndef __SATORI_RECYCLER_H__
#define __SATORI_RECYCLER_H__

#include "common.h"
#include "../gc.h"
#include "SatoriRegionQueue.h"
#include "SatoriWorkList.h"
#include "gcenv.os.h"
#include "SatoriTrimmer.h"

class SatoriHeap;
class SatoriTrimmer;
class SatoriRegion;
class MarkContext;

// A candidate for incremental relocation, with what selection needs to know about it.
struct SatoriIncrEntry
{
    SatoriRegion* m_region;
    size_t m_key;
    uint32_t m_objCount;
    uint32_t m_occupancy;
};

// What selection of incremental relocation candidates takes from a Gen2 region.
struct SatoriIncrRegionInfo
{
    size_t m_occupancy;
    bool m_isSource;
    bool m_isTarget;
    int m_bucket;
    size_t m_gain;
    SatoriIncrEntry m_source;
};

struct LastRecordedGcInfo
{
    size_t m_index;
    size_t m_pauseDurations[2];
    uint32_t m_pausePercentage;
    uint8_t m_condemnedGeneration;
    bool m_compaction;
    bool m_concurrent;
};

class SatoriRecycler
{
    friend class MarkContext;

public:
    // Toggling the barrier to concurrent involves a process-wide fence, which is expensive.
    // Only the thread that claims BARRIER_STATE_SWITCHING does it, the rest just leave and
    // come back later, since they may not mark until the barrier is concurrent.
    //
    // NB: except for SWITCHING, which is internal to the GC, the values match what is
    //     published to the barriers in the g_write_watch_table slot.
    //     (see: ToggleWriteBarrier)
    static const int BARRIER_STATE_NOT_CONCURRENT = 0;
    static const int BARRIER_STATE_CONCURRENT = 1;
    // Not concurrent and the next GC is a full GC, thus cards are not needed.
    static const int BARRIER_STATE_SKIPPING_CARDS = 2;
    // Transient, while a thread is toggling the barrier. The published barrier may already
    // be concurrent before the toggle's process-wide fence completes.
    static const int BARRIER_STATE_SWITCHING = 3;

#if _DEBUG
    // a conservative marker runs only while the trimmer cannot free regions.
    void AssertTrimmerInactiveForMarker();
#endif

    bool Initialize(SatoriHeap* heap);
    void StartTrimmer();

    void AddEphemeralRegion(SatoriRegion* region);
    void AddTenuredRegion(SatoriRegion* region);

    size_t GetNowMillis();
    size_t GetNowUsecs();

    int GetLatencyMode()
    {
        return m_latencyMode;
    }

    void SetLatencyMode(int mode)
    {
        _ASSERTE(mode >= 0 && mode <= 3);
        m_latencyMode = mode;
    }

    bool IsLowLatencyMode()
    {
        return m_latencyMode >= 2; // pause_low_latency, pause_sustained_low_latency
    }

    // A forced collection ends a no-GC region first, unless endsNoGcRegion is false. Then it does not collect while a region blocks
    // collections or while one starts or ends, and no region starts until it has collected. (see StartNoGcRegion)
    void Collect(int generation, bool force, bool blocking, bool compact = false, bool aggressive = false, bool endsNoGcRegion = true);
    void CollectBeforeOutOfMemory(size_t trimCount);
    int GetCondemnedGeneration();
    int GetRootScanTicket();
    size_t IncrementGen0Count();
    int64_t GetCollectionCount(int gen);

    // Returns true if it started a concurrent GC. A blocking GC that it starts is done when it returns.
    // gen1Trigger is the allocation at which the budget starts a GC, as the caller compared it, or SIZE_MAX to read it here.
    bool TryStartGC(int generation, gc_reason reason, size_t gen1Trigger = SIZE_MAX);
    bool HelpOnce(bool waitForGC = false);
    void MaybeTriggerGC(gc_reason reason, bool checkMemory = true);
    void CheckMemoryBeforeAlloc(size_t allocSize);
    bool IsMemoryCheckDue(size_t allocSize);

    // A new limit moves the reserve, so the next allocation reads the memory status again. (see CheckMemoryBeforeAlloc)
    // The count tells a read of the status that started before the change not to put the check off. (see CheckAvailableMemory)
    // The caller has set the new limit, and the count goes up after it and before the check is due: the increment is interlocked,
    // and the store that makes the check due is a release. The read of the status fences between its store and the count.
    void InvalidateMemoryCheck()
    {
        Interlocked::Increment(&m_memoryLimitChanges);
        VolatileStore(&m_memoryCheckAt, (size_t)0);
    }

    // how many GCs have released all free memory (see BlockingCollectImpl)
    // NB: what reads the count only compares it, and a GC counts while the world is stopped. The count publishes nothing.
    size_t GetTrimCount()
    {
        return VolatileLoadWithoutBarrier(&m_trimCount);
    }

    bool IsBlockingPhase();
    bool IsIncrementalRelocationPause();
    void WaitForTrimmerToStop();

    // No-GC regions. (see StartNoGcRegion)
    int StartNoGcRegion(uint64_t totalSize, bool lohSizeKnown, uint64_t lohSize, bool disallowFullBlockingGC, uint64_t physicalLimit);
    int EndNoGcRegion();
    enable_no_gc_region_callback_status EnableNoGcRegionCallback(NoGCRegionCallbackFinalizerWorkItem* callback, uint64_t callbackThreshold);
    // The work items for the finalizer thread, such as the callbacks of no-GC regions. The caller owns them.
    FinalizerWorkItem* TakeFinalizerWork();

    // Filters and hints, with no ordering. (volatile reads) Where an acquire is needed, the caller loads the state itself.
    bool NoGcBlocksCollections()
    {
        return BlocksCollections(m_noGcState);
    }

    bool IsNoGcRegionActive()
    {
        return m_noGcState == NOGC_ACTIVE;
    }

    // The sequence of the active region, or 0. Tags of charged allocation contexts compare with this.
    // m_noGcSequence changes only during the activation pause, while cooperative callers and thread detach cannot run, and RestartEE publishes it.
    FORCEINLINE uint64_t ActiveNoGcSequence()
    {
        return m_noGcState == NOGC_ACTIVE ? m_noGcSequence : 0;
    }

    FORCEINLINE bool NeedsNoGcAllowanceCheck(size_t size, bool isLarge)
    {
        return m_noGcState == NOGC_ACTIVE &&
            (isLarge ? m_noGcLargeRemaining : m_noGcSmallRemaining) < (int64_t)size;
    }

    // At the entry of an allocation slow path, before it may trigger a GC or poll for suspension, so it is a GC-safe point.
    // A hint: OnNoGcAllowanceExhausted checks again under the lock.
    FORCEINLINE void CheckNoGcAllowance(size_t size, bool isLarge)
    {
        if (NeedsNoGcAllowanceCheck(size, isLarge))
        {
            OnNoGcAllowanceExhausted(size, isLarge);
        }
    }

    // Charges an object by its size. Lock-free. Concurrent threads may each pass the entry check and overshoot by an object;
    // the next slow-path entry anywhere or EndNoGcRegion sees that.
    // No ordering is needed: nothing between the check of the state and the charge polls, so a region cannot end and another
    // one start in between. (see StartNoGcRegion)
    FORCEINLINE void ChargeNoGcAllowance(size_t bytes, bool isLarge)
    {
        if (m_noGcState == NOGC_ACTIVE)
        {
            Interlocked::ExchangeAdd64(isLarge ? &m_noGcLargeRemaining : &m_noGcSmallRemaining, -(int64_t)bytes);
        }
    }

    // A refill of a small allocation context is charged in full, before its bytes are allocated. It takes the `needed` bytes of the object
    // that asks for it, and beyond those only what the slack pool has. So the bytes that are charged but not allocated yet, in all contexts,
    // never exceed the slack of the small allowance, and a negative small balance means that more was allocated than requested.
    // Returns what it took from the pool, at most `optional`. Racing takes may get less, never more. (see StartNoGcRegion)
    FORCEINLINE size_t TakeNoGcSmallSlack(size_t optional, size_t needed)
    {
        // A refill also takes no more than the small allowance has left, so the allowance is used up before the bytes
        // beyond the objects are.
        int64_t left = m_noGcSmallRemaining - (int64_t)needed;
        int64_t pool = m_noGcSmallSlack;
        if (left <= 0 || pool <= 0)
        {
            return 0;
        }

        size_t want = ALIGN_DOWN(min(optional, min((size_t)left, (size_t)pool)), Satori::OBJECT_ALIGNMENT);
        if (want == 0)
        {
            return 0;
        }

        int64_t after = Interlocked::ExchangeAdd64(&m_noGcSmallSlack, -(int64_t)want) - (int64_t)want;
        if (after >= 0)
        {
            return want;
        }

        // the pool and all takes are multiples of OBJECT_ALIGNMENT
        size_t shortfall = min(want, (size_t)-after);
        Interlocked::ExchangeAdd64(&m_noGcSmallSlack, (int64_t)shortfall);
        return want - shortfall;
    }

    // Charges a refill to region `seq`. Returns false if that region is no longer active; the refill is not charged then.
    FORCEINLINE bool ChargeNoGcSmallRefill(size_t bytes, uint64_t seq)
    {
        if (ActiveNoGcSequence() != seq)
        {
            return false;
        }

        Interlocked::ExchangeAdd64(&m_noGcSmallRemaining, -(int64_t)bytes);
        return true;
    }

    // A small allocation context that region `seq` charged is closed, or the object that asked for its last refill covers it.
    // The bytes that were not allocated go back to the allowance, and the bytes taken from the slack pool go back to the pool.
    FORCEINLINE void RefundNoGcSmallAllowance(size_t unused, size_t slack, uint64_t seq)
    {
        if (ActiveNoGcSequence() == seq)
        {
            if (unused != 0)
            {
                Interlocked::ExchangeAdd64(&m_noGcSmallRemaining, (int64_t)unused);
            }

            if (slack != 0)
            {
                Interlocked::ExchangeAdd64(&m_noGcSmallSlack, (int64_t)slack);
            }
        }
    }

    bool ShouldDoConcurrent(int generation);
    void ConcurrentWorkerFn();
    void ShutDown();

    // Full GC notifications. (see SatoriFullGCNotification.cpp)
    bool RegisterForFullGCNotification(uint32_t gen2Percentage, uint32_t lohPercentage);
    bool CancelFullGCNotification();
    int WaitForFullGCApproach(int millisecondsTimeout);
    int WaitForFullGCComplete(int millisecondsTimeout);

    void BlockingMarkForConcurrentImpl();
    bool BlockingMarkForConcurrent(int* pPriority);
    void MaybeAskForHelp();

    SatoriRegion* TryGetReusable(size_t minFree);
    SatoriRegion* TryGetReusableForLarge(size_t minFree);
    // Whether `queue` is a queue of reusable regions. Compares addresses only, so it can be given any pointer. (see TryTakeReusableNext)
    bool IsReusableQueue(SatoriQueue<SatoriRegion>* queue);

    // Whether a thread is in a scan of stacks that looks candidate pointers up in the region map. Checked builds only.
    // No region may be freed into the free granules meanwhile. (see SatoriAllocator::FreeToBitmap)
#if _DEBUG
    bool IsConservativeScanInProgress()
    {
        return m_conservativeScans != 0;
    }
#endif

    void RecordOccupancy(int generation, size_t size);
    void RecordDemotedOccupancy(ptrdiff_t demotedOccupancy);
    void UpdateGenerationOccupancies();
    size_t GetTotalOccupancy();
    // How much free committed memory the trimmer keeps: what the coming GC cycles are expected to take, see SatoriTrimmer::Loop,
    // and at least heldFree, what brings the heap back to a peak that it had in use recently.
    // underPressure is set when the memory is too low for the expected cycles, and the budget is then what is available.
    size_t GetTrimBudget(size_t heldFree, bool& underPressure);
    // The most memory that the heap had in use at the GCs since the last call. (see NoteInUse)
    size_t TakeInUsePeak();
    size_t GetOccupancy(int i);
    size_t GetGcStartMillis(int generation);
    size_t GetGcDurationMillis(int generation);
    size_t GetGcAccumulatingDurationMillis(int generation);

    int64_t GlobalGcIndex();

    SatoriWorkChunk* TakeObjectRange(SatoriWorkChunk* chunk, SatoriObject*& o, size_t& start, size_t& end, size_t scanSize);
    void ScheduleMarkAsChildRanges(SatoriObject* o);
    bool ScheduleUpdateAsChildRanges(SatoriObject* o);

    inline bool IsBarrierConcurrent(bool includeSwitching = false)
    {
        // Markers must wait for the toggle; writers must conservatively dirty cards during it.
        int barrierState = m_barrierState;
        return barrierState == BARRIER_STATE_CONCURRENT ||
            (includeSwitching && barrierState == BARRIER_STATE_SWITCHING);
    }

    // Tells if the barrier needs to deal with cards.
    // Cards are not needed when the next GC is a full GC - it will not use the remembered set.
    // However, concurrent marking needs cards regardless, so that the writes that happen
    // while marking are not missed.
    // NB: both conditions are folded into the barrier state, which is updated atomically,
    //     so that they could not be observed in an inconsistent combination.
    inline bool CardsAreNeeded()
    {
        return m_barrierState != BARRIER_STATE_SKIPPING_CARDS;
    }

    inline bool IsNextGcFullGc()
    {
        return m_nextGcIsFullGc;
    }

    inline int GetPercentTimeInGcSinceLastGc()
    {
        return m_percentTimeInGcSinceLastGc;
    }

    LastRecordedGcInfo* GetLastGcInfo(gc_kind kind)
    {
        if (kind == gc_kind_ephemeral)
            return &m_lastEphemeralGcInfo;

        if (kind == gc_kind_full_blocking)
            return &m_lastTenuredGcInfo; // no concept of background GC, every GC has blocking part.

        if (kind == gc_kind_background)
            return GetLastGcInfo(gc_kind_any); // no concept of background GC, cant have 2 GCs at a time.

        // if (kind == gc_kind_any)
        return m_lastTenuredGcInfo.m_index > m_lastEphemeralGcInfo.m_index ?
            &m_lastTenuredGcInfo :
            &m_lastEphemeralGcInfo;
    };

    // Two scenarios when worker threads should rather suspend thancontinue helping/pacing
    bool AppThreadsShouldSuspend()
    {
        return m_gcState == GC_STATE_BLOCKING ||
            m_ccStackMarkState == CC_MARK_STATE_SUSPENDING_EE;
    }

private:
    SatoriHeap* m_heap;

    int m_rootScanTicket;
    uint8_t m_cardScanTicket;

    SatoriShardedWorkList* m_workList;
    SatoriTrimmer m_trimmer;

    // regions owned by recycler
    SatoriShardedRegionQueue* m_ephemeralRegions;
    SatoriShardedRegionQueue* m_ephemeralFinalizationTrackingRegions;
    SatoriShardedRegionQueue* m_ephemeralWithUnmarkedDemoted;

    SatoriShardedRegionQueue* m_tenuredRegions;
    SatoriShardedRegionQueue* m_tenuredFinalizationTrackingRegions;

    // temporary store while processing finalizables
    SatoriShardedRegionQueue* m_finalizationPendingRegions;

    // temporary store for planning and relocating
    SatoriShardedRegionQueue* m_stayingRegions;
    SatoriShardedRegionQueue* m_relocatingRegions;
    SatoriShardedRegionQueue* m_relocationTargets[Satori::FREELIST_COUNT];
    SatoriShardedRegionQueue* m_relocatedRegions;
    SatoriRegionQueue m_relocatedToHigherGenRegions;

    // store regions for concurrent sweep
    SatoriShardedRegionQueue* m_deferredSweepRegions;
    // the handles that eager finalization left to destroy after the pause (see DeferHandleDestroy)
    SatoriWorkList m_deferredHandleFrees;

    // regions that could be reused for Gen1
    SatoriShardedRegionQueue* m_reusableRegions;
    SatoriShardedRegionQueue* m_reusableRegionsAlternate;

    static const int GC_STATE_NONE = 0;
    static const int GC_STATE_CONCURRENT = 1;
    static const int GC_STATE_BLOCKING = 2;
    static const int GC_STATE_BLOCKED = 3;

    volatile int m_gcState;

    // ---- no-GC regions ---- (see StartNoGcRegion)
    //
    // The state changes only under m_noGcLock, with Interlocked::Exchange. ENTERING and ENDING exist only while the lock is held,
    // so a holder of the lock sees only NONE, ACTIVE or ENDED_EARLY.
    // No collection, global or thread-local, runs while the state is ACTIVE or ENDING, or while it is ENTERING after the
    // confirmation pause of StartNoGcRegion. Then m_gcState is GC_STATE_NONE.
    //
    // No region, or it has ended and EndNoGcRegion has been called.
    static const int NOGC_NONE = 0;
    // Collections are blocked; the allowance is not armed yet. Collections admitted earlier drain first.
    static const int NOGC_ENTERING = 1;
    // Collections are blocked; allocations are charged to the allowances.
    static const int NOGC_ACTIVE = 2;
    // Collections are blocked; allocations are not charged. (the region is being torn down)
    static const int NOGC_ENDING = 3;
    // Collections are allowed. EndNoGcRegion reports m_noGcEndStatus, once.
    static const int NOGC_ENDED_EARLY = 4;

    static bool BlocksCollections(int noGcState)
    {
        return noGcState >= NOGC_ENTERING && noGcState <= NOGC_ENDING;
    }

    volatile int m_noGcState;
    // The holder may be running or waiting for a collection, or suspending the runtime, so cooperative threads must not
    // block on it. (see EnterNoGcLockCooperative) Nothing that runs while the runtime is suspended may take it.
    // Lock order: this lock before the locks of the allocator and of the queues.
    SatoriLock m_noGcLock;
    // under m_noGcLock
    uint64_t m_noGcSequence;
    int m_noGcEndStatus;
    int64_t m_noGcSmallAllowance;
    int64_t m_noGcLargeAllowance;
    int64_t m_noGcSmallWithheld;
    int64_t m_noGcLargeWithheld;
    NoGCRegionCallbackFinalizerWorkItem* m_noGcCallback;

    // the work items for the finalizer thread (see ScheduleFinalizerWork)
    FinalizerWorkItem* volatile m_finalizerWork;

    // Requests name the earliest GC-start sequence that may satisfy them.
    struct CollectionRequest
    {
        size_t m_requested;
        size_t m_started;
        size_t m_completed;
    };

    CollectionRequest m_compactionRequests[2];
    CollectionRequest m_trimRequest;
    CollectionRequest m_blockingRequests[2];
    size_t m_gcStartSequence;

    static const int CC_MARK_STATE_NONE = 0;
    static const int CC_MARK_STATE_SUSPENDING_EE = 1;
    static const int CC_MARK_STATE_MARKING = 2;
    static const int CC_MARK_STATE_DONE = 3;

    static const int CC_CLEAN_STATE_NOT_READY = 0;
    static const int CC_CLEAN_STATE_WAIT_FOR_HELPERS = 1;
    static const int CC_CLEAN_STATE_SETTING_UP = 2;
    static const int CC_CLEAN_STATE_CLEANING = 3;
    static const int CC_CLEAN_STATE_DONE = 4;

    // the rounds of marking through dependent handles, which follow the concurrent cleaning
    static const int CC_DH_STATE_IDLE = 0;
    static const int CC_DH_STATE_SCANNING = 1;
    static const int CC_DH_STATE_DONE = 2;
    // how many rounds a concurrent GC may do before its blocking phase (see MarkDependentHandlesConcurrent)
    static const int CC_DH_ROUNDS = 4;

    volatile int m_ccStackMarkState;
    volatile int m_ccStackMarkingThreadsNum;

#if _DEBUG
    // The threads that scan stacks with a conservative marker now. (see IsConservativeScanInProgress)
    volatile int32_t m_conservativeScans;
#endif

    // Counts a thread that scans stacks with a conservative marker while it is in scope, in Checked builds only.
    class ConservativeScanScope
    {
    public:
#if _DEBUG
        ConservativeScanScope(SatoriRecycler* recycler) : m_recycler(recycler)
        {
            Interlocked::Increment(&recycler->m_conservativeScans);
        }

        ~ConservativeScanScope()
        {
            Interlocked::Decrement(&m_recycler->m_conservativeScans);
        }

    private:
        SatoriRecycler* m_recycler;
#else
        ConservativeScanScope(SatoriRecycler*)
        {
        }
#endif
    };

    // threads filtering m_reusableRegions or taking gen0 candidates out of the reusable queues concurrently
    // (see TryTakeGen0CandidateForMarking). prep waits for these to leave before it may swap the queues.
    volatile int m_reusableFilterThreadsNum;

    volatile int m_ccHelpersNum;

    // The start sequence of the GC whose concurrent phase a worker polls for more work and for the completion, or 0.
    // (see ConcurrentWorkerFn)
    volatile size_t m_ccPollingGc;

    int m_syncBlockCacheScanDone;

    int m_condemnedGeneration;

    bool m_concurrentCardsDone;
    bool m_concurrentHandlesDone;
    volatile int m_concurrentCleaningState;

    // the rounds of marking through dependent handles (see MarkDependentHandlesConcurrent)
    volatile int m_ccDhState;
    // the next partition to scan in the current round, and the partitions scanned in it
    volatile int m_ccDhNext;
    volatile int m_ccDhFinished;
    int m_ccDhRound;
    // the secondaries that the current round marked
    volatile int64_t m_ccDhMarked;

    bool m_isRelocating;
    // the current GC accepted a compaction request, see TryStartGC
    bool m_forceCompact;
    // the current GC accepted a trim request, see TryStartGC
    bool m_forceTrim;
    bool m_forceBlocking;
    // the current GC was forced by GC.Collect or the like, see TryStartGC
    bool m_isInduced;
    volatile int m_latencyMode;
    bool m_promoteAllRegions;
    volatile int m_barrierState;

    int m_prevCondemnedGeneration;

    int64_t m_gcCount[3];
    int64_t m_compactingGcCount[3];

    int64_t m_gcStartMillis[3];
    int64_t m_gcDurationUsecs[3];
    int64_t m_gcAccmulatingDurationUsecs[3];
    // when the current blocking GC finished its work. The reported pause ends there (see BlockingCollectImpl).
    int64_t m_blockingWorkEndTicks;

    int64_t m_totalTimeAtLastGcEnd;
    int m_percentTimeInGcSinceLastGc;

    size_t m_gen1Budget;
    // the allocation at which the budget would start a GC, as of when the current GC started (see TryStartGC and Plan)
    size_t m_prevGen1Budget;
    size_t m_gen1OverrunPerCycle;
    // When memory is low, the budget grows with the free space that the sweeping parks, and a GC starts this much
    // before the budget runs out. (see AdjustHeuristics and Gen1BudgetAtTrigger)
    size_t m_lowMemoryOverrun;
    // what the allocations took between the last two GCs, which the last GC collected (see Plan)
    size_t m_lastAllocatedInCycle;
    // When memory is low and the full GCs find little garbage that a gen1 GC would not, the GCs are not forced to be full GCs.
    // The full GCs that found little are counted, and so many of them in a row switch to gen1 GCs. (see AdjustHeuristics)
    bool m_lowMemoryGen1;
    int m_lowMemoryUnproductiveFullGcs;
    int m_lowMemoryUnproductiveFullGcsToSwitch;
    // the commit at which the heap gets to the reserve, as of the switch to gen1 GCs, or of the last full GC since
    size_t m_lowMemoryGen1Committed;
    // what was available above the reserve at the last GC, not counting the free committed memory (see AdjustHeuristics)
    size_t m_availableMemory;
    // less than the margin was left above the reserve at the last GC, counting the free committed memory (see AdjustHeuristics)
    bool m_isMemoryLow;
    // what the heap had committed after the last GC that released all free memory, and the count of such GCs
    size_t m_committedAfterTrim;
    size_t m_trimCount;
    // the commit count at which CheckMemoryBeforeAlloc reads the memory status again, and the claim of the thread that does
    size_t m_memoryCheckAt;
    int m_memoryCheckBusy;
    // how many times the limit has changed (see InvalidateMemoryCheck)
    size_t m_memoryLimitChanges;
    // the committed free space in the reusable regions that the current GC drained, counted only when memory is low
    size_t m_reusableCommittedBytes;
    size_t m_totalLimit;

    // Full GC notifications. (see SatoriFullGCNotification.cpp)
    // the registered maxGenerationThreshold, 1..99, or 0 when nobody is registered
    uint32_t m_fgnPercent;
    // an approach was signaled and its Gen2 has not completed yet
    bool m_fgnApproachPending;
    SatoriLock m_fgnLock;
    GCEvent m_fgnApproachEvent;
    GCEvent m_fgnCompleteEvent;

    // how much more free space may be parked in reusable regions. set in Plan once the gen1
    // budget and cycle allocations are known, and spent as regions are parked. 0 stops parking any more.
    int m_reusableTargetPercent;
    int64_t m_reusableLimit;
    // what Plan set m_reusableLimit to, and the allocation that it expects until the next GC. (see GetTrimBudget)
    int64_t m_reusableLimitAtPlan;
    size_t m_expectedGen1;
    bool m_nextGcIsFullGc;
    // the most memory that the heap had in use at the GCs since the trimmer took it. (see NoteInUse)
    size_t m_inUsePeak;

    size_t m_condemnedRegionsCount;
    size_t m_deferredSweepCount;
    // the chunks in m_deferredHandleFrees, and those that threads are destroying now
    size_t m_deferredHandleFreeCount;
    size_t m_gen1AddedSinceLastCollection;
    size_t m_gen2AddedSinceLastCollection;
    size_t m_gen1CountAtLastGen2;
    size_t m_gcNextTimeTarget;

    size_t m_occupancy[3];
    size_t m_occupancyAcc[3];
    size_t m_demotedOccupancyAcc;
    // gen0 + gen1 occupancy published by the last GC that did not promote all regions (see ShouldDoConcurrent)
    size_t m_ephemeralMarkingEstimate;
    bool m_occupancyReportingEnabled;

    size_t m_estimatedEphemeralReclaim;
    size_t m_estimatedTenuredReclaim;
    size_t m_promotionEstimate;
    // picks the shard for the next nursery region (see PushNurseryRegion)
    size_t m_nurseryShardCounter;
    // the next shard of m_reusableRegions for a GC thread to claim (see DrainReusableQueue)
    volatile int m_reusableDrainShard;

    int64_t m_osTicksPerMilli;
    int64_t m_osTicksPerMicro;
    int64_t m_timeStampTicksPerMilli;

    GCGate m_workerGate;

    // What is left of the allowances of a no-GC region. They may go negative. Every allocating thread writes them while a region
    // is active, so they are on a cache line of their own. (the next field starts a new line)
    DECLSPEC_ALIGN(Satori::WIDE_CACHE_GRANULARITY)
    volatile int64_t m_noGcSmallRemaining;
    volatile int64_t m_noGcLargeRemaining;
    // What small refills may take beyond the objects that ask for them. (see TakeNoGcSmallSlack)
    volatile int64_t m_noGcSmallSlack;

    // Worker pool coordination state packed into one cache-line-isolated 64-bit word so transitions
    // across counters and gate flags are atomic:
    //   bits  0..14: active workers (running m_activeWorkerFn; blocking phases wait for this to reach 0)
    //   bits 15..29: spinning workers (polling m_workerState; invites skip WakeOne while non-zero)
    //   bits 30..44: busy-inactive workers (spawning, poller yielding, or worker running the blocking stage)
    //   bits 45..59: total registered worker threads
    //   bit  60:     gate signaled (an invite is pending)
    //   bit  61:     worker woken (a wake is in flight on m_workerGate)
    DECLSPEC_ALIGN(Satori::WIDE_CACHE_GRANULARITY)
    volatile size_t m_workerState;

    DECLSPEC_ALIGN(Satori::WIDE_CACHE_GRANULARITY)
    void(SatoriRecycler::* volatile m_activeWorkerFn)();

    int64_t m_noWorkSince;

    LastRecordedGcInfo m_lastEphemeralGcInfo;
    LastRecordedGcInfo m_lastTenuredGcInfo;
    LastRecordedGcInfo* m_CurrentGcInfo;

    size_t m_startMillis;

    // ---- incremental relocation ----
    //
    // It is used only in low latency mode, which does not relocate regularly, since that costs in proportion to the heap.
    //
    // Before the concurrent marking of a gen2 GC starts, a few sparse regions are selected as relocation
    // sources (candidates), and a few regions with large free spans as targets.
    // While marking, the locations of all references to candidates are recorded.
    // If the candidates are still relocatable when marking is done, the blocking phase relocates only these
    // and updates only roots, recorded locations and the copies. Everything else stays and is swept later,
    // as if the GC did not relocate. Thus the cost is proportional to what we relocate, not to the heap size.
    // candidates are identified by indices 1..INCR_MAX_REGIONS, which must fit in m_relocationCandidateIndex (16 bits)
    // and in the top bits of a recorded location (see INCR_INDEX_SHIFT).
    static const int INCR_MAX_REGIONS = 1023;

    // The index of the candidate is kept in the top 10 bits of a recorded location (heap addresses use far fewer than 54 bits).
    // This lets us skip, without reading the location, references to candidates that end up not relocated.
    static const int INCR_INDEX_SHIFT = 54;
    static const size_t INCR_LOCATION_MASK = ((size_t)1 << INCR_INDEX_SHIFT) - 1;
    static_assert(SATORI_ADDRESS_SPACE_BITS <= INCR_INDEX_SHIFT, "heap addresses must not reach the bits of the index");
    static_assert(INCR_MAX_REGIONS < (1 << (64 - INCR_INDEX_SHIFT)), "the index must fit in the top bits");

    struct IncrCopyRange
    {
        SatoriRegion* m_region;
        size_t m_start;
        size_t m_end;
    };

    template <bool recording>
    class RefRecorder;

    // What a marking thread saw of a candidate: the references to it, the objects in it that the thread marked
    // and their bytes. An object is in one region, so the bytes fit 32 bits.
    struct IncrMarkCounts
    {
        int32_t m_refs;
        int32_t m_liveObjs;
        int32_t m_liveBytes;
    };

    // true from selection until planning. The marker records references to candidates while it is true.
    volatile bool m_incrRecording;
    bool m_isIncrementalRelocation;
    int m_incrSourceCount;
    int m_incrTargetCount;
    SatoriWorkList m_recordedRefs;
    volatile int64_t m_incrRecordedRefs;
    // why recording was given up, 0 if not (see INCR_ABANDON_*)
    volatile int m_incrAbandonReason;
    size_t m_incrMaxRecordedRefs;
    // Recorders publish what they have when they are done, and that is often just a few references.
    // Such leftovers are merged into this chunk, so that we do not use a chunk for a few references.
    SatoriLock m_incrSpillLock;
    SatoriWorkChunk* m_incrSpill;
    // the last chunk in the chain of recorded chunks
    SatoriWorkChunk* m_incrRecordedLast;
    volatile int m_incrCopyRangeCount;
    volatile int m_incrCopyRangeClaim;

    // Selection was done for this GC, even if nothing was selected. Planning then decides how to relocate.
    bool m_incrSelectionDone;
    size_t m_incrSelectedObjs;
    // the budget of the current GC in cost units, and what the kept candidates are estimated to cost.
    size_t m_incrUnitsBudget;
    size_t m_incrPlannedUnits;

    // The cost model, calibrated as we go: pause = fixed + perUnit * units.
    // The fixed part is updating roots, which is measured, and the overhead of a relocation, which is not
    // separable from the part per unit, so the two are fitted together. Units are estimated from objects, bytes and references.
    double m_incrRootsUs;
    double m_incrOverheadUs;
    double m_incrUsPerUnit;
    // decaying sums of the fit of the pause without roots (y, in microseconds) to units (x, in millions)
    double m_incrFitW;
    double m_incrFitX;
    double m_incrFitY;
    double m_incrFitXX;
    double m_incrFitXY;
    // references to candidates that are recorded, per object in candidates
    double m_incrRefsPerObj;
    // decaying sums of recorded references and of objects in candidates, over the last several selections.
    // (the ratio of one selection varies a lot)
    double m_incrRefsSum;
    double m_incrObjsSum;
    // Planning prices the candidates by what marking counted alive in them, and so the calibration is per counted unit.
    // Selection prices by what the last sweep saw, scaled by how much of that marking found alive,
    // which is learned from decaying sums of the counted and of the swept objects and bytes.
    double m_incrLiveObjsSum;
    double m_incrSweptObjsSum;
    double m_incrLiveBytesSum;
    double m_incrSweptBytesSum;
    double m_incrLiveObjsRatio;
    double m_incrLiveBytesRatio;
    int m_incrRootsSamples;
    // when nothing fits the budget, we relocate only occasionally, to see if that changed.
    int m_incrNoRoomCount;
    // measured parts of the current incremental relocation
    int64_t m_incrMeasuredTicks;
    size_t m_incrRootsStartTicks;
    volatile size_t m_incrRootsDoneTicks;

    // A target needs a free span that could take some of the relocated objects. (128K+, the top 4 buckets)
    static const int INCR_MIN_TARGET_BUCKET = Satori::FREELIST_COUNT - 4;
    static const int INCR_TARGET_BUCKETS = Satori::FREELIST_COUNT - INCR_MIN_TARGET_BUCKET;

    // A summary of what selection needs to know about Gen2 regions, made as they enter the tenured queues,
    // so that selection does not need to walk the queues.
    // Regions leave the tenured queues only in GCs that rebuild Gen2 (m_promoteAllRegions), and these start the summary over.
    // Otherwise the queues only grow, and so does the summary. Thus it is what a walk of the queues would find.
    //
    // It is updated in bursts - as the Gen2 regions are swept after a GC, by several threads at once.
    // A shared structure makes that a point of contention, so every processor updates a shard of its own.
    // Selection then merges the shards. Gen2 occupancy and the number of Gen2 regions are known from the recycler's
    // accumulators and the queues, which are reset and filled at the same points, so these are not in the summary.
    static const int INCR_MAX_SUMMARY_SHARDS = 64;
    static const int INCR_SHARD_TARGETS = 64;

    struct DECLSPEC_ALIGN(Satori::CACHE_LINE_GRANULARITY) IncrSummaryShard
    {
        // a spin lock - the critical section is a few moves in a small heap
        volatile int m_lock;
        // the best relocation sources, as a max-heap by key - the root is the worst one kept
        int m_sourceCount;
        // what the eligible regions would free (the backlog), and large regions, which do not count toward Gen2 space
        size_t m_eligibleGain;
        size_t m_largeRegions;
        // relocation targets, by their largest free bucket
        int m_targetCounts[INCR_TARGET_BUCKETS];
        SatoriIncrEntry m_sources[INCR_MAX_REGIONS];
        SatoriRegion* m_targets[INCR_TARGET_BUCKETS][INCR_SHARD_TARGETS];
    };

    // one shard per processor (up to INCR_MAX_SUMMARY_SHARDS), or null until low latency mode is first seen
    // or when incremental relocation is not enabled. (see IncrStartSummarizing)
    IncrSummaryShard* m_incrSummary;
    int m_incrSummaryShardCount;

    // Gen1 regions that could be sources, by shard as above. Rebuilt by every GC. (see IncrSummarizeGen1Region)
    struct DECLSPEC_ALIGN(Satori::CACHE_LINE_GRANULARITY) IncrSourceShard
    {
        volatile int m_lock;
        int m_sourceCount;
        // what the eligible regions would free, as in IncrSummaryShard
        size_t m_eligibleGain;
        SatoriIncrEntry m_sources[INCR_MAX_REGIONS];
    };

    IncrSourceShard* m_incrGen1Summary;

    // The candidates of the current GC, and the scratch space of selection and planning.
    // Allocated with the summary, thus null when the summary is. Only selection makes candidates, so nothing else
    // looks at this without a summary. (see IncrStartSummarizing)
    struct DECLSPEC_ALIGN(Satori::CACHE_LINE_GRANULARITY) IncrCandidates
    {
        // how many references to each candidate were recorded (with duplicates)
        // Marking threads add to these, the rest is not used while marking. Still, it does not share cache lines with the rest.
        volatile int64_t m_sourceRefs[INCR_MAX_REGIONS];
        // what marking counted alive in each candidate. Marking threads add to these too.
        volatile int64_t m_sourceLiveObjs[INCR_MAX_REGIONS];
        volatile int64_t m_sourceLiveBytes[INCR_MAX_REGIONS];
        DECLSPEC_ALIGN(Satori::CACHE_LINE_GRANULARITY) SatoriRegion* m_sources[INCR_MAX_REGIONS];
        SatoriRegion* m_targets[INCR_MAX_REGIONS];
        // what the candidates were when selected
        size_t m_sourceObjs[INCR_MAX_REGIONS];
        size_t m_sourceBytes[INCR_MAX_REGIONS];
        IncrCopyRange m_copyRanges[INCR_MAX_REGIONS];
        // which candidates (by index) are relocated, the recorded locations of the others are skipped
        bool m_keep[INCR_MAX_REGIONS + 1];

        // Selection and planning run on one thread, one at a time: selection before marking, planning in the pause after it.
        // Their temporaries would take a lot of stack.
        union
        {
            struct
            {
                SatoriIncrEntry m_sources[INCR_MAX_REGIONS];
                SatoriRegion* m_targets[INCR_MAX_REGIONS * 2];
                SatoriRegion* m_sortedSources[INCR_MAX_REGIONS];
                int m_shardTargets[INCR_MAX_SUMMARY_SHARDS][INCR_TARGET_BUCKETS];
            } m_select;

            struct
            {
                SatoriRegion* m_keep[INCR_MAX_REGIONS];
                size_t m_keepCost[INCR_MAX_REGIONS];
                size_t m_keepGain[INCR_MAX_REGIONS];
                size_t m_keepRefs[INCR_MAX_REGIONS];
                int m_keepIndex[INCR_MAX_REGIONS];
                // the kept ones, by index into the arrays above, in the order of dropping and then of relocating
                int m_keepOrder[INCR_MAX_REGIONS];
            } m_plan;
        } m_scratch;
    };

    IncrCandidates* m_incrCandidates;

private:
    size_t Gen1RegionCount();
    size_t Gen2RegionCount();
    size_t RegionCount();

    static void DeactivateFn(gc_alloc_context* context, void* param);
    static void ConcurrentPhasePrepFn(gc_alloc_context* gcContext, void* param);

    template <bool isConservative>
    static void MarkFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags);

    template <bool isConservative>
    static void UpdateFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags);

    template <bool isConservative>
    static void MarkFnConcurrent(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags);

    static_assert(sizeof(size_t) == 8, "Satori requires 64-bit size_t");
    static constexpr int WORKER_COUNT_BITS = 15;
    static constexpr size_t WORKER_COUNT_MASK = ((size_t)1 << WORKER_COUNT_BITS) - 1;
    static constexpr int WORKER_ACTIVE_SHIFT = 0;
    static constexpr int WORKER_SPINNING_SHIFT = WORKER_COUNT_BITS;
    static constexpr int WORKER_BUSY_INACTIVE_SHIFT = WORKER_COUNT_BITS * 2;
    static constexpr int WORKER_TOTAL_SHIFT = WORKER_COUNT_BITS * 3;

    static constexpr size_t WORKER_ONE_ACTIVE = (size_t)1 << WORKER_ACTIVE_SHIFT;
    static constexpr size_t WORKER_ONE_SPINNER = (size_t)1 << WORKER_SPINNING_SHIFT;
    static constexpr size_t WORKER_ONE_BUSY_INACTIVE = (size_t)1 << WORKER_BUSY_INACTIVE_SHIFT;
    static constexpr size_t WORKER_ONE_TOTAL = (size_t)1 << WORKER_TOTAL_SHIFT;
    static constexpr size_t WORKER_STATE_SIGNALED = (size_t)1 << (WORKER_COUNT_BITS * 4);
    static constexpr size_t WORKER_STATE_WOKEN = (size_t)1 << (WORKER_COUNT_BITS * 4 + 1);
    static constexpr size_t WORKER_VALID_BITS = ((size_t)1 << (WORKER_COUNT_BITS * 4 + 2)) - 1;

    FORCEINLINE static int WorkerActive(size_t state)
    {
        return (int)((state >> WORKER_ACTIVE_SHIFT) & WORKER_COUNT_MASK);
    }

    FORCEINLINE static int WorkerSpinning(size_t state)
    {
        return (int)((state >> WORKER_SPINNING_SHIFT) & WORKER_COUNT_MASK);
    }

    FORCEINLINE static int WorkerBusyInactive(size_t state)
    {
        return (int)((state >> WORKER_BUSY_INACTIVE_SHIFT) & WORKER_COUNT_MASK);
    }

    FORCEINLINE static int WorkerTotal(size_t state)
    {
        return (int)((state >> WORKER_TOTAL_SHIFT) & WORKER_COUNT_MASK);
    }

    // Workers that can pick up an invite without spawning a new thread: spinners and waiters on m_workerGate.
    FORCEINLINE static int WorkerAvailable(size_t state)
    {
        return WorkerTotal(state) - WorkerActive(state) - WorkerBusyInactive(state);
    }

    FORCEINLINE static void ValidateWorkerState(size_t state)
    {
        _ASSERTE((state & ~WORKER_VALID_BITS) == 0);
        _ASSERTE(WorkerSpinning(state) <= WorkerAvailable(state));
    }

    FORCEINLINE int ActiveWorkers()
    {
        return WorkerActive(VolatileLoad(&m_workerState));
    }

    FORCEINLINE size_t AdjustWorkerState(size_t delta)
    {
        size_t prev = Interlocked::ExchangeAdd64(&m_workerState, delta);
        ValidateWorkerState(prev);
        ValidateWorkerState(prev + delta);
        return prev;
    }

    FORCEINLINE bool TryUpdateWorkerState(size_t next, size_t& state)
    {
        ValidateWorkerState(state);
        ValidateWorkerState(next);
        size_t prev = Interlocked::CompareExchange(&m_workerState, next, state);
        if (prev == state)
        {
            return true;
        }

        ValidateWorkerState(prev);
        state = prev;
        return false;
    }

    FORCEINLINE bool TryClaimSpinningInvite(size_t& state)
    {
        _ASSERTE(WorkerSpinning(state) > 0);
        while (state & WORKER_STATE_SIGNALED)
        {
            size_t next = (state - WORKER_ONE_SPINNER + WORKER_ONE_ACTIVE) & ~WORKER_STATE_SIGNALED;
            if (TryUpdateWorkerState(next, state))
            {
                return true;
            }
        }

        return false;
    }

    static void WorkerThreadMainLoop(void* param);
    int MaxWorkers();
    int64_t HelpQuantumTimeStampTicks();
    int64_t HelpQuantumOsTicks();
    void AskForHelp();
    void AskForHelpAll();
    void AskForHelpCore(bool wakeAll);
    void MaybeAskForHelpOnce(bool& askedForHelp);
    void RunWithHelp(void(SatoriRecycler::* method)());
    bool HelpOnceCore(bool minQuantum, bool* pScannedStacks = nullptr, bool* pWaitingForDh = nullptr);
    bool HelpOnceCoreInner(bool minQuantum, bool& ranPrep, int& prepPriority, bool& scannedStacks, bool& waitingForDh);

    void PushToEphemeralQueues(SatoriRegion* region);
    void PushNurseryRegion(SatoriShardedRegionQueue* queue, SatoriRegion* region);
    void PushToEphemeralBatch(SatoriShardedRegionQueue::Batch* eph, SatoriRegion* region);
    void PushToTenuredQueues(SatoriRegion* region);

    void AdjustHeuristics();
    size_t CheckAvailableMemory(size_t* total, size_t* toLimit);
    void DeactivateAllocatingRegions();
    void RequestCollection(CollectionRequest* request, size_t requestNumber);
    void CollectForced(int generation, bool blocking, bool compact, bool aggressive, gc_reason reason);

    void InitializeNoGc();
    void EnterNoGcLockCooperative();
    NOINLINE void OnNoGcAllowanceExhausted(size_t size, bool isLarge);
    void TearDownNoGcRegion(int finalState, int status, bool callbackDue);
    void ScheduleNoGcCallback(bool abandoned);
    void ScheduleFinalizerWork(FinalizerWorkItem* item);

    void IncrementRootScanTicket();
    void IncrementCardScanTicket();
    uint8_t GetCardScanTicket();

    void MarkOwnStack(gc_alloc_context* aContext, MarkContext* markContext);
    void MarkThroughCards();
    bool MarkThroughCardsConcurrent(int64_t deadline);
    void MarkDemoted(SatoriRegion* curRegion, MarkContext* markContext);
    void MarkDemotedInReusable(SatoriRegion* curRegion, MarkContext* markContext);
    bool TryTakeGen0CandidateForMarking(SatoriRegion* region);
    void MarkAllStacksFinalizationAndDemotedRoots();

    void PushToMarkQueuesSlow(SatoriWorkChunk*& currentWorkChunk, SatoriObject* o);
    void DrainMarkQueues(SatoriWorkChunk* srcChunk = nullptr);
    template <bool recording>
    void DrainMarkQueuesCore(SatoriWorkChunk* srcChunk);
    void MarkOwnStackAndDrainQueues();
    void MarkOwnStackOrDrainQueuesConcurrent(int64_t deadline);
    bool MarkDemotedAndDrainQueuesConcurrent(int64_t deadline);
    bool MarkDemotedInReusableConcurrent(int64_t deadline);
    void PushOrReturnWorkChunk(SatoriWorkChunk * srcChunk);
    bool DrainMarkQueuesConcurrent(SatoriWorkChunk* srcChunk = nullptr, int64_t deadline = 0);
    template <bool recording>
    bool DrainMarkQueuesConcurrentCore(SatoriWorkChunk* srcChunk, int64_t deadline);

    bool HasDirtyCards();
    bool CleanCardsConcurrent(int64_t deadline, bool claiming = true);
    template <bool recording, bool claiming>
    bool CleanCardsConcurrentCore(int64_t deadline);
    void CleanCards();
    template <bool recording>
    void CleanCardsCore();
    bool MarkHandles(int64_t deadline = 0);
    bool MarkDependentHandlesConcurrent(int64_t deadline, bool* pWaitingForDh = nullptr);
    static void MarkDhSecondaryConcurrent(PTR_PTR_Object ppPrimary, PTR_PTR_Object ppSecondary, ScanContext* sc);
    void ShortWeakPtrScan();
    void ShortWeakPtrScanWorker();
    void LongWeakPtrScan();
    void LongWeakPtrScanWorker();

    void ScanFinalizables();
    void ScanFinalizableRegions(SatoriShardedRegionQueue* regions, MarkContext* markContext, SatoriShardedRegionQueue::Batch* pending, SatoriShardedRegionQueue::Batch* eph, SatoriShardedRegionQueue::Batch* ten);
    void ScanAllFinalizableRegionsWorker();
    void QueueCriticalFinalizablesWorker();
    static bool DeferHandleDestroy(OBJECTHANDLE handle, uint32_t type);
    void PushDeferredHandles(SatoriWorkChunk* chunk);
    void FreeDeferredHandles(SatoriWorkChunk* chunk);

    void DependentHandlesScan();
    void DependentHandlesInitialScan();
    void DependentHandlesInitialScanWorker();
    void DependentHandlesRescan();
    void DependentHandlesRescanWorker();

    void BlockingCollect();
    // for profiling purposes Gen1 and Gen2 GC have distinct entrypoints, but the same implementation
    void BlockingCollect1();
    void BlockingCollect2();
    void BlockingCollectImpl();
    void NoteInUse();
    void BlockingMark();
    void MarkNewReachable();
    void DrainAndCleanWorker();
    void MarkStrongReferences();
    void MarkStrongReferencesWorker();
#ifdef FEATURE_JAVAMARSHAL
    void MarkBridgeObjects();
#endif

    void Plan();
    void PlanWorker();
    void PlanRegions(SatoriShardedRegionQueue* regions);
    void DenyRelocation();

    void AddTenuredRegionsToPlan(SatoriShardedRegionQueue* regions);
    void AddRelocationTarget(SatoriRegion* region);
    SatoriRegion* TryGetRelocationTarget(size_t size, bool existingRegionOnly);
    SatoriRegion* GetOrAddRelocationTarget(SatoriRegion * region, size_t allocSize);

    void Relocate();
    void RelocateWorker();
    void RelocateRegion(SatoriRegion* region);
    bool RelocateRegionSplit(SatoriRegion* relocationSource, size_t maxBytesToCopy);
    void FreeLogicallyEmptyRegion(SatoriRegion* curRegion, bool hasMarks);
    void FreeRelocatedRegionsWorker();

    void PromoteHandlesAndFreeRelocatedRegions();
    void PromoteSurvivedHandlesAndFreeRelocatedRegionsWorker();

    void Update();
    void UpdateRootsWorker();
    void UpdateRegionsWorker();
    void UpdatePointersThroughCards();
    void UpdatePointersInObjectRanges();
    void UpdatePointersInPromotedObjects();
    void UpdateRegions(SatoriShardedRegionQueue* queue, SatoriShardedRegionQueue::Batch* deferredFirst, SatoriShardedRegionQueue::Batch* deferredRest);

    void KeepRegion(SatoriRegion* curRegion);
    bool ShouldReuse(SatoriRegion* curRegion);
    void DrainDeferredSweepQueue();
    void DrainReusableQueue(bool claimShards);
    void DrainReusableQueueWorker();
    bool DrainDeferredSweepQueueConcurrent(int64_t deadline = 0);
    void DrainDeferredSweepQueueWorkerFn();
    void SweepAndReturnRegion(SatoriRegion* curRegion);
    SatoriRegion* TryPopReusable(size_t minFree);

    void UpdateGcCounters(int64_t blockingStart);

    void InitializeIncrementalRelocation();
    void SelectIncrementalRelocationCandidates();
    static void IncrEvaluateRegion(SatoriRegion* region, double refsPerObj, bool gen1, SatoriIncrRegionInfo& info);
    void IncrSummarizeRegion(SatoriRegion* region);
    void IncrSummarizeGen1Region(SatoriRegion* region);
    void IncrStartSummarizing();
    void IncrSummaryReset();
    void IncrGen1SummaryReset();
    void PlanIncrementalRelocation();
    void CancelIncrementalRelocation();
    void CalibrateIncrementalRelocation();
    void PublishRecordedRefs(SatoriWorkChunk*& chunk);
    void PushRecordedChunk(SatoriWorkChunk* chunk);
    bool RecordRelocationRefSlow(SatoriWorkChunk*& chunk, SatoriObject* entry);
    void AddRecordedRefCounts(const IncrMarkCounts* counts);
    void CountDirectCandidateMark(uint16_t candidateIndex, SatoriObject* o);
    void AbandonIncrementalRelocation();
    void FreeRecordedRefs();
    void UpdateRecordedRefsWorker();
#if _DEBUG
    void VerifyIncrementalRelocation();
#endif

    bool InitializeFullGCNotification();
    // The only cost when nobody is registered is a load per budget check. (see MaybeTriggerGC)
    FORCEINLINE void MaybeCheckFullGCApproach()
    {
        if (VolatileLoadWithoutBarrier(&m_fgnPercent) != 0)
        {
            CheckFullGCApproach();
        }
    }

    void CheckFullGCApproach();
    bool IsFullGCApproaching(uint32_t percent);
    bool TrySignalFullGCApproachLocked();
    void NotifyFullGCStart();
    void SignalFullGCComplete();
    int WaitForFullGCEvent(GCEvent* event, int millisecondsTimeout);

    // Huge objects are allocated directly in Gen2 and trigger a Gen2 when this exceeds m_totalLimit. (see MaybeTriggerGC)
    // The full GC approach check uses it too, so that it agrees with the trigger.
    FORCEINLINE size_t Gen2DirectAllocPressure()
    {
        return m_gen2AddedSinceLastCollection * SatoriUtil::Gen2Target() / 100;
    }

    // The allocation that triggers a GC: the budget, less what the allocations take while the GC marks, when memory is low.
    // The budget is not complete until the sweeping has parked the regions, and only then does a GC start that much earlier.
    // (see MaybeTriggerGC and AdjustHeuristics)
    // The full GC approach check uses it too, so that it agrees with the trigger.
    FORCEINLINE size_t Gen1BudgetAtTrigger()
    {
        size_t budget = m_gen1Budget;
        size_t overrun = VolatileLoadWithoutBarrier(&m_deferredSweepCount) == 0 ? m_lowMemoryOverrun : 0;
        return budget > overrun ? budget - overrun : 0;
    }

    void ASSERT_NO_WORK();
};

#endif
