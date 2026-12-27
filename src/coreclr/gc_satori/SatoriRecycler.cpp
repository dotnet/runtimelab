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
// SatoriRecycler.cpp
//

#include "common.h"

#include "gcenv.h"
#include "../env/gcenv.os.h"
#include "../gceventstatus.h"

// TODO: fixme
#include "../../inc/enum_class_flags.h"

#include "SatoriHandlePartitioner.h"
#include "SatoriHeap.h"
#include "SatoriTrimmer.h"
#include "SatoriPage.h"
#include "SatoriPage.inl"
#include "SatoriRecycler.h"
#include "SatoriGC.h"
#include "SatoriObject.h"
#include "SatoriObject.inl"
#include "SatoriRegion.h"
#include "SatoriRegion.inl"
#include "SatoriWorkChunk.h"
#include "SatoriPrefetchQueue.h"
#include "SatoriAllocationContext.h"
#include "SatoriFinalizationQueue.h"
#include "../gcscan.h"

#include <minipal/memorybarrierprocesswide.h>

//#pragma optimize("", off)

#ifdef memcpy
#undef memcpy
#endif //memcpy

static const int MIN_GEN1_BUDGET = 2 * Satori::REGION_SIZE_GRANULARITY;

extern "C" uint8_t *g_write_barrier_state = 0;

// Publishes the barrier state to the barriers.
// When EE is suspended, also asks the EE to run the variant of the barrier for the state (see GetAssignRefVariant),
// isFullGc tells whether the GC that marks concurrently is a full GC, for BARRIER_STATE_CONCURRENT.
void ToggleWriteBarrier(int barrierState, bool eeSuspended, bool isFullGc = false)
{
    // only the states that have a published counterpart could be set
    _ASSERTE(barrierState == SatoriRecycler::BARRIER_STATE_NOT_CONCURRENT ||
             barrierState == SatoriRecycler::BARRIER_STATE_CONCURRENT ||
             barrierState == SatoriRecycler::BARRIER_STATE_SKIPPING_CARDS);

    WriteBarrierParameters args = {};

    args.operation = WriteBarrierOp::StompCustom;
    args.parameters_mask = WriteBarrierParametersMask::WriteWatchTable | WriteBarrierParametersMask::IsRuntimeSuspended | WriteBarrierParametersMask::SwWwEnabledForGcHeap;

    args.write_watch_table = (uint8_t*)(size_t)barrierState;
    args.sw_ww_enabled_for_gc_heap = (barrierState == SatoriRecycler::BARRIER_STATE_CONCURRENT);

    g_write_barrier_state = args.write_watch_table;

    args.is_runtime_suspended = eeSuspended;
    if (eeSuspended)
    {
        args.parameters_mask |= WriteBarrierParametersMask::AssignRefVariant;
        args.assign_ref_variant = SatoriGC::GetAssignRefVariant(barrierState, isFullGc);
    }
    else
    {
        // The variants that do not read the state are installed only with EE suspended, and only for states that
        // do not change while EE runs (see GetAssignRefVariant).
        _ASSERTE(barrierState == SatoriRecycler::BARRIER_STATE_CONCURRENT && SatoriUtil::IsConcurrentEnabled());
    }

    GCToEEInterface::StompWriteBarrier(&args);

    if (barrierState == SatoriRecycler::BARRIER_STATE_CONCURRENT && !eeSuspended)
    {
        // If runtime is not suspended, force all threads to see the changed state before observing future allocations.
        minipal_memory_barrier_process_wide();
    }    
}

// Records locations of references to incremental relocation candidates.
// The marker sees every reference from a live object at least once after the reference was last written
// (written references dirty cards and are seen again when cards are cleaned), thus everything that
// needs updating after the candidates are relocated is recorded by the time marking is done.
// The marking loops are instantiated with and without recording, so that a GC that does not record
// does not pay for recording per reference. Without recording, this compiles to nothing.
// It also counts the objects that the thread marks in the candidates, and their bytes.
template <bool recording>
class SatoriRecycler::RefRecorder
{
public:
    RefRecorder(SatoriRecycler* recycler) :
        m_recycler(recycler), m_chunk(nullptr), m_enabled(recording && recycler->m_incrRecording)
    {
        if (m_enabled)
        {
            memset(m_counts, 0, sizeof(m_counts[0]) * recycler->m_incrSourceCount);
        }
    }

    ~RefRecorder()
    {
        if (recording && m_chunk)
        {
            m_recycler->PublishRecordedRefs(m_chunk);
        }

        if (recording && m_enabled)
        {
            m_recycler->AddRecordedRefCounts(m_counts);
        }
    }

    // Must be called for every reference, not just for the first visit of the child.
    // ref is the location of the reference and childRegion is the region of the referenced object.
    // Returns the index of the candidate that the child is in, or 0 if it is not in a candidate.
    FORCEINLINE int Record(SatoriObject** ref, SatoriRegion* childRegion)
    {
        if (recording && m_enabled)
        {
            uint16_t candidateIndex = childRegion->RelocationCandidateIndex();
            if (candidateIndex != 0)
            {
                // References from within the candidate are updated in the copies. (candidates are not large regions)
                // The location of the fake reference to the collectible allocator is not in the heap.
                if (((size_t)ref & ~(Satori::REGION_SIZE_GRANULARITY - 1)) != (size_t)childRegion &&
                    SatoriHeap::IsInHeap((size_t)ref))
                {
                    _ASSERTE(((size_t)ref >> INCR_INDEX_SHIFT) == 0);
                    m_counts[candidateIndex - 1].m_refs++;
                    SatoriObject* entry = (SatoriObject*)((size_t)ref | ((size_t)candidateIndex << INCR_INDEX_SHIFT));
                    if (!m_chunk || !m_chunk->TryPush(entry))
                    {
                        // if recording was given up, there is nothing more to do here.
                        m_enabled = m_recycler->RecordRelocationRefSlow(m_chunk, entry);
                    }
                }

                return candidateIndex;
            }
        }

        return 0;
    }

    // Marks a child that was not seen marked. candidateIndex is what Record returned for the reference to it.
    // Returns false if another thread has marked the child since it was seen. That thread traces the child then.
    // A child in a candidate is counted by the thread that marks it, so that what marking counts is what is alive.
    // Telling who set the mark costs more than just setting it, when marking waits on memory, but candidates are a small part of the heap.
    FORCEINLINE bool Mark(SatoriObject* child, int candidateIndex)
    {
        if (recording && candidateIndex != 0)
        {
            if (!child->TrySetMarkedAtomic())
            {
                return false;
            }

            m_counts[candidateIndex - 1].m_liveObjs++;
            return true;
        }

        child->SetMarkedAtomic();
        return true;
    }

    // Counts the bytes of a child that Mark counted. That reads the type of the child, so it is done when the type is likely in cache.
    FORCEINLINE void CountLiveBytes(SatoriObject* child, int candidateIndex)
    {
        if (recording && candidateIndex != 0)
        {
            m_counts[candidateIndex - 1].m_liveBytes += (int32_t)child->Size();
        }
    }

    // What Record returned for a child that this thread marked since. (for the bytes of a child that waited in a prefetch queue)
    FORCEINLINE int CandidateIndexOf(SatoriObject* child)
    {
        if (recording && m_enabled)
        {
            return child->ContainingRegion()->RelocationCandidateIndex();
        }

        return 0;
    }

private:
    SatoriRecycler* m_recycler;
    SatoriWorkChunk* m_chunk;
    bool m_enabled;
    // only recording needs the counts. (and the object is zeroed when constructed, with MSVC /sdl)
    IncrMarkCounts m_counts[recording ? INCR_MAX_REGIONS : 1];
};

bool SatoriRecycler::Initialize(SatoriHeap* heap)
{
    new (&m_workerGate) GCGate();
    m_workerState = 0;

    m_noWorkSince = 0;

    m_osTicksPerMilli = minipal_hires_tick_frequency() / 1000;
    m_osTicksPerMicro = minipal_hires_tick_frequency() / 1000000;
    m_timeStampTicksPerMilli = SatoriUtil::GetTimeStampFrequency() / 1000;

    m_heap = heap;
    SatoriAllocator* allocator = heap->Allocator();

    m_ephemeralRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerEphemeral, 2);
    m_ephemeralFinalizationTrackingRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerEphemeralFinalizationTracking, 4);
    m_tenuredRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerTenured, 4);
    m_tenuredFinalizationTrackingRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerTenuredFinalizationTracking, 8);

    m_finalizationPendingRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerFinalizationPending, 8);

    m_stayingRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerStaying, 2);
    m_relocatingRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerRelocating, 2);
    m_relocatedRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerRelocated, 4);
    new (&m_relocatedToHigherGenRegions) SatoriRegionQueue(QueueKind::RecyclerRelocatedToHigherGen);

    for (int i = 0; i < Satori::FREELIST_COUNT; i++)
    {
        int processorsPerShard = (i < 4) ? 8 : 4;
        m_relocationTargets[i] = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerRelocationTarget, processorsPerShard);
    }

    m_deferredSweepRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerDeferredSweep, 4);
    m_deferredSweepCount = 0;
    new (&m_deferredHandleFrees) SatoriWorkList();
    m_deferredHandleFreeCount = 0;
    m_gen1AddedSinceLastCollection = 0;
    m_gen2AddedSinceLastCollection = 0;

    m_reusableRegions = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerReusable, 4);
    m_ephemeralWithUnmarkedDemoted = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerDemoted, 8);
    m_reusableRegionsAlternate = SatoriShardedRegionQueue::AllocAlignedForProcessors(allocator, QueueKind::RecyclerReusable, 4);

    m_workList = SatoriShardedWorkList::AllocAlignedForProcessors(allocator, 4);
    if (!m_ephemeralRegions || !m_ephemeralFinalizationTrackingRegions || !m_tenuredRegions || !m_tenuredFinalizationTrackingRegions ||
        !m_finalizationPendingRegions || !m_stayingRegions || !m_relocatingRegions || !m_relocatedRegions || !m_deferredSweepRegions ||
        !m_reusableRegions || !m_ephemeralWithUnmarkedDemoted || !m_reusableRegionsAlternate || !m_workList)
    {
        return false;
    }

    for (int i = 0; i < Satori::FREELIST_COUNT; i++)
    {
        if (!m_relocationTargets[i])
        {
            return false;
        }
    }

    m_latencyMode = SatoriUtil::InitialLatencyMode();
    InitializeIncrementalRelocation();
    if (!InitializeFullGCNotification())
    {
        return false;
    }

    InitializeNoGc();

    m_gcState = GC_STATE_NONE;
    // The first GC is a full GC (see m_nextGcIsFullGc), thus cards are not needed until then.
    m_barrierState = BARRIER_STATE_SKIPPING_CARDS;

    m_gcCount[0] = m_gcCount[1] = m_gcCount[2] = 0;
    m_compactingGcCount[0] = m_compactingGcCount[1] = m_compactingGcCount[2] = 0;

    m_condemnedGeneration = 0;
    m_compactionRequests[0] = {};
    m_compactionRequests[1] = {};
    m_trimRequest = {};
    m_blockingRequests[0] = {};
    m_blockingRequests[1] = {};
    m_gcStartSequence = 0;
    m_forceCompact = false;
    m_forceTrim = false;
    m_forceBlocking = false;
    m_isInduced = false;

    m_estimatedEphemeralReclaim = 0;
    m_estimatedTenuredReclaim = 0;
    m_promotionEstimate = 0;
    m_nurseryShardCounter = 0;
    m_reusableDrainShard = 0;

    m_occupancy[0] = m_occupancyAcc[0] = 0;
    m_occupancy[1] = m_occupancyAcc[1] = 0;
    m_occupancy[2] = m_occupancyAcc[2] = 0;
    m_demotedOccupancyAcc = 0;
    m_ephemeralMarkingEstimate = 0;
    m_occupancyReportingEnabled = false;

    m_gen1CountAtLastGen2 = 0;
    m_gen1Budget = MIN_GEN1_BUDGET;
    m_prevGen1Budget = MIN_GEN1_BUDGET;
    m_gen1OverrunPerCycle = 0;
    m_lowMemoryOverrun = 0;
    m_lastAllocatedInCycle = 0;
    m_lowMemoryGen1 = false;
    m_lowMemoryUnproductiveFullGcs = 0;
    m_lowMemoryUnproductiveFullGcsToSwitch = 1;
    m_lowMemoryGen1Committed = 0;
    m_availableMemory = 0;
    m_isMemoryLow = false;
    m_committedAfterTrim = 0;
    m_trimCount = 0;
    m_memoryCheckAt = 0;
    m_memoryCheckBusy = 0;
    m_memoryLimitChanges = 0;
    m_reusableCommittedBytes = 0;
    m_reusableTargetPercent = SatoriUtil::ReusableTarget();
    m_reusableLimit = 0;
    m_reusableLimitAtPlan = 0;
    m_expectedGen1 = MIN_GEN1_BUDGET;
    m_totalLimit = MIN_GEN1_BUDGET;
    m_nextGcIsFullGc = true;
    m_inUsePeak = 0;
    m_prevCondemnedGeneration = 2;
    m_gcNextTimeTarget = 0;

    m_activeWorkerFn = nullptr;
    m_rootScanTicket = 0;
    m_cardScanTicket = 0;
    m_concurrentCardsDone = true;
    m_concurrentCleaningState = CC_CLEAN_STATE_NOT_READY;
    m_concurrentHandlesDone = true;
    m_ccDhState = CC_DH_STATE_DONE;
    m_ccDhNext = 0;
    m_ccDhFinished = 0;
    m_ccDhRound = 0;
    m_ccDhMarked = 0;
    m_ccStackMarkState = CC_MARK_STATE_NONE;
    m_ccStackMarkingThreadsNum = 0;
    m_reusableFilterThreadsNum = 0;
    m_ccPollingGc = 0;
#if _DEBUG
    m_conservativeScans = 0;
#endif

    for (int i = 0; i < 3; i++)
    {
        m_gcStartMillis[i] = m_gcDurationUsecs[i] = m_gcAccmulatingDurationUsecs[i] = 0;
    }

    m_blockingWorkEndTicks = 0;

    m_lastEphemeralGcInfo = { 0 };
    m_lastTenuredGcInfo   = { 0 };
    m_CurrentGcInfo = nullptr;
    m_startMillis = GetNowMillis();

    // Publish the initial barrier state to the barriers, as the blocking collection does.
    // Nothing runs managed code yet, as if EE was suspended.
    ToggleWriteBarrier(m_barrierState, /* eeSuspended */ true);

    m_trimmer.Initialize(heap);
    return true;
}

void SatoriRecycler::StartTrimmer()
{
    m_trimmer.Start();
}

void SatoriRecycler::ShutDown()
{
    m_activeWorkerFn = nullptr;
}

/* static */
void SatoriRecycler::WorkerThreadMainLoop(void* param)
{
    SatoriRecycler* recycler = (SatoriRecycler*)param;

    // AskForHelpCore counted this thread in total and busyInactive while spawning it.
    // Move into active so initial entry and turnaround after work share the same path.
    recycler->AdjustWorkerState(WORKER_ONE_ACTIVE - WORKER_ONE_BUSY_INACTIVE);

    // workers run at a higher priority in blocking phases. The priority is switched lazily, when released into a different phase.
    bool boosted = false;
    int normalPriority = 0;

    for (;;)
    {
        // NB: the reads of the state in this loop, except the one after a timed out wait, need no acquire. They only seed the
        //     interlocked updates, which fail if the state has changed since the read, and which order what the worker does after them.
        size_t state = VolatileLoadWithoutBarrier(&recycler->m_workerState);
        while (state & WORKER_STATE_SIGNALED)
        {
            if (recycler->TryUpdateWorkerState(state & ~WORKER_STATE_SIGNALED, state))
            {
                goto released;
            }
        }

        // Transition directly from active to spinning. While spinning > 0, invites do not wake sleeping workers.
        recycler->AdjustWorkerState(WORKER_ONE_SPINNER - WORKER_ONE_ACTIVE);

        for (;;)
        {
            state = VolatileLoadWithoutBarrier(&recycler->m_workerState);
            if (recycler->TryClaimSpinningInvite(state))
            {
                goto released;
            }

            // spin for ~10 microseconds (GcSpin)
            // the OS timer here - only the clock ends this wait, so it must not be the inline one
            const int64_t ticksPerMicro = recycler->m_osTicksPerMicro;
            int64_t lastTick = minipal_hires_ticks();
            // In the pause of a Gen2 that relocates incrementally, helpers spin longer (gcBlockingSpin),
            // so that the next phase finds them awake and does not wake them one at a time.
            int spinUs = SatoriUtil::GcSpin();
            bool blockingSpin = SatoriUtil::BlockingSpin() > spinUs && recycler->IsIncrementalRelocationPause();
            if (blockingSpin)
            {
                spinUs = SatoriUtil::BlockingSpin();
            }

            int64_t limit = lastTick + ticksPerMicro * spinUs;

            // We do not know how long YieldProcessor takes, it varies a lot between hardware.
            // Start with a short batch and keep doubling it, but only while batches take less than a microsecond.
            // After that the batch stays the same, so the worker state and clock are read about once per microsecond
            // and we overshoot the limit by no more than one batch.
            int i = 1;
            int64_t now;
            do
            {
                int j = (1 << i);
                while (--j > 0)
                {
                    YieldProcessor();
                }

                state = VolatileLoadWithoutBarrier(&recycler->m_workerState);
                if (recycler->TryClaimSpinningInvite(state))
                {
                    goto released;
                }

                now = minipal_hires_ticks();
                if (now - lastTick < ticksPerMicro)
                {
                    i = min(30, i + 1);
                }

                lastTick = now;

                // the long spin ends with the blocking GC
                if (blockingSpin && !recycler->IsBlockingPhase())
                {
                    break;
                }
            }
            while (now < limit);

            // Stop counting as spinning only if the gate is still not signaled; otherwise claim the invite.
            state = VolatileLoadWithoutBarrier(&recycler->m_workerState);
            for (;;)
            {
                if (recycler->TryClaimSpinningInvite(state))
                {
                    goto released;
                }

                if (recycler->TryUpdateWorkerState(state - WORKER_ONE_SPINNER, state))
                {
                    break;
                }
            }

            // Wait returns true if was woken up.
            if (!recycler->m_workerGate.TimedWait(10000))
            {
                // We timed out without consuming a wake. If an invite is pending and no other worker is available
                // to take it (within MaxWorkers), claim it instead of retiring; otherwise unregister and exit.
                // NB: this read is an acquire. MaxWorkers depends on the GC phase, which the GC sets before it invites, and the
                //     update below checks only the state. A worker that saw the invite with an older phase could retire under
                //     the old limit, and the invite would wait for another one.
                int maxWorkers = -1;
                state = VolatileLoad(&recycler->m_workerState);
                for (;;)
                {
                    _ASSERTE(WorkerAvailable(state) >= 1);
                    bool claim = false;
                    if ((state & WORKER_STATE_SIGNALED) && WorkerAvailable(state) == 1)
                    {
                        if (maxWorkers < 0)
                        {
                            maxWorkers = recycler->MaxWorkers();
                        }

                        claim = WorkerTotal(state) <= maxWorkers;
                    }

                    size_t next = claim ?
                        (state + WORKER_ONE_ACTIVE) & ~WORKER_STATE_SIGNALED :
                        state - WORKER_ONE_TOTAL;
                    if (recycler->TryUpdateWorkerState(next, state))
                    {
                        if (claim)
                        {
                            goto released;
                        }

                        return;
                    }
                }
            }

            // Acknowledge any pending wake; claim the gate immediately if signaled, or re-enter spinning.
            // NB: this is a CAS even when there is nothing to acknowledge. The gate was closed as we woke up, but that store
            //     may become visible only after we read the state, and a wake that the read missed could open the gate before.
            //     Without acknowledging that wake, WOKEN would stay set with the gate closed, and invites would wake nobody.
            //     The CAS makes our store visible before it, and fails if the state changed since the read.
            state = VolatileLoadWithoutBarrier(&recycler->m_workerState);
            for (;;)
            {
                _ASSERTE(WorkerAvailable(state) >= 1);
                bool claim = (state & WORKER_STATE_SIGNALED) != 0;
                size_t next = (state & ~(WORKER_STATE_WOKEN | WORKER_STATE_SIGNALED)) +
                    (claim ? WORKER_ONE_ACTIVE : WORKER_ONE_SPINNER);
                if (recycler->TryUpdateWorkerState(next, state))
                {
                    if (claim)
                    {
                        goto released;
                    }

                    break;
                }
            }
        }

    released:
        bool blocking = recycler->IsBlockingPhase();
        if (blocking != boosted)
        {
            if (blocking)
            {
                normalPriority = SatoriUtil::BoostCurrentThreadPriority();
            }
            else
            {
                SatoriUtil::RestoreCurrentThreadPriority(normalPriority);
            }

            boosted = blocking;
        }

        auto activeWorkerFn = recycler->m_activeWorkerFn;
        if (activeWorkerFn)
        {
            (recycler->*activeWorkerFn)();
        }
    }
}

// not interlocked. this is not done concurrently. 
void SatoriRecycler::IncrementRootScanTicket()
{
    m_rootScanTicket++;
    // make sure the ticket is not 0
    if (!m_rootScanTicket)
    {
        m_rootScanTicket++;
    }
}

void SatoriRecycler::IncrementCardScanTicket()
{
    m_cardScanTicket++;
    // make sure the ticket is not 0
    if (!m_cardScanTicket)
    {
        m_cardScanTicket++;
    }
}

int SatoriRecycler::GetRootScanTicket()
{
    return m_rootScanTicket;
}

uint8_t SatoriRecycler::GetCardScanTicket()
{
    return m_cardScanTicket;
}

int64_t SatoriRecycler::GetCollectionCount(int gen)
{
    return m_gcCount[gen];
}

int SatoriRecycler::GetCondemnedGeneration()
{
    return m_condemnedGeneration;
}

size_t SatoriRecycler::Gen1RegionCount()
{
    return m_ephemeralFinalizationTrackingRegions->Count() +
        m_ephemeralRegions->Count() +
        m_ephemeralWithUnmarkedDemoted->Count();
}

size_t SatoriRecycler::Gen2RegionCount()
{
    return m_tenuredFinalizationTrackingRegions->Count() + m_tenuredRegions->Count();
}

size_t SatoriRecycler::RegionCount()
{
    return Gen1RegionCount() + Gen2RegionCount();
}

// Takes a parked region that can serve an allocation of minFree bytes. Only the first few regions
// in each shard are considered, the rest stays where it is.
SatoriRegion* SatoriRecycler::TryPopReusable(size_t minFree)
{
    const size_t MAX_SCAN = 2;
    bool requireFullyCommitted = IsNoGcRegionActive();
    SatoriRegion* reusable = m_reusableRegions->TryPopFitting(minFree, MAX_SCAN, requireFullyCommitted);
    if (reusable == nullptr)
    {
        // concurrent filtering parks already filtered regions here until prep.
        // they are usable as-is, no reason to make the app wait for prep to hand them back.
        reusable = m_reusableRegionsAlternate->TryPopFitting(minFree, MAX_SCAN, requireFullyCommitted);
    }

    _ASSERTE(reusable == nullptr || reusable->Occupancy() < Satori::REGION_SIZE_GRANULARITY);

    return reusable;
}

// Takes a reusable region that can serve an allocation of minFree bytes.
// When memory is low, a thread that finds no parked region that fits sweeps the regions that the last GC left to sweep, until one of them
// is parked for reuse, rather than take a free granule. A GC that does not relocate leaves the sweeping to after the pause, and the
// reusable queue is empty until the sweeping parks regions in it. Every thread that allocates then would take a new region, and the new
// regions stay in the heap, so with each GC the heap would grow toward the limit while the parked space goes unused. (see KeepRegion)
// The reuse candidates are swept first (see UpdateRegionsWorker), and when memory is low every one of them is parked, so this usually
// sweeps one region. The sweeps are bounded, so that an allocation that no parked region can serve does not wait for the whole sweep.
// User threads already sweep the deferred regions when they help. (see HelpOnce)
SatoriRegion* SatoriRecycler::TryGetReusable(size_t minFree)
{
    SatoriRegion* reusable = TryPopReusable(minFree);
    if (reusable != nullptr || !VolatileLoadWithoutBarrier(&m_isMemoryLow))
    {
        return reusable;
    }

    const int MAX_SWEEPS = 16;
    SatoriRegion* curRegion;
    for (int i = 0; i < MAX_SWEEPS && (curRegion = m_deferredSweepRegions->TryPop()); i++)
    {
        SweepAndReturnRegion(curRegion);
        Interlocked::Decrement(&m_deferredSweepCount);

        reusable = TryPopReusable(minFree);
        if (reusable)
        {
            return reusable;
        }
    }

    return nullptr;
}

// Takes a reusable region for a large or pinned allocation of minFree bytes.
// A region with free space in the top bucket is preferred as it is likely to serve more such allocations.
// Otherwise any reusable region that fits is still better than a new region. Without the fallback a steady
// stream of large/pinned allocations keeps taking new regions while reusable regions with fitting free space
// pile up, and that grows the heap when compacting GCs are rare (e.g. in low latency mode).
SatoriRegion* SatoriRecycler::TryGetReusableForLarge(size_t minFree)
{
    bool requireFullyCommitted = IsNoGcRegionActive();
    SatoriRegion* reusable = m_reusableRegions->TryDequeueIfHasFreeSpaceInTopBucket(requireFullyCommitted);
    if (reusable == nullptr)
    {
        reusable = m_reusableRegionsAlternate->TryDequeueIfHasFreeSpaceInTopBucket(requireFullyCommitted);
    }

    if (reusable == nullptr)
    {
        reusable = TryGetReusable(minFree);
    }

    _ASSERTE(reusable == nullptr || reusable->Occupancy() < Satori::REGION_SIZE_GRANULARITY);

    return  reusable;
}

bool SatoriRecycler::IsReusableQueue(SatoriQueue<SatoriRegion>* queue)
{
    return m_reusableRegions->IsShard(queue) || m_reusableRegionsAlternate->IsShard(queue);
}

// NOTE: DrainReusableQueue implements the same routing as this, just batched.
//       Changes here likely need to be mirrored there.
void SatoriRecycler::PushToEphemeralQueues(SatoriRegion* region)
{
    if (region->HasUnmarkedDemotedObjects())
    {
        m_ephemeralWithUnmarkedDemoted->Push(region);
    }
    else
    {
        // we do not know, so conservatively assume that the next GC may promote
        size_t estimatedReclaim = region->ReclaimSizeIfRelocated(m_nextGcIsFullGc);
        if (estimatedReclaim  > 0)
        {
            Interlocked::ExchangeAdd64(&m_estimatedEphemeralReclaim, estimatedReclaim);
        }

        if (region->IsPromotionCandidate())
        {
            Interlocked::Increment(&m_promotionEstimate);
        }

        SatoriShardedRegionQueue* queue = region->HasFinalizables() ?
            m_ephemeralFinalizationTrackingRegions :
            m_ephemeralRegions;

        if (region->IsAttachedToAllocatingOwner())
        {
            PushNurseryRegion(queue, region);
        }
        else
        {
            queue->Push(region);
        }
    }
}

// Nursery regions are swept while EE is suspended and take far longer to update than the other regions. (see UpdateRegions)
// Pushed from one thread, they would all be at the head of its shard and the threads that update regions would find them
// only when stealing, after their own shards. So they are spread round-robin over the heads of the shards, and the threads
// share them and start with them.
// NB: a GC thread pushes these, while EE is suspended, so they are ahead of the regions that the previous GC returned.
void SatoriRecycler::PushNurseryRegion(SatoriShardedRegionQueue* queue, SatoriRegion* region)
{
    _ASSERTE(region->IsAttachedToAllocatingOwner());
    _ASSERTE(IsBlockingPhase());

    queue->PushToShard(Interlocked::Increment(&m_nurseryShardCounter), region);
}

// Routes a region that marking has scanned back to the ephemeral queue. The batch appends to the tails, but nursery regions
// go ahead of the others. (see PushNurseryRegion)
void SatoriRecycler::PushToEphemeralBatch(SatoriShardedRegionQueue::Batch* eph, SatoriRegion* region)
{
    if (region->IsAttachedToAllocatingOwner())
    {
        PushNurseryRegion(m_ephemeralRegions, region);
    }
    else
    {
        eph->Push(region);
    }
}

void SatoriRecycler::PushToTenuredQueues(SatoriRegion* region)
{
    // we do not know, so conservatively assume that the next GC may promote
    size_t estimatedReclaim = region->ReclaimSizeIfRelocated(m_nextGcIsFullGc);
    if (estimatedReclaim  > 0)
    {
        Interlocked::ExchangeAdd64(&m_estimatedTenuredReclaim, estimatedReclaim);
    }

    if (m_incrSummary != nullptr)
    {
        IncrSummarizeRegion(region);
    }

    if (region->HasFinalizables())
    {
        m_tenuredFinalizationTrackingRegions->Push(region);
    }
    else
    {
        m_tenuredRegions->Push(region);
    }
}

// NOTE: recycler owns nursery regions only temporarily for the duration of GC when mutators are stopped.
//       we do not keep them because an active nursery region may change its finalizability classification
//       concurrently by allocating a finalizable object.
void SatoriRecycler::AddEphemeralRegion(SatoriRegion* region)
{
    _ASSERTE(region->GetAllocStart() == 0);
    _ASSERTE(region->GetAllocRemaining() == 0);
    _ASSERTE(region->Generation() == 0 || region->Generation() == 1);
    _ASSERTE(!region->HasMarksSet());
    _ASSERTE(!region->DoNotSweep());
    _ASSERTE(!region->IsAttachedToAllocatingOwner() || IsBlockingPhase());

    // Charge the gen1 budget for the usable capacity that the region took out of circulation.
    // The budget bounds the footprint, so allocated or surviving bytes are not the right measure.
    // Thread-local GC may reclaim most of a region, but leave it too fragmented to reuse, and the region
    // still takes all of its space until the next GC.
    //  - When the allocating owner retires the region, nothing can allocate from it until a GC sweeps it,
    //    so it is charged for all the usable capacity it had when attached, used or not.
    //  - When a GC is starting, the GC will reclaim what is left, so only what was used is charged.
    // Fragments too small to be usable are never charged, they were not usable to begin with.
    size_t charge = region->TakeBudgetCharge(/* gcIsStarting */ IsBlockingPhase());
    PushToEphemeralQueues(region);
    Interlocked::ExchangeAdd64(&m_gen1AddedSinceLastCollection, charge);
    if (region->IsEscapeTracking())
    {
        _ASSERTE(IsBlockingPhase());
        _ASSERTE(!region->IsPinnedByMark());
        if (region->IsDemoted())
        {
            // A demoted region reused for gen0. Its demoted objects will be marked as roots
            // and the region may get pinned in this GC, which escape tracking does not allow.
            // Stop tracking, the region continues as a regular gen1 region.
            region->StopEscapeTracking();
        }
        else
        {
            region->ClearMarks();
        }
    }
    else
    {
        region->ClearStaleEscapeMarks();
    }

    // When concurrent marking is allowed we may have marks already.
    // Demoted regions could be pre-marked
#if _DEBUG
    if (!region->MaybeAllocatingAcquire())
    {
        region->Verify(/* allowMarked */ region->IsDemoted() || SatoriUtil::IsConcurrentEnabled());
    }
#endif
}

void SatoriRecycler::AddTenuredRegion(SatoriRegion* region)
{
    _ASSERTE(region->GetAllocStart() == 0);
    _ASSERTE(region->GetAllocRemaining() == 0);
    _ASSERTE(!region->IsEscapeTracking());
    _ASSERTE(!region->HasMarksSet());
    _ASSERTE(!region->DoNotSweep());

    region->Verify(/* allowMarked */ SatoriUtil::IsConcurrentEnabled() && SatoriUtil::IsConservativeMode());
    PushToTenuredQueues(region);
    _ASSERTE(region->Generation() == 2);
    // only huge regions come here. Nothing else can use the space after the object, so charge the whole region.
    Interlocked::ExchangeAdd64(&m_gen2AddedSinceLastCollection, region->Size());
    region->RearmCardsForTenured();
}

size_t SatoriRecycler::GetNowMillis()
{
    int64_t t = minipal_hires_ticks();
    return (size_t)(t / m_osTicksPerMilli);
}

size_t SatoriRecycler::GetNowUsecs()
{
    int64_t t = minipal_hires_ticks();
    return (size_t)(t / m_osTicksPerMicro);
}

size_t SatoriRecycler::IncrementGen0Count()
{
    // duration of Gen0 is typically << msec, so we will not record that.
    m_gcStartMillis[0] = GetNowMillis();
    return Interlocked::Increment((size_t*)&m_gcCount[0]);
}

// if generation is too small we do not bother with concurrent marking.
// the extra costs of concurrent marking may not justify using it with tiny heaps
// unless we run in low-latency mode, then we always prefer concurrent.
#if _DEBUG
static const int concMarkThreshold = 0;
#else
// Empirical cutoff: on small heaps, concurrent-marking overhead may outweigh its benefit.
// Last-reported occupancy is only a proxy for collection cost, not a pause-time bound.
static const int concMarkThreshold = 1024  * 1024 * 1;
#endif

bool SatoriRecycler::ShouldDoConcurrent(int generation)
{
    if (IsLowLatencyMode())
    {
        return true;
    }

    // A gen1 GC marks only the ephemeral generations, tenured data is not traversed.
    // Thus a large tenured generation does not make concurrent marking of gen1 worthwhile.
    // NB: not m_occupancy[0] + m_occupancy[1], which is 0 after a GC that promoted all regions.
    //     It stays 0 for the second gen1 GC after that too, since the first one usually defers sweeping
    //     and its numbers are published only in the blocking stage of the next GC, after this decision.
    size_t markingEstimate = generation == 2 ?
        GetTotalOccupancy() :
        m_ephemeralMarkingEstimate;

    if (markingEstimate < concMarkThreshold)
    {
        return false;
    }

    return true;
}

bool SatoriRecycler::TryStartGC(int generation, gc_reason reason, size_t gen1Trigger)
{
    // A no-GC region closes admission here, before the CAS below, so m_gcState stays GC_STATE_NONE while a region blocks collections.
    // That holds because every GC starts on a thread in the cooperative mode, and nothing between this check and the CAS may poll
    // for suspension or switch to the preemptive mode: the confirmation pause of StartNoGcRegion then sees every GC that passed
    // the check before the region closed admission. (see StartNoGcRegion)
    // An acquire: pairs with the final Exchange in TearDownNoGcRegion, before reading collection requests below.
    if (m_gcState != GC_STATE_NONE || BlocksCollections(VolatileLoad(&m_noGcState)))
    {
        return false;
    }

    size_t blockingGen1Requests = VolatileLoad(&m_blockingRequests[0].m_requested);
    size_t blockingGen2Requests = VolatileLoad(&m_blockingRequests[1].m_requested);
    size_t gen1Requests = VolatileLoad(&m_compactionRequests[0].m_requested);
    size_t gen2Requests = VolatileLoad(&m_compactionRequests[1].m_requested);
    size_t trimRequests = VolatileLoad(&m_trimRequest.m_requested);

    bool blockingGen1 = blockingGen1Requests > VolatileLoad(&m_blockingRequests[0].m_completed);
    bool blockingGen2 = blockingGen2Requests > VolatileLoad(&m_blockingRequests[1].m_completed);
    if (m_nextGcIsFullGc || blockingGen2 ||
        gen2Requests > VolatileLoad(&m_compactionRequests[1].m_completed) ||
        trimRequests > VolatileLoad(&m_trimRequest.m_completed) ||
        reason == gc_reason::reason_induced_aggressive)
    {
        generation = 2;
    }

    bool forceBlocking = blockingGen1 || blockingGen2;
    int newState = !forceBlocking && SatoriUtil::IsConcurrentEnabled() && ShouldDoConcurrent(generation) ?
        GC_STATE_CONCURRENT :
        GC_STATE_BLOCKING;

    if (Interlocked::CompareExchange(&m_gcState, newState, GC_STATE_NONE) == GC_STATE_NONE)
    {
        VolatileStore(&m_gcStartSequence, m_gcStartSequence + 1);
        m_heap->Allocator()->ResetWorkChunkFailure();

        // Plan counts the allocations past the threshold that was in force at the start. It cannot be worked out later:
        // when memory is low, the threshold moves when the sweeping finishes and as it parks regions. (see Gen1BudgetAtTrigger)
        m_prevGen1Budget = gen1Trigger != SIZE_MAX ? gen1Trigger : Gen1BudgetAtTrigger();

        CollectionRequest& gen1Request = m_compactionRequests[0];
        CollectionRequest& gen2Request = m_compactionRequests[1];
        // Another GC may have completed newer requests between the snapshot and our start claim.
        gen1Request.m_started = max(gen1Requests, gen1Request.m_completed);
        gen2Request.m_started = max(gen2Requests, gen2Request.m_completed);
        m_trimRequest.m_started = max(trimRequests, m_trimRequest.m_completed);
        m_blockingRequests[0].m_started = max(blockingGen1Requests, m_blockingRequests[0].m_completed);
        m_blockingRequests[1].m_started = max(blockingGen2Requests, m_blockingRequests[1].m_completed);

        bool compactGen1 = gen1Request.m_started != gen1Request.m_completed;
        bool compactGen2 = gen2Request.m_started != gen2Request.m_completed;
        blockingGen2 = m_blockingRequests[1].m_started != m_blockingRequests[1].m_completed;
        m_forceBlocking = m_blockingRequests[0].m_started != m_blockingRequests[0].m_completed ||
                          blockingGen2;
        // A racing GC can finish the requests before our claim, leaving newState blocking without m_forceBlocking.
        // Keeping that decision only costs an unnecessary blocking collection.
        m_forceTrim = reason == gc_reason::reason_induced_aggressive ||
                      m_trimRequest.m_started != m_trimRequest.m_completed;
        m_forceCompact = reason == gc_reason::reason_induced_compacting ||
                         compactGen1 || compactGen2 || m_forceTrim;

        m_CurrentGcInfo = generation == 2 ? &m_lastTenuredGcInfo :&m_lastEphemeralGcInfo;
        m_CurrentGcInfo->m_condemnedGeneration = (uint8_t)generation;
        m_CurrentGcInfo->m_concurrent = m_gcState == GC_STATE_CONCURRENT;
        m_CurrentGcInfo->m_pauseDurations[1] = 0;

        if (m_forceTrim)
        {
            reason = gc_reason::reason_induced_aggressive;
        }
        else if (m_forceCompact)
        {
            reason = gc_reason::reason_induced_compacting;
        }
        else if (m_forceBlocking)
        {
            reason = gc_reason::reason_induced;
        }

        // reason_induced_noforce does not count - such a GC only starts when it is time anyway.
        m_isInduced = reason == gc_reason::reason_induced ||
                      reason == gc_reason::reason_induced_compacting ||
                      reason == gc_reason::reason_induced_aggressive;
        FIRE_EVENT(GCTriggered, (uint32_t)reason);

        // Order a Gen2 start after any in-flight budget notification, and announce a Gen2 that is not induced
        // if the budget check did not announce it already. Must run before anything can be marked.
        if (generation == 2 && VolatileLoad(&m_fgnPercent) != 0)
        {
            NotifyFullGCStart();
        }

        m_trimmer.SetStopSuggested();

        // Here we have a short window when other threads may notice that gc is in progress,
        // but will find no helping opportunities until we set m_condemnedGeneration.
        // that is ok.

        // in concurrent case there is an extra pass over stacks and handles
        // which happens before the blocking stage
        if (newState == GC_STATE_CONCURRENT)
        {
            m_ccStackMarkState = CC_MARK_STATE_NONE;
            IncrementRootScanTicket();
            m_concurrentCardsDone = (generation == 2);
            m_concurrentCleaningState = CC_CLEAN_STATE_NOT_READY;
            m_concurrentHandlesDone = false;
            SatoriHandlePartitioner::StartNextScan();
            m_activeWorkerFn = &SatoriRecycler::ConcurrentWorkerFn;
        }
        if (generation != 2)
        {
            IncrementCardScanTicket();
        }

        // publishing condemned generation will enable helping.
        // it should happen after the writes above.
        // just to make sure it is all published when the barrier is updated, which is fully synchronizing.
        VolatileStore(&m_condemnedGeneration, generation);

        // if we are doing blocking GC, just go and start it
        if (newState == GC_STATE_BLOCKING)
        {
            BlockingCollect();
            return false;
        }

        return true;
    }

    return false;
}

bool IsWorkerThread()
{
    return GCToEEInterface::WasCurrentThreadCreatedByGC();
}

// The ticks per millisecond are positive, so shifts divide them.
int64_t SatoriRecycler::HelpQuantumTimeStampTicks()
{
        return m_timeStampTicksPerMilli >>
            (IsWorkerThread() ?
                3:  // 125 usec
                6); // 15 usec
}

int64_t SatoriRecycler::HelpQuantumOsTicks()
{
        return m_osTicksPerMilli >>
            (IsWorkerThread() ?
                3:  // 125 usec
                6); // 15 usec
}

bool SatoriRecycler::HelpOnceCoreInner(bool minQuantum, bool& ranPrep, int& prepPriority, bool& scannedStacks, bool& waitingForDh)
{

    if (m_ccStackMarkState == CC_MARK_STATE_MARKING)
    {
        _ASSERTE(IsBarrierConcurrent());
        // help with marking stacks and f-queue, this is urgent since EE is stopped for this.
        BlockingMarkForConcurrentImpl();
        scannedStacks = true;
    }

    int64_t timeStamp = SatoriUtil::GetTimeStamp();
    int64_t deadline = timeStamp + (minQuantum ? 0: HelpQuantumTimeStampTicks());

    // this should be done before scanning stacks or cards
    // since the regions must be swept before we can use FindObject
    if (m_ccStackMarkState == CC_MARK_STATE_NONE)
    {
        if (DrainDeferredSweepQueueConcurrent(deadline))
        {
            return true;
        }
    }

    // make sure the barrier is toggled to concurrent before marking
    int origBarrierState = m_barrierState;
    if (origBarrierState != BARRIER_STATE_CONCURRENT)
    {
        // Toggling is a ProcessWide fence, which is expensive, and on some platforms
        // is serialized with other process-wide fences. There is no point in every helper
        // doing it, so claim the right to toggle and let just one thread do the work.
        // NB: the barrier could be in either of the two non-concurrent states and
        //     switching to concurrent stops skipping cards in any case, so we claim
        //     the switch from whatever non-concurrent state we have observed.
        if (origBarrierState != BARRIER_STATE_SWITCHING &&
            Interlocked::CompareExchange(&m_barrierState, BARRIER_STATE_SWITCHING, origBarrierState) == origBarrierState)
        {
            // No marking may start before the barrier is concurrent, so this is the place to select
            // incremental relocation candidates - before anything could be marked or recorded.
            SelectIncrementalRelocationCandidates();

            ToggleWriteBarrier(BARRIER_STATE_CONCURRENT, /* eeSuspended */ false);
            // the toggle above is a fence, so the switch is published to everyone by now.
            VolatileStore((int*)&m_barrierState, BARRIER_STATE_CONCURRENT);
        }
        else if (m_barrierState != BARRIER_STATE_CONCURRENT)
        {
            // Another thread is switching the barrier and we may not mark until that is done.
            // Rather than waiting for it, leave and come back later - there is more work to do.
            return true;
        }

        // otherwise the barrier became concurrent while we were checking - just continue.
    }

    // Ahead of the drain: this is the bulk of the roots in low latency mode, and getting them
    // in early is worth ~2x on the prep pause. Whatever is left when prep starts costs
    // EE-stopped time, and prep has to wait for us to get out of here as well.
    if (MarkDemotedInReusableConcurrent(deadline))
    {
        return true;
    }

    if (m_ccStackMarkState != CC_MARK_STATE_DONE)
    {
        MarkOwnStackOrDrainQueuesConcurrent(deadline);
    }

    if (AppThreadsShouldSuspend() && !IsWorkerThread())
    {
        // this is a mutator thread and we are suspending them, leave and suspend.
        return true;
    }

    if (MarkDemotedAndDrainQueuesConcurrent(deadline))
    {
        return true;
    }

    // Handles are claimed per partition and cards per group - neither has an inner deadline,
    // so an app thread may overshoot its quantum. Only low latency cares: otherwise a
    // compacting blocking GC dwarfs anything an app thread might overshoot here.
    // (while workers are active, low latency app threads help with card cleaning in short runs, see below)
    bool canTakeBigChunks = IsWorkerThread() || ActiveWorkers() == 0 || !IsLowLatencyMode();

    if (canTakeBigChunks)
    {
        if (!m_concurrentHandlesDone)
        {
            if (MarkHandles(deadline))
            {
                return true;
            }
            else
            {
                m_concurrentHandlesDone = true;
            }
        }

        if (!m_concurrentCardsDone)
        {
            _ASSERTE(m_condemnedGeneration != 2);
            if (MarkThroughCardsConcurrent(deadline))
            {
                return true;
            }
            else
            {
                m_concurrentCardsDone = true;
            }
        }
    }

    // if stacks are not marked yet, start suspending EE
    if (m_ccStackMarkState == CC_MARK_STATE_NONE)
    {
        // drain what the handle and card scans have queued first, so that their closure
        // is marked while the EE still runs. If that does not finish, come back later.
        if (DrainMarkQueuesConcurrent(nullptr, deadline))
        {
            return true;
        }

        // we may have skipped handles or cards above - prep must not start before those are done
        if (!m_concurrentHandlesDone || !m_concurrentCardsDone)
        {
            return true;
        }

        // only one thread will win and drive this stage, others may help.
        ranPrep = BlockingMarkForConcurrent(&prepPriority);
    }

    if (m_ccStackMarkState == CC_MARK_STATE_MARKING)
    {
        _ASSERTE(IsWorkerThread());
        // do not leave (and start blocking gc), come back and help
        return true;
    }

    // cleaning is per card group as well, but nothing below depends on it
    if (VolatileLoad(&m_concurrentCleaningState) == CC_CLEAN_STATE_CLEANING)
    {
        if (!canTakeBigChunks)
        {
            // help with cleaning in short runs, without claiming any groups.
            // the claimers will complete the cleaning, we just may not be one of them.
            if (!CleanCardsConcurrent(deadline, /* claiming */ false))
            {
                DrainMarkQueuesConcurrent(nullptr, deadline);
            }

            return true;
        }

        if (CleanCardsConcurrent(deadline))
        {
            return true;
        }

        // the cleaning has marked what it could, which makes more primaries reachable
        if (MarkDependentHandlesConcurrent(deadline, &waitingForDh))
        {
            return true;
        }

        m_concurrentCleaningState = CC_CLEAN_STATE_DONE;
    }

    // if queues are empty we see no more work.
    // whatever we skipped above is still work, even if not ours to do.
    return DrainMarkQueuesConcurrent(nullptr, deadline) ||
        !m_concurrentHandlesDone ||
        !m_concurrentCardsDone;
}

bool SatoriRecycler::HelpOnceCore(bool minQuantum, bool* pScannedStacks, bool* pWaitingForDh)
{
    if (m_condemnedGeneration == 0)
    {
        // GC has not started yet, come again later.
        return true;
    }

    // paired with m_noWorkSince, which gates completion below - the OS timer
    // so that a stalled inline counter cannot suppress it
    int64_t start = minipal_hires_ticks();

    bool moreWork = !m_concurrentCardsDone ||
        !m_concurrentHandlesDone ||
        m_ccStackMarkState != CC_MARK_STATE_DONE ||
        m_concurrentCleaningState == CC_CLEAN_STATE_CLEANING ||
        !m_workList->IsEmpty();

    // set if this thread drives the marking of stacks, see BlockingMarkForConcurrent
    bool ranPrep = false;
    int prepPriority = 0;
    bool scannedStacks = false;
    bool waitingForDh = false;

    if (moreWork && m_concurrentCleaningState != CC_CLEAN_STATE_WAIT_FOR_HELPERS)
    {
        Interlocked::Increment(&m_ccHelpersNum);
        if (m_concurrentCleaningState != CC_CLEAN_STATE_WAIT_FOR_HELPERS)
        {
            moreWork = HelpOnceCoreInner(minQuantum, ranPrep, prepPriority, scannedStacks, waitingForDh);
        }
        Interlocked::Decrement(&m_ccHelpersNum);
    }

    if (pScannedStacks != nullptr)
    {
        *pScannedStacks = scannedStacks;
    }

    if (pWaitingForDh != nullptr)
    {
        *pWaitingForDh = waitingForDh;
    }

    if (!moreWork)
    {
        int stackMarkState = m_ccStackMarkState;
        if (stackMarkState == CC_MARK_STATE_NONE || stackMarkState == CC_MARK_STATE_MARKING)
        {
            // Stacks are about to be marked, or are being marked. We will be needed there, so stay around.
            // Do not tell new helpers to not enter - that would keep them out of marking stacks, and cleaning
            // could not start before stacks are done anyway, since the marking thread counts as a helper.
            //
            // Not while EE is being suspended though. There is nothing to do until it is, and spinning here takes
            // CPUs from the app threads that need to run to a safe point, which makes the suspension slow.
            // The suspending thread invites helpers when stacks can be marked.
            moreWork = true;
        }
        else if (stackMarkState == CC_MARK_STATE_DONE &&
            m_concurrentCleaningState == CC_CLEAN_STATE_NOT_READY)
        {
            // did not try to clean yet, tell new helpers to not enter.
            // there will be more work soon.
            moreWork = true;
            Interlocked::CompareExchange(&m_concurrentCleaningState, CC_CLEAN_STATE_WAIT_FOR_HELPERS, CC_CLEAN_STATE_NOT_READY);
        }
    }

    // we need the helpers to be out before cleaning as we need to switch scan ticket
    // and we need to read the state before reading the helper count
    if (VolatileLoad(&m_concurrentCleaningState) == CC_CLEAN_STATE_WAIT_FOR_HELPERS)
    {
        // we can't help at this time, but there is more work.
        moreWork = true;

        // if we see no workers after seeing the wait state, the worker count is effectively 0
        // as new worker will check the state after incrementing m_ccHelpersNum and not start helping if sees the state.
        int ccHelpersNum = m_ccHelpersNum;

        // last helper initiates cleaning
        if (ccHelpersNum == 0 &&
            Interlocked::CompareExchange(&m_concurrentCleaningState, CC_CLEAN_STATE_SETTING_UP, CC_CLEAN_STATE_WAIT_FOR_HELPERS) == CC_CLEAN_STATE_WAIT_FOR_HELPERS)
        {
            IncrementCardScanTicket();
            // the dependent handle rounds follow the cleaning. Nothing is claimed until the first round starts.
            m_ccDhRound = 0;
            m_ccDhFinished = 0;
            m_ccDhMarked = 0;
            m_ccDhNext = SatoriHandlePartitioner::PartitionCount() + 1;
            m_ccDhState = CC_DH_STATE_IDLE;
            // Publish the ticket before a helper can start cleaning.
            VolatileStore((int*)&m_concurrentCleaningState, (int)CC_CLEAN_STATE_CLEANING);
            // The helpers that could not help while we waited for them have left and are likely asleep by now.
            // App threads keep dirtying cards while we clean, so bring the workers in at once rather than one invite
            // at a time. Those that find no work go back to sleep.
            AskForHelpAll();
        }
    }

    if (ranPrep)
    {
        // We no longer count as a helper, and if we were the last one, the cleaning has started.
        // Now the app threads we restarted may preempt us.
        SatoriUtil::RestoreCurrentThreadPriority(prepPriority);
    }

    // If we are done cleaning and see no work, start blocking collection.
    // Never with minQuantum - that is the thread that suspended EE for marking stacks and is waiting for the other
    // markers. Cleaning cannot be done while that thread counts as a helper anyway, this just makes sure.
    if (!minQuantum &&
        m_concurrentCleaningState == CC_CLEAN_STATE_DONE &&
        m_workList->IsEmpty())
    {
        // was it long enough since last time we saw work?
        // Helpers that are still inside could be in the middle of something that produces more work, like a card group,
        // so then we wait longer. How long does not depend on which thread checks.
        int64_t quietTicks = m_ccHelpersNum > 0 ?
            m_osTicksPerMilli / 2 :     // 500 usec, 4 worker quanta
            m_osTicksPerMilli / 16;     // 62.5 usec, 4 app thread quanta
        if (start - m_noWorkSince > quietTicks)
        {
            // no work for a while, seems like we are done
            // we may have some helpers draining long chains and not sharing anything
            // in such degenerate case we still may want to wrap it up and and block.
            if (Interlocked::CompareExchange(&m_gcState, GC_STATE_BLOCKING, GC_STATE_CONCURRENT) == GC_STATE_CONCURRENT)
            {
                BlockingCollect();
            }
        }
    }

    return moreWork || !m_workList->IsEmpty();
}

bool SatoriRecycler::HelpOnce(bool waitForGC)
{
    _ASSERTE(!IsWorkerThread());

    bool moreWork = false;
    int gcState = m_gcState;
    if (gcState != GC_STATE_NONE)
    {
        if (gcState == GC_STATE_CONCURRENT &&
            (waitForGC || SatoriUtil::IsPacingEnabled() || ActiveWorkers() == 0) &&
            m_condemnedGeneration != 0)
        {
            int64_t start = minipal_hires_ticks();

            moreWork = HelpOnceCore(/*minQuantum*/ false);
            if (moreWork)
            {
                m_noWorkSince = minipal_hires_ticks();

                // We leave after a short quantum. If we leave work to share, make sure a worker comes for it.
                if (!m_workList->IsEmpty())
                {
                    MaybeAskForHelp();
                }
            }
            else
            {
                // TODO: VS is this possible? should we do something like block?
                //if (!moreWork && start - m_noWorkSince > m_osTicksPerMilli)
                //{
                //    printf("PANIC\n");
                //}
            }

            // Check if we need to pace. Even if we see more work, it could be not a timeout.
            // Only makes sense if we can use extra workers.
            if (!waitForGC && IsLowLatencyMode() && MaxWorkers() > 0 && m_gcState == GC_STATE_CONCURRENT)
            {
                // if we did not use all the quantum in Low Latency mode,
                // consume what roughly remains for pacing reasons.
                int64_t deadline = start + HelpQuantumOsTicks() / 2;
                int iters = 1;
                while (minipal_hires_ticks() < deadline &&
                    !AppThreadsShouldSuspend())
                {
                    iters *= 2;
                    for (int i = 0; i < iters; i++)
                    {
                        YieldProcessor();
                    }
                }
            }
        }

    }
    else if (!m_deferredSweepRegions->IsEmpty() || !m_deferredHandleFrees.IsEmpty())
    {
        int64_t timeStamp = SatoriUtil::GetTimeStamp();
        int64_t deadline = timeStamp + HelpQuantumTimeStampTicks();
        moreWork = DrainDeferredSweepQueueConcurrent(deadline);
    }

    if (gcState != GC_STATE_NONE || waitForGC)
    {
        GCToEEInterface::GcPoll();
    }

    return moreWork;
}

// Concurrent work is shared through the work list and the helpers that make work available invite
// others (see the callers of MaybeAskForHelp). Thus a worker that finds work keeps working here and
// invites another worker only when it sees work to share, and a worker that cannot help now leaves.
// It will be invited when there is work again.
// The concurrent phase ends when helping sees no work for a while, so while the phase lasts, one
// worker that finds no work stays and polls - until there is work again or the phase is over.
void SatoriRecycler::ConcurrentWorkerFn()
{
    // Serve only the GC that we joined. This thread could run the blocking stage of this GC
    // when it sees the concurrent work done, and another GC could start right after that.
    size_t gcStartSequence = VolatileLoad(&m_gcStartSequence);
    bool polling = false;

    while (m_gcState == GC_STATE_CONCURRENT && VolatileLoad(&m_gcStartSequence) == gcStartSequence)
    {
        bool scannedStacks = false;
        bool waitingForDh = false;
        if (HelpOnceCore(/*minQuantum*/ false, &scannedStacks, &waitingForDh))
        {
            m_noWorkSince = minipal_hires_ticks();

            // Nobody can help while we wait for helpers to leave before cleaning.
            // The helper that leaves last starts cleaning and invites helpers.
            int cleaningState = m_concurrentCleaningState;
            if (cleaningState == CC_CLEAN_STATE_WAIT_FOR_HELPERS ||
                cleaningState == CC_CLEAN_STATE_SETTING_UP)
            {
                break;
            }

            if (!m_workList->IsEmpty())
            {
                MaybeAskForHelp();
            }
            else if ((waitingForDh &&
                      VolatileLoad(&m_ccDhState) == CC_DH_STATE_SCANNING &&
                      VolatileLoad(&m_ccDhNext) == SatoriHandlePartitioner::PartitionCount()) ||
                     (scannedStacks && m_ccStackMarkState == CC_MARK_STATE_MARKING))
            {
                // Nothing left for this worker to claim right now: either another thread is
                // finishing the last dependent-handle partition, or we have marked the stacks
                // that we could claim and the prep thread will invite helpers on RestartEE.
                break;
            }

            continue;
        }

        int cleaningState = VolatileLoad(&m_concurrentCleaningState);
        if (cleaningState == CC_CLEAN_STATE_CLEANING)
        {
            // Cleaning became runnable after HelpOnceCore looked - go back in and help.
            continue;
        }

        if (cleaningState != CC_CLEAN_STATE_DONE)
        {
            // NOT_READY, WAIT_FOR_HELPERS, or SETTING_UP: nothing to do right now,
            // and the thread that advances the phase invites helpers when work is ready.
            break;
        }

        // In CC_CLEAN_STATE_DONE somebody needs to check for more work and for the completion
        // condition while GC_STATE_CONCURRENT. One worker is enough for that.
        // NB: the poller of the previous GC may not have let go yet - it could be the thread that ran the blocking stage
        //     of that GC. Thus a worker claims polling for the GC that it serves, not just a flag.
        //     GC start sequences only grow, so a claim for a later GC is never replaced with one for an earlier GC.
        if (!polling)
        {
            size_t pollingGc = m_ccPollingGc;
            while (pollingGc < gcStartSequence && VolatileLoad(&m_gcStartSequence) == gcStartSequence)
            {
                size_t observed = Interlocked::CompareExchange(&m_ccPollingGc, gcStartSequence, pollingGc);
                if (observed == pollingGc)
                {
                    polling = true;
                    break;
                }

                // the previous poller let go, or another worker claimed polling. Look again.
                pollingGc = observed;
            }

            if (!polling)
            {
                break;
            }
        }

        // The completion needs at least 62.5 usec without work, so a few microseconds between checks is often enough.
        // Let a ready thread run meanwhile, if there is one on this CPU. App threads may need the CPU more than we do.
        // We may not get the CPU back for a whole quantum then, so do not count as active while we yield - if another
        // thread starts the blocking stage meanwhile, the blocking stage waits for the active workers to leave.
        // We cannot take an invite while we yield either, so count as busy-inactive meanwhile.
        // NB: the blocking stage changes the GC state before it waits for active workers, and we look at the state after
        //     we count as active again. Both sides have full fences in between, thus either the blocking stage waits for us,
        //     or we see the state change and leave without helping.
        AdjustWorkerState(WORKER_ONE_BUSY_INACTIVE - WORKER_ONE_ACTIVE);
        GCToOSInterface::YieldThread(0);
        AdjustWorkerState(WORKER_ONE_ACTIVE - WORKER_ONE_BUSY_INACTIVE);

        int64_t pollDeadline = minipal_hires_ticks() + m_osTicksPerMicro * 4;
        while (m_gcState == GC_STATE_CONCURRENT && minipal_hires_ticks() < pollDeadline)
        {
            YieldProcessor();
        }
    }

    if (polling)
    {
        // let go, unless a worker of a later GC has claimed polling already
        Interlocked::CompareExchange(&m_ccPollingGc, (size_t)0, gcStartSequence);
    }
}

class MarkContext
{
    friend class SatoriRecycler;

public:
    MarkContext(SatoriRecycler* recycler)
        : m_WorkChunk()
    {
        m_recycler = recycler;
        m_condemnedGeneration = recycler->m_condemnedGeneration;
        m_heap = recycler->m_heap;
        m_marked = 0;
    }

    void PushToMarkQueues(SatoriObject* o)
    {
        if (m_WorkChunk && m_WorkChunk->TryPush(o))
        {
            return;
        }

        m_recycler->PushToMarkQueuesSlow(m_WorkChunk, o);
    }

    void MarkAndPush(SatoriObject* o, SatoriRegion* region)
    {
        _ASSERTE(o->Size() > 0);
        if (!o->IsMarkedAtomic())
        {
            uint16_t candidateIndex = region->RelocationCandidateIndex();
            if (candidateIndex != 0)
            {
                if (!o->TrySetMarkedAtomic())
                {
                    return;
                }

                m_recycler->CountDirectCandidateMark(candidateIndex, o);
            }
            else
            {
                o->SetMarkedAtomic();
            }

            PushToMarkQueues(o);
        }
    }

private:
    int m_condemnedGeneration;
    SatoriWorkChunk* m_WorkChunk;
    SatoriHeap* m_heap;
    SatoriRecycler* m_recycler;
    // the secondaries that MarkDhSecondaryConcurrent marked
    size_t m_marked;
};

void SatoriRecycler::BlockingMarkForConcurrentImpl()
{
    int priority = SatoriUtil::BoostCurrentThreadPriority();
    Interlocked::Increment(&m_ccStackMarkingThreadsNum);
    // check state again it could have changed if there were no marking threads
    if (m_ccStackMarkState == CC_MARK_STATE_MARKING)
    {
        MarkAllStacksFinalizationAndDemotedRoots();
    }

    Interlocked::Decrement(&m_ccStackMarkingThreadsNum);
    SatoriUtil::RestoreCurrentThreadPriority(priority);
}

/* static */
void SatoriRecycler::ConcurrentPhasePrepFn(gc_alloc_context* gcContext, void* param)
{
    SatoriAllocationContext* context = (SatoriAllocationContext*)gcContext;
    MarkContext* markContext = (MarkContext*)param;
    SatoriRecycler* recycler = markContext->m_recycler;

    SatoriRegion* region = context->RegularRegion();
    if (region)
    {
        region->StopEscapeTracking();

        if (region->HasUnmarkedDemotedObjects())
        {
            recycler->MarkDemoted(region, markContext);
        }
    }

    region = context->LargeRegion();
    if (region && region->HasUnmarkedDemotedObjects())
    {
        recycler->MarkDemoted(region, markContext);
    }
}

// Returns true if this thread drove the stage. It then still runs at a boosted priority, which the caller restores
// to *pPriority once it no longer counts as a helper.
bool SatoriRecycler::BlockingMarkForConcurrent(int* pPriority)
{
    int targetState = CC_MARK_STATE_SUSPENDING_EE;
    if (Interlocked::CompareExchange(&m_ccStackMarkState, CC_MARK_STATE_SUSPENDING_EE, CC_MARK_STATE_NONE) == CC_MARK_STATE_NONE)
    {
        // The state is published by the CAS above, so filtering that starts from now on will
        // see it and do nothing. Wait for the ones already inside to leave before touching the
        // queues. A filterer leaves when its quantum runs out, after the region in hand, so the
        // wait is normally short and is not a part of the pause.
        // One that is still inside after 250 usec was likely preempted by app threads, which keep
        // running until suspended. Suspend them to free the CPUs, then finish the wait.
        int64_t spinDeadline = SatoriUtil::GetTimeStamp() + (m_timeStampTicksPerMilli >> 2);
        int spins = 0;
        while (m_reusableFilterThreadsNum)
        {
            YieldProcessor();
            if ((++spins & 127) == 0 && (SatoriUtil::GetTimeStamp() - spinDeadline) > 0)
            {
                break;
            }
        }

        size_t blockingStart = minipal_hires_ticks();
        int priority = SatoriUtil::BoostCurrentThreadPriority();
        GCToEEInterface::SuspendEE(SUSPEND_FOR_GC_PREP);

        // This thread may run at a raised priority now. Let a filterer that is ready on this CPU have it.
        while (m_reusableFilterThreadsNum)
        {
            YieldProcessor();
            if ((++spins & 127) == 0)
            {
                GCToOSInterface::YieldThread(0);
            }
        }

        // The barrier became concurrent while EE was running. EE is suspended now anyway, so let it switch to
        // a barrier that assumes concurrent marking rather than checks the barrier state.
        // The blocking collection switches the barrier back, when it changes the barrier state.
        _ASSERTE(IsBarrierConcurrent());
        ToggleWriteBarrier(BARRIER_STATE_CONCURRENT, /* eeSuspended */ true, /* isFullGc */ m_condemnedGeneration == 2);

        // the concurrent pass has already filtered what is in the alternate, make it usable again.
        // whatever is left in m_reusableRegions it did not reach - the loop below will filter that.
        SatoriShardedRegionQueue* leftovers = m_reusableRegions;
        m_reusableRegions = m_reusableRegionsAlternate;
        m_reusableRegionsAlternate = leftovers;

        // signal to everybody to start marking roots
        // NB: not MaybeAskForHelp - the helpers that left while EE was suspending may still count as active.
        VolatileStore((int*)&m_ccStackMarkState, CC_MARK_STATE_MARKING);
        if (m_activeWorkerFn)
        {
            AskForHelp();
        }

        // mark demoted regions if any attached to thread contexts
        MarkContext c(this);
        GCToEEInterface::GcEnumAllocContexts(ConcurrentPhasePrepFn, &c);
        if (c.m_WorkChunk != nullptr)
        {
            m_workList->Push(c.m_WorkChunk);
        }

        // now join everybody else and mark some roots
        MarkAllStacksFinalizationAndDemotedRoots();

        // done, wait for marking to finish and restart EE
        Interlocked::Exchange(&m_ccStackMarkState, CC_MARK_STATE_DONE);
        while (m_ccStackMarkingThreadsNum)
        {
            // All stacks are claimed, so the other markers should be done soon - poll aggressively.
            // Help with a chunk of work to not spin uselessly, but only if there is some. Entering as a helper
            // is interlocked traffic, which could delay the markers that we are waiting for.
            // NB: the head of the work list is volatile, thus the check is not hoisted out of the loop.
            if (m_workList->IsEmpty() || !HelpOnceCore(/*minQuantum*/ true))
            {
                YieldProcessor();
            }
        }

        _ASSERTE(m_reusableRegionsAlternate->IsEmpty());

        size_t blockingDuration = (minipal_hires_ticks() - blockingStart);
        m_CurrentGcInfo->m_pauseDurations[1] = blockingDuration / m_osTicksPerMicro;
        m_gcAccmulatingDurationUsecs[m_condemnedGeneration] += blockingDuration / m_osTicksPerMicro;
        UpdateGcCounters(blockingStart);

        GCToEEInterface::RestartEE(false);

        // Helpers leave when they have marked the stacks that they could claim.
        // Invite them back if the roots that we found are still waiting to be marked through.
        // NB: not MaybeAskForHelp - the helpers that are leaving may still count as active.
        if (!m_workList->IsEmpty() && m_activeWorkerFn)
        {
            AskForHelp();
        }

        // Not restoring the priority yet. The cleaning cannot start while we count as a helper, and the app threads
        // that were just restarted would preempt us, often for a scheduler quantum.
        *pPriority = priority;
        return true;
    }

    return false;
}

int SatoriRecycler::MaxWorkers()
{
    int workerCount = SatoriUtil::MaxWorkersCount();
    if (workerCount < 0)
    {
        int cpuCount = GCToEEInterface::GetCurrentProcessCpuCount();

        // TUNING: should this be more dynamic? check CPU load and such.
        workerCount = cpuCount - 1;
        if (!IsBlockingPhase() && IsLowLatencyMode())
        {
            workerCount = (cpuCount + 1) / 2;
        }
    }

    return min(workerCount, (int)WORKER_COUNT_MASK);
}

void SatoriRecycler::MaybeAskForHelp()
{
    if (m_activeWorkerFn && ActiveWorkers() < MaxWorkers())
    {
        AskForHelp();
    }
}

void SatoriRecycler::AskForHelp()
{
    AskForHelpCore(/* wakeAll */ false);
}

// Like MaybeAskForHelp, but wakes all sleeping workers rather than one, when a lot of work becomes available
// at once and workers joining one at a time would be too slow. Workers that find no work go back to sleep.
// NB: this is a handoff - the workers that left because they could not help may still count as active,
//     so unlike MaybeAskForHelp this does not skip the invite when the active workers seem to be enough.
void SatoriRecycler::AskForHelpAll()
{
    if (m_activeWorkerFn)
    {
        AskForHelpCore(/* wakeAll */ true);
    }
}

void SatoriRecycler::AskForHelpCore(bool wakeAll)
{
    bool wakeOne = false;
    bool createWorker = false;
    int maxWorkers = -1;

    size_t state = VolatileLoad(&m_workerState);
    for (;;)
    {
        size_t next = state | WORKER_STATE_SIGNALED;
        wakeOne = false;
        createWorker = false;

        int total = WorkerTotal(state);
        int active = WorkerActive(state);
        int spinning = WorkerSpinning(state);
        int available = WorkerAvailable(state);

        if (wakeAll)
        {
            next |= WORKER_STATE_WOKEN;
        }
        else if (!(state & (WORKER_STATE_SIGNALED | WORKER_STATE_WOKEN)) && spinning == 0 && available > 0)
        {
            // We are signaling the gate from 0 to 1 with no spinners and no wake already in flight,
            // so the available workers are waiting on m_workerGate.
            next |= WORKER_STATE_WOKEN;
            wakeOne = true;
        }

        // If all registered workers are active, create another one up to MaxWorkers.
        // NB: unlike available == 0, this ignores busy-inactive workers: the poller looks idle while it yields,
        //     and so does a worker running the blocking stage. Neither is a reason to spawn another worker.
        if (active == total)
        {
            if (maxWorkers < 0)
            {
                maxWorkers = MaxWorkers();
            }

            if (total < maxWorkers)
            {
                next += WORKER_ONE_TOTAL + WORKER_ONE_BUSY_INACTIVE;
                createWorker = true;
            }
        }

        if (next == state)
        {
            if (wakeAll)
            {
                MemoryBarrier();
            }

            break;
        }

        if (TryUpdateWorkerState(next, state))
        {
            break;
        }
    }

    if (wakeAll)
    {
        m_workerGate.WakeAll();
    }
    else if (wakeOne)
    {
        m_workerGate.WakeOne();
    }

    if (createWorker)
    {
        if (!GCToEEInterface::CreateThread(WorkerThreadMainLoop, this, false, "Satori GC Worker Thread"))
        {
            AdjustWorkerState(0 - (WORKER_ONE_TOTAL + WORKER_ONE_BUSY_INACTIVE));
        }
    }
}

// Invites a helper, but only the first time a worker finds work.
//
// Invites cascade: a helper that joins and finds work assumes there is more and invites the next one.
// A worker that keeps finding more work does not need to ask again, so handle scanning invites on
// the first claimed partition only. Claiming the last available partition invites as well, which is
// one redundant invite at most and is not worth checking for.
//
// Workers that produce a lot of shareable work, such as publishing a work chunk, may still ask when they do.
void SatoriRecycler::MaybeAskForHelpOnce(bool& askedForHelp)
{
    if (!askedForHelp)
    {
        askedForHelp = true;
        MaybeAskForHelp();
    }
}

void SatoriRecycler::RequestCollection(CollectionRequest* request, size_t requestNumber)
{
    size_t requested = VolatileLoad(&request->m_requested);
    while (requested < requestNumber)
    {
        size_t previous = Interlocked::CompareExchange(&request->m_requested, requestNumber, requested);
        if (previous == requested)
        {
            return;
        }

        requested = previous;
    }
}

void SatoriRecycler::Collect(int generation, bool force, bool blocking, bool compact, bool aggressive, bool endsNoGcRegion)
{
    _ASSERTE(generation == 1 || generation == 2);

    // only blocked & forced GC is strictly observable - via finalization.
    // otherwise it is kind of a suggestion to maybe start collecting

    // same as in the stock GC, the request to compact or to trim is carried by the reason
    gc_reason reason = aggressive ?
        gc_reason::reason_induced_aggressive :
        compact ?
            gc_reason::reason_induced_compacting :
            (force ? gc_reason::reason_induced : gc_reason::reason_induced_noforce);

    if (!force)
    {
        // just check if it is time
        // NB: a no-GC region stays, TryStartGC does not start a GC while a region blocks collections.
        MaybeTriggerGC(reason);
        return;
    }

    if (!endsNoGcRegion)
    {
        // An OS low-memory notification does not end a no-GC region. It is only a hint, which the OS repeats while memory stays low,
        // so it is dropped while a region blocks collections, or while a region starts or ends. (m_noGcLock is held then)
        // Otherwise it holds m_noGcLock until it has collected, so no region starts meanwhile: its requests never outlive it into
        // the first GC after a region.
        if (m_noGcLock.TryEnter())
        {
            // With the lock, a region that blocks collections is active.
            if (!NoGcBlocksCollections())
            {
                CollectForced(generation, blocking, compact, aggressive, reason);
            }

            m_noGcLock.Leave();
        }

        return;
    }

    CollectForced(generation, blocking, compact, aggressive, reason);
}

// Before an allocation that failed for lack of memory tries once more. (see SatoriGC::Alloc) Same as in the stock GC, it compacts
// and releases all free memory, unless a GC has done that since the allocation started. (trimCount)
// The app did not ask for this GC, so it does not end a no-GC region: while a region blocks collections, nothing is collected
// and the allocation is likely to fail. An allocation over the allowance has ended the region already. (see CheckNoGcAllowance)
// Unlike a low-memory request (see Collect), it waits for m_noGcLock rather than drop the GC: the holder may be starting a region,
// or collecting for the same reason, and the allocation should not fail because of that. No region starts until it has collected.
void SatoriRecycler::CollectBeforeOutOfMemory(size_t trimCount)
{
    // The caller is in the cooperative mode.
    EnterNoGcLockCooperative();
    if (!NoGcBlocksCollections() && GetTrimCount() == trimCount)
    {
        CollectForced(2, /* blocking */ true, /* compact */ true, /* aggressive */ true, gc_reason::reason_induced_aggressive);
    }

    m_noGcLock.Leave();
}

void SatoriRecycler::CollectForced(int generation, bool blocking, bool compact, bool aggressive, gc_reason reason)
{
    size_t requestNumber = VolatileLoad(&m_gcStartSequence) + 1;

    CollectionRequest* blockingRequest = blocking ? &m_blockingRequests[generation - 1] : nullptr;
    CollectionRequest* request = aggressive ? &m_trimRequest :
        compact ? &m_compactionRequests[generation - 1] : blockingRequest;
    if (request != nullptr)
    {
        RequestCollection(request, requestNumber);
    }
    if (blockingRequest != nullptr && blockingRequest != request)
    {
        RequestCollection(blockingRequest, requestNumber);
    }

    auto requestsCompleted = [&]()
    {
        return request != nullptr && VolatileLoad(&request->m_completed) >= requestNumber &&
            (blockingRequest == nullptr || VolatileLoad(&blockingRequest->m_completed) >= requestNumber);
    };

    uint32_t idlePasses = 0;
    do
    {
        if (requestsCompleted())
        {
            break;
        }

        // A blocking request retries if a region starts between this check and TryStartGC.
        // A low-memory request, or one before an allocation fails, holds m_noGcLock, so no region starts meanwhile.
        // (see Collect and CollectBeforeOutOfMemory)
        if (NoGcBlocksCollections())
        {
            EnterNoGcLockCooperative();

            // While we waited for the lock, a collection could satisfy the request and a new region could start.
            bool completed = requestsCompleted();
            if (!completed && IsNoGcRegionActive())
            {
                TearDownNoGcRegion(NOGC_ENDED_EARLY, end_no_gc_induced, /* callbackDue */ false);
            }

            m_noGcLock.Leave();
            if (completed)
            {
                break;
            }
        }

        TryStartGC(generation, reason);
        if (!HelpOnce(/* waitForGC */ blocking) && blocking)
        {
            YieldProcessor();
            if ((++idlePasses & 127) == 0)
            {
                GCToOSInterface::YieldThread(0);
            }
        }
        else
        {
            idlePasses = 0;
        }
    } while (blocking && !requestsCompleted());
}

bool SatoriRecycler::IsBlockingPhase()
{
    return m_gcState == GC_STATE_BLOCKED;
}

// The pause of a Gen2 that relocates incrementally, or may - it has candidates and still records references to them.
// The phases of incremental relocation are short and parallel and must fit its budget, so helpers that wake late cost it
// the most. In other pauses long spins cost more than late wakes: frequent pauses add up to a lot of CPU, and apps with
// few threads ran slower with them.
bool SatoriRecycler::IsIncrementalRelocationPause()
{
    return IsBlockingPhase() &&
        (m_incrRecording || VolatileLoadWithoutBarrier(&m_isIncrementalRelocation));
}

void SatoriRecycler::WaitForTrimmerToStop()
{
    _ASSERTE(IsBlockingPhase());
    m_trimmer.WaitForStop();
}

// checkMemory is false when the caller checks the memory next, for the size of what it allocates. (see SatoriAllocator::AllocHuge)
void SatoriRecycler::MaybeTriggerGC(gc_reason reason, bool checkMemory)
{
    // A full GC notification does not start a GC, so the GC rate does not hold it back.
    // It also comes before a GC that this call may start.
    MaybeCheckFullGCApproach();

    // Nor does the GC rate hold back a check of the memory, when it is due.
    if (checkMemory)
    {
        CheckMemoryBeforeAlloc(0);
    }

    int generation = 0;

    if (GetNowMillis() < m_gcNextTimeTarget)
    {
        // too early
        return;
    }

    size_t gen1Trigger = Gen1BudgetAtTrigger();
    if (m_gen1AddedSinceLastCollection > gen1Trigger)
    {
        generation = 1;
    }

    // gen2 allocations are rare and do not count towards gen1 budget since gen1 will not help with that
    // they can be big though, so check if by any chance gen2 allocs alone pushed us over the limit
    if (Gen2DirectAllocPressure() > m_totalLimit)
    {
        generation = 2;
    }

    if (generation != 0)
    {
        TryStartGC(generation, reason, gen1Trigger);
    }

    HelpOnce();
}

// Returns the memory that is available above the reserve, and in *toLimit what is available up to the limit, and in *total the limit.
// The reserve is the physical memory above the high memory threshold. With a hard limit, the heap also keeps a fixed part of the limit free.
static size_t GetAvailableMemory(SatoriHeap* heap, size_t* total, size_t* toLimit)
{
    bool isRestricted;
    uint64_t limit = SatoriUtil::PhysicalMemoryLimit(&isRestricted);
    uint64_t available;
#ifdef TARGET_WINDOWS
    uint64_t availableCommit;
    GCToOSInterface::GetMemoryStatus(0, nullptr, &available, &availableCommit);
#else
    GCToOSInterface::GetMemoryStatus(0, nullptr, &available, nullptr);
#endif

    if (isRestricted)
    {
        uint64_t restrictedAvailable;
        GCToOSInterface::GetMemoryStatus(limit, nullptr, &restrictedAvailable, nullptr);
        available = min(available, restrictedAvailable);
    }

    uint32_t reservePercent = 100u - SatoriUtil::HighMemoryPercent();
    uint64_t reserve = limit * reservePercent / 100;
    uint64_t aboveReserve = available > reserve ? available - reserve : 0;

#ifdef TARGET_WINDOWS
    // Windows reports commit headroom; Unix reports free swap, which is not a commit limit.
    available = min(available, availableCommit);
    aboveReserve = min(aboveReserve, availableCommit);
#endif

    size_t hardLimit = heap->HardLimit();
    if (hardLimit != 0)
    {
        // The high memory threshold is about the physical memory, and does not move this. The stock GC also has fixed points
        // below the hard limit.
        const uint32_t hardReservePercent = 5;
        size_t committed = heap->GetBytesCommitted();
        uint64_t toHardLimit = hardLimit > committed ? hardLimit - committed : 0;
        uint64_t hardReserve = (uint64_t)hardLimit * hardReservePercent / 100;
        limit = min(limit, (uint64_t)hardLimit);
        available = min(available, toHardLimit);
        aboveReserve = min(aboveReserve, toHardLimit > hardReserve ? toHardLimit - hardReserve : 0);
    }

    *total = (size_t)limit;
    *toLimit = (size_t)available;
    return (size_t)aboveReserve;
}

// Reads the memory status, and sets when CheckMemoryBeforeAlloc reads it again: when the heap has committed half of what is available.
// Returns the memory available above the reserve, and in *total the limit, and in *toLimit what is available up to the limit.
size_t SatoriRecycler::CheckAvailableMemory(size_t* total, size_t* toLimit)
{
    // The limit can change while this reads it. The change makes the check due, and what is set here for the old limit must not
    // put it off again. The count goes up after the limit changes, so if it is the same after the store below, the store came
    // before the change made the check due, or the limit read here is the new one. (see InvalidateMemoryCheck)
    // NB: the acquire keeps the limit read after the count. What reads the threshold only compares it, so its stores need no barrier.
    size_t limitChanges = VolatileLoad(&m_memoryLimitChanges);
    size_t available = GetAvailableMemory(m_heap, total, toLimit);
    VolatileStoreWithoutBarrier(&m_memoryCheckAt, m_heap->GetBytesCommitted() + max(available / 2, (size_t)Satori::REGION_SIZE_GRANULARITY));

    // the store before the read
    MemoryBarrier();
    if (VolatileLoadWithoutBarrier(&m_memoryLimitChanges) != limitChanges)
    {
        VolatileStoreWithoutBarrier(&m_memoryCheckAt, (size_t)0);
    }

    return available;
}

// Whether CheckMemoryBeforeAlloc reads the memory status before an allocation of this size.
bool SatoriRecycler::IsMemoryCheckDue(size_t allocSize)
{
    return m_heap->GetBytesCommitted() + allocSize >= VolatileLoadWithoutBarrier(&m_memoryCheckAt);
}

// A GC reads the memory status when it starts, and the allocations until the next GC can take much more than was available then.
// So the status is read again when the heap has committed half of what was available at the last read, or before a huge allocation
// that would commit more than that, or after the limit changes. (see SatoriGC::RefreshMemoryLimit) A huge allocation that a free run
// can take with nothing to commit does not check. (see SatoriAllocator::AllocHuge)
// If the allocation would not fit below the limit, a GC that compacts and releases all free memory
// runs before it. Such a GC is not run when the heap has committed nothing since the last one: it would not make room either, and
// the retry of a failed allocation would collect after the GC of the first try. (see SatoriGC::Alloc)
// If the allocation would only go into the reserve, a GC starts, unless the last one found the memory low already: the GCs at low
// memory come as the allocations take what is available and what the GCs park, and the trimmer releases the free memory that
// they do not need. (see AdjustHeuristics) A GC that released all free memory here would only have the heap commit it again,
// and a heap that stays in the reserve would do that over and over. The stock GC also releases the free memory at a pace,
// and (Server GC) all of it at once only before an allocation fails, or when the OS says that the memory is low.
void SatoriRecycler::CheckMemoryBeforeAlloc(size_t allocSize)
{
    if (!IsMemoryCheckDue(allocSize))
    {
        return;
    }

    // A no-GC region has committed what its allocations need. One check at a time, the others go on.
    if (NoGcBlocksCollections() ||
        Interlocked::CompareExchangeAcq(&m_memoryCheckBusy, 1, 0) != 0)
    {
        return;
    }

    size_t total, toLimit;
    size_t available = CheckAvailableMemory(&total, &toLimit);
    size_t committed = m_heap->GetBytesCommitted();
    // nothing that a GC frees can make room for more than the limit
    bool canFit = allocSize < total;
    bool collect = canFit && committed > m_committedAfterTrim && toLimit <= allocSize;
    bool startGC = canFit && !collect && available <= allocSize && !VolatileLoadWithoutBarrier(&m_isMemoryLow);

    VolatileStore(&m_memoryCheckBusy, 0);
    if (collect)
    {
        // Same as for an OS low-memory notification, a no-GC region that started meanwhile is not ended for this.
        Collect(2, /* force */ true, /* blocking */ true, /* compact */ true, /* aggressive */ true, /* endsNoGcRegion */ false);
    }
    else if (startGC)
    {
        // A huge allocation helps before it checks the memory, and nothing after. If the app allocates nothing more,
        // a concurrent GC that starts here gets no help unless a worker is invited to run it.
        // NB: not MaybeAskForHelp - the workers that are leaving the last GC may still count as active.
        if (TryStartGC(1, gc_reason::reason_lowmemory))
        {
            AskForHelp();
        }
    }
}

void SatoriRecycler::AdjustHeuristics()
{
    // All sweeping should be done by now and occupancies should reflect live set as of last GC.
    // The counters below track how much of the heap footprint was consumed since the last GC. They are not occupancy,
    // the objects allocated since may not be alive and the counts include space that is not occupied by anything.
    //  - m_gen1AddedSinceLastCollection is the usable capacity that regions passed to the recycler took out of
    //    circulation, including free space left in retired regions and fragments too small to reuse.
    //    (see AddEphemeralRegion)
    //  - m_gen2AddedSinceLastCollection is the size of huge regions allocated directly into gen2. It is not included
    //    in m_occupancy[2] and may accumulate across several collections, name is a bit misleading.
    // The purpose of these counters is to trigger GC. Budgets are computed from occupancy, since the cost of a GC
    // is mostly proportional to what is live, and spent in footprint, since the footprint is what they bound.
    // (thus occupancies and the counters do not add up to the occupancy of tenured and ephemeral lists)
    //
    // Regions attached to allocating owners are not counted until they are passed to the recycler. We do not detach
    // them until we are sure we will promote en-masse, but a GC deactivates them and charges what they used so far.
    // (thus the counts may lag by up to a region per attached region - a thread may have a regular and a large one,
    //  which seems ok)

    size_t ephemeralOccupancy = m_occupancy[1] + m_occupancy[0];
    size_t tenuredOccupancy = m_occupancy[2];
    size_t occupancy = tenuredOccupancy + ephemeralOccupancy;

    if (m_prevCondemnedGeneration == 2)
    {
        m_totalLimit = occupancy * SatoriUtil::Gen2Target() / 100;
    }

    // we trigger GC when the footprint consumed since the last GC reaches (SatoriUtil::Gen1Target() - 100)%
    // of the ephemeral occupancy, i.e. when the estimated ephemeral footprint grows to SatoriUtil::Gen1Target().
    // NOTE: after gen2 ephemeralOccupancy is 0. GC.Collect can also see small gen1 size.
    //       that is ok to happen occasionally as we have min limits and smoothing.
    //       The occupancies are from the previous GC though, thus a gen2 GC still sees the ephemeral occupancy that it
    //       is about to promote. That is our usual "same as before" guess, but an induced gen2 is not timed by the budget
    //       and may come when a phase of the app ends, thus what it sees may say little about what comes next.
    //       After an induced gen2 we size the budget as if the ephemeral occupancy were 0.
    size_t budgetEphemeralOccupancy = ephemeralOccupancy;
    if (m_condemnedGeneration == 2 && m_isInduced)
    {
        budgetEphemeralOccupancy = 0;
    }

    size_t newGen1Budget = max((size_t)MIN_GEN1_BUDGET, budgetEphemeralOccupancy * (SatoriUtil::Gen1Target() - 100) / 100);

    // TUNING: any reasons we might want smaller budget?
    // alternatively we allow gen1 allocs up to 1/16 of total limit.
    size_t altNewGen1Budget = max((size_t)MIN_GEN1_BUDGET, m_totalLimit / 16);

    // take max of both budgets
    newGen1Budget = max(newGen1Budget, altNewGen1Budget);

    // smooth the budget a bit
    // TUNING: using exponential smoothing with alpha == 1/2. is it a good smooth/lag balance?
    m_gen1Budget = (m_gen1Budget + newGen1Budget) / 2;

    // if the heap size will definitely be over the limit at next GC, make the next GC a full GC,
    // unless we already doing gen2 GC
    if ((m_condemnedGeneration != 2 && occupancy + m_gen1Budget > m_totalLimit) ||
        !SatoriUtil::IsGen1Enabled())
    {
        // NOTE: If gen1 is big, we will still use gen1 target, but then do gen2 GC.
        //       We may exceed the total goal temporarily.
        //       That is ok, but try not to overrun by too much.
        m_nextGcIsFullGc = true;
        if (occupancy > m_totalLimit)
        {
            m_gen1Budget = (size_t)MIN_GEN1_BUDGET;
        }
        else
        {
            m_gen1Budget = max(m_totalLimit - occupancy, (size_t)MIN_GEN1_BUDGET);
        }
    }
    else
    {
        m_nextGcIsFullGc = false;
    }

    // limit budget to available memory
    size_t total, toLimit;
    size_t available = CheckAvailableMemory(&total, &toLimit);
    size_t margin = total / 20;
    m_availableMemory = available;
    // The free granules are committed already, and the allocations take them before they commit more, so they are available too.
    // A GC that frees much, as when a big part of the live set dies, leaves that memory committed until the trimmer releases it.
    // The memory would look low to the GCs until then, and they would come after every few regions and leave the trimmer no time for that.
    // (Plan and the trimmer go by what is available to commit, see GetTrimBudget)
    // Counting them walks the free granules of every page, and can only turn the checks below false, so it is skipped when they are false already.
    size_t availableToCommit = available;
    if (available < max(m_gen1Budget, margin))
    {
        available += m_heap->FreeCommittedBytes();
    }

    if (available < m_gen1Budget)
    {
        // Allocating in the committed free space of the regions that were parked for reuse takes no more memory. (see DrainReusableQueue)
        // Without that, a budget of nothing would collect after every region while that space is there.
        m_gen1Budget = available + min(m_reusableCommittedBytes, m_gen1Budget - available);
    }

    // Closer than the margin to the reserve, allocations should take the free space in the heap rather than more memory.
    // Plan lets every region that has free space be parked for reuse then, and the next GC is a full GC, so that gen2 regions
    // can be demoted for reuse without tracking their objects. (see TryDemote)
    // The sweeping also puts smaller spans on the free lists. (see SatoriRegion::SetMinFreeListCapacity)
    // The allocations until the next GC may take what is available and what this GC parks, which needs no more memory.
    // The budget grows as the sweeping parks the regions (see ShouldReuse), and the next GC starts when they have taken
    // all of it but what they allocate while it marks, so that also comes from the parked space.
    //
    // The full GCs are for the garbage in gen2 and for the free space in gen2 regions. When the garbage is mostly in the objects
    // allocated since the last GC, a gen1 GC frees about as much at a fraction of the cost. A full GC that found less garbage
    // among the objects that were alive at the last sweep than a quarter of what was allocated before it (see SatoriRegion::NoteDeadBytes)
    // found little more than a gen1 GC would. After so many such full GCs in a row, the GCs are no longer forced to be full GCs.
    // That ends when a gen1 GC frees less than half of what was allocated before it, and then the next switch takes twice as many
    // such full GCs. It also ends when a full GC finds more garbage than that, for whatever reason it came.
    // The garbage that gen1 GCs leave in gen2 takes more memory as it grows, so when the heap commits half of the margin
    // into the reserve, a full GC comes to see how much there is. A GC that comes soon after the one before tells little either way.
    // An aggressive GC, which releases all free memory, is still followed by a full GC, so that its sweeping demotes the regions
    // without tracking their objects.
    bool wasLow = m_isMemoryLow;
    size_t dead = SatoriRegion::TakeDeadBytes();
    m_isMemoryLow = available < margin;
    m_lowMemoryOverrun = 0;
    if (m_isMemoryLow)
    {
        size_t allocated = m_lastAllocatedInCycle;
        size_t committed = m_heap->GetBytesCommitted();
        if (!wasLow)
        {
            m_lowMemoryGen1 = false;
            m_lowMemoryUnproductiveFullGcs = 0;
        }
        else if (allocated >= margin / 8)
        {
            if (m_prevCondemnedGeneration != 2)
            {
                if (m_lowMemoryGen1 && dead < allocated / 2)
                {
                    m_lowMemoryGen1 = false;
                    m_lowMemoryUnproductiveFullGcsToSwitch = min(m_lowMemoryUnproductiveFullGcsToSwitch * 2, 64);
                }
            }
            else if (dead >= allocated / 4)
            {
                m_lowMemoryGen1 = false;
                m_lowMemoryUnproductiveFullGcs = 0;
            }
            else if (m_lowMemoryGen1)
            {
                // what the full GC freed is used again before the next check
                m_lowMemoryGen1Committed = committed + availableToCommit;
            }
            else if (++m_lowMemoryUnproductiveFullGcs >= m_lowMemoryUnproductiveFullGcsToSwitch)
            {
                m_lowMemoryGen1 = true;
                m_lowMemoryUnproductiveFullGcs = 0;
                m_lowMemoryGen1Committed = committed + availableToCommit;
            }
        }

        bool checkGen2 = m_lowMemoryGen1 && committed > m_lowMemoryGen1Committed + margin / 2;
        if (checkGen2)
        {
            m_lowMemoryGen1Committed = committed + availableToCommit;
        }

        if (!m_lowMemoryGen1 || m_forceTrim || checkGen2)
        {
            m_nextGcIsFullGc = true;
        }

        m_gen1Budget = available;
        m_lowMemoryOverrun = m_gen1OverrunPerCycle;
    }

    SatoriRegion::SetMinFreeListCapacity(m_isMemoryLow ? Satori::MIN_FREELIST_CAPACITY : Satori::REGULAR_MIN_FREELIST_CAPACITY);

    // what the next GC will use of the garbage that this one finds
    SatoriRegion::CountDeadBytes(
        !m_isMemoryLow ? SatoriRegion::DeadBytes::None :
        m_condemnedGeneration == 2 ? SatoriRegion::DeadBytes::InSweptObjects :
        SatoriRegion::DeadBytes::All);

    // now figure if we will promote
    m_promoteAllRegions = false;
    size_t promotionEstimate = m_promotionEstimate;
    m_promotionEstimate = 0;

    if (m_condemnedGeneration == 2)
    {
        m_promoteAllRegions = true;
        m_gen1CountAtLastGen2 = (int)m_gcCount[1];
    }
    else
    {
        // ensure that sometimes we do gen2
        if ((int)m_gcCount[1] - m_gen1CountAtLastGen2 > 128)
        {
           m_nextGcIsFullGc = true;
        }

        if (promotionEstimate > Gen1RegionCount() / 2)
        {
            // will promote too many, just promote all
            m_promoteAllRegions = true;
        }
    }
}

void SatoriRecycler::BlockingCollect()
{
    if (m_condemnedGeneration == 2)
    {
        BlockingCollect2();
    }
    else
    {
        BlockingCollect1();
    }
}

NOINLINE
void SatoriRecycler::BlockingCollect1()
{
    size_t blockingStart = minipal_hires_ticks();
    int priority = SatoriUtil::BoostCurrentThreadPriority();

    // stop other threads.
    GCToEEInterface::SuspendEE(SUSPEND_FOR_GC);

    BlockingCollectImpl();

    size_t blockingDuration = ((size_t)m_blockingWorkEndTicks - blockingStart);
    m_CurrentGcInfo->m_pauseDurations[0] = blockingDuration / m_osTicksPerMicro;
    m_gcDurationUsecs[1] = blockingDuration / m_osTicksPerMicro;
    m_gcAccmulatingDurationUsecs[1] += blockingDuration / m_osTicksPerMicro;

    size_t fromStartMillis = GetNowMillis() - m_startMillis;
    int64_t totalPauseUsecs = m_gcAccmulatingDurationUsecs[1] + m_gcAccmulatingDurationUsecs[2];
    m_CurrentGcInfo->m_pausePercentage = fromStartMillis != 0 ? (uint32_t)(totalPauseUsecs * 10 / fromStartMillis) : 0;

    m_CurrentGcInfo = nullptr;
    UpdateGcCounters(blockingStart);

    // restart VM
    GCToEEInterface::RestartEE(true);
    SatoriUtil::RestoreCurrentThreadPriority(priority);
}

NOINLINE
void SatoriRecycler::BlockingCollect2()
{
    size_t blockingStart = minipal_hires_ticks();
    int priority = SatoriUtil::BoostCurrentThreadPriority();

    // stop other threads.
    GCToEEInterface::SuspendEE(SUSPEND_FOR_GC);

    BlockingCollectImpl();

    size_t blockingDuration = ((size_t)m_blockingWorkEndTicks - blockingStart);
    m_CurrentGcInfo->m_pauseDurations[0] = blockingDuration / m_osTicksPerMicro;
    m_gcDurationUsecs[2] = blockingDuration / m_osTicksPerMicro;
    m_gcAccmulatingDurationUsecs[2] += blockingDuration / m_osTicksPerMicro;

    size_t fromStartMillis = GetNowMillis() - m_startMillis;
    int64_t totalPauseUsecs = m_gcAccmulatingDurationUsecs[1] + m_gcAccmulatingDurationUsecs[2];
    m_CurrentGcInfo->m_pausePercentage = fromStartMillis != 0 ? (uint32_t)(totalPauseUsecs * 10 / fromStartMillis) : 0;

    m_CurrentGcInfo = nullptr;
    UpdateGcCounters(blockingStart);

    // restart VM
    GCToEEInterface::RestartEE(true);
    SatoriUtil::RestoreCurrentThreadPriority(priority);
}

NOINLINE
void SatoriRecycler::UpdateGenerationOccupancies()
{
    _ASSERTE(m_occupancyReportingEnabled);

    // We do not need to defer updating gen0, but we will defer for consistency,
    // So that all counts would appear as published at once, more or less.
    m_occupancy[0] = m_occupancyAcc[0];
    m_occupancyAcc[0] = 0;

    // Accumulators are cleared in Plan if corresponding generation is rebuilt in that GC,
    // then occupancy accumulates as GC adds to the gen.
    // Note: gen1 may add to gen2 if promotes, gen1 is always rebuilt.
    // When a GC is completely "done", which is possibly at the start of the next one,
    // we publish accumulated values as the new known generation sizes.
    // The value is not seen while it fills up or updated.
    m_occupancy[1] = m_occupancyAcc[1] - m_demotedOccupancyAcc;
    m_occupancy[2] = m_occupancyAcc[2] + m_demotedOccupancyAcc;

    // A GC that promoted all regions leaves the ephemeral generations empty, but the gen1 GCs after it
    // mark about as much as the ones before it did, so the marking estimate keeps the earlier number.
    // NB: m_promoteAllRegions still describes the GC whose numbers are published here.
    //     The next GC sets it in AdjustHeuristics, after publishing.
    if (!m_promoteAllRegions)
    {
        m_ephemeralMarkingEstimate = m_occupancy[0] + m_occupancy[1];
    }

    // No more reporting or accumulating untill enabled again
    m_occupancyReportingEnabled = false;
}

void SatoriRecycler::BlockingCollectImpl()
{
    _ASSERTE(!m_nextGcIsFullGc || m_condemnedGeneration ==2);

    FIRE_EVENT(GCStart_V2, (uint32_t)GlobalGcIndex() + 1, (uint32_t)m_condemnedGeneration, (uint32_t)reason_empty, (uint32_t)gc_etw_type_ngc);
    m_gcStartMillis[m_condemnedGeneration] = GetNowMillis();
    m_activeWorkerFn = nullptr;
    if (IsWorkerThread())
    {
        // do not consider ourselves active to not wait forever when we need workers to leave.
        // We still cannot take an invite, so a worker that times out must not leave it to us.
        AdjustWorkerState(WORKER_ONE_BUSY_INACTIVE - WORKER_ONE_ACTIVE);
    }
    else
    {
        // make sure everyone sees the new Fn before waiting for workers to drain.
        MemoryBarrier();
    }

    while (ActiveWorkers() > 0)
    {
        YieldProcessor();
    }

    m_gcState = GC_STATE_BLOCKED;

    // The heap has the most in use now, before this GC frees anything.
    NoteInUse();

    // assume that we will relocate. we will rethink later.
    m_isRelocating = m_condemnedGeneration == 2 ? SatoriUtil::IsRelocatingInGen2() : SatoriUtil::IsRelocatingInGen1();
    m_isIncrementalRelocation = false;

    // low latency mode does not relocate, unless asked to compact.
    // same as in the stock GC, where induced GCs are not restricted by low latency mode.
    if (IsLowLatencyMode() && !m_forceCompact)
    {
        // Regular relocation costs are proportional to the heap size and are not acceptable in low latency mode.
        // We may still relocate incrementally. See PlanIncrementalRelocation.
        m_isRelocating = false;
    }

    // regions swept below are drained a moment later and no allocation can use them.
    // Plan reopens this once the cycle's allocations and budget are known.
    m_reusableLimit = 0;
    RunWithHelp(&SatoriRecycler::DrainDeferredSweepQueue);
    m_deferredSweepRegions->ResetAfterUnsafeDrain();

    m_reusableCommittedBytes = 0;

    // Each shard of the reusable queue is a chain of cache misses to walk. Helpers that claim shards shorten the walk
    // when the shards are long. Otherwise waking them costs more than it saves, and this thread walks all the shards
    // at once. (see DrainUnsafeInterleaved)
    const size_t minRegionsPerShardForHelp = 64;
    size_t reusableShards = m_reusableRegions->ShardCount();
    if (reusableShards > 1 && m_reusableRegions->Count() >= reusableShards * minRegionsPerShardForHelp)
    {
        m_reusableDrainShard = 0;
        RunWithHelp(&SatoriRecycler::DrainReusableQueueWorker);
    }
    else
    {
        DrainReusableQueue(/* claimShards */ false);
    }

    m_reusableRegions->ResetAfterUnsafeDrain();

    // all sweeping should be done by now
    if (m_occupancyReportingEnabled)
    {
        UpdateGenerationOccupancies();
    }

    _ASSERTE(m_deferredSweepRegions->IsEmpty());
    _ASSERTE(m_deferredHandleFrees.IsEmpty() && m_deferredHandleFreeCount == 0);

    // now we know survivorship after the last GC
    // and we can figure what we want to do in this GC and when we will do the next one
    // NOTE: AdjustHeuristics is in the context of previous GC, which is complete by now and m_occupancy
    //       was updated accordingly.
    //       That is intentional. We could glance into current state (i.e. m_gen1AddedSinceLastCollection + Nursery regions),
    //       but we have only vague idea of how much of that is alive until we mark. And if we
    //       need to guess, we'd guess "same as before" - thus counts at last GC are close enough.
    AdjustHeuristics();
    
    // Here we know if the next GC will surely be a full GC.
    int newBarrierState = m_nextGcIsFullGc ? BARRIER_STATE_SKIPPING_CARDS : BARRIER_STATE_NOT_CONCURRENT;
    ToggleWriteBarrier(newBarrierState, /* eeSuspended */ true);
    m_barrierState = newBarrierState;

    // tell EE that we are starting
    // this needs to be called on a "GC" thread while EE is stopped.
    GCToEEInterface::GcStartWork(m_condemnedGeneration, max_generation);

    // this will make the heap officially parseable.
    DeactivateAllocatingRegions();

    m_condemnedRegionsCount = m_condemnedGeneration == 2 ?
        RegionCount() :
        Gen1RegionCount();

    BlockingMark();
    Plan();
    Relocate();
    // The relocation targets are taken, and the sources are not freed yet.
    NoteInUse();
    Update();

#if _DEBUG
    // The GC asked the trimmer to stop when it started, but only the conservative mode waits for it to stop. In the precise mode
    // the trimmer can be between claiming a run of granules and publishing it, and the verification below would report the claimed granules.
    // The stop was requested before the GC's work, so the trimmer is not going to start anything else before the verification.
    m_trimmer.WaitForStop();
#endif

#if _DEBUG
    // The world is stopped, so nothing is being claimed or freed.
    size_t granuleProblems = m_heap->VerifyGranules(/* report */ true);
    _ASSERTE(granuleProblems == 0);
#endif

    // All regions are swept. When asked, release as much memory as we can before the world restarts.
    // This counts as GC work, same as in the stock GC.
    if (m_forceTrim)
    {
        m_trimmer.TrimNow();
        m_committedAfterTrim = m_heap->GetBytesCommitted();
        VolatileStoreWithoutBarrier(&m_trimCount, m_trimCount + 1);
    }

    bool walkHeapForDiagnostics = m_forceBlocking && m_condemnedGeneration == max_generation &&
        GCEventStatus::IsEnabled(GCEventProvider_Default, GCEventKeyword_GCHeapDump, GCEventLevel_Information);

    // we are done using workers.
    // undo the adjustment if we had to do one
    if (IsWorkerThread())
    {
        // interlocked because even though we saw no workers after m_activeWorkerFn was reset,
        // some delayed workers may later still come and look for work.
        AdjustWorkerState(WORKER_ONE_ACTIVE - WORKER_ONE_BUSY_INACTIVE);
    }

    m_gcCount[0]++;
    m_gcCount[1]++;
    if (m_condemnedGeneration == 2)
    {
        m_gcCount[2]++;
        if (m_isRelocating)
        {
            m_compactingGcCount[2]++;
        }
    }
    else
    {
        if (m_isRelocating)
        {
            m_compactingGcCount[1]++;
        }
    }

    m_CurrentGcInfo->m_index = GlobalGcIndex();

    // The reported pause ends here, before telling EE and firing GCEnd/GCHeapStats - same as in the stock GC.
    m_blockingWorkEndTicks = minipal_hires_ticks();

    // we may still have some deferred sweeping to do, but
    // that is unobservable to EE, so tell EE that we are done
    GCToEEInterface::GcDone(m_condemnedGeneration);

    if (m_condemnedGeneration == 2 && m_fgnApproachPending)
    {
        SignalFullGCComplete();
    }

    if (walkHeapForDiagnostics)
    {
        _ASSERTE(m_deferredSweepRegions->IsEmpty());
        GCToEEInterface::DiagGCEnd(GlobalGcIndex(), m_condemnedGeneration, reason_empty, /* fConcurrent */ false);
    }

    FIRE_EVENT(GCEnd_V1, (uint32_t)GlobalGcIndex(), (uint32_t)m_condemnedGeneration);

//void FireGCHeapStats_V2(uint64_t generationSize0,
//    uint64_t totalPromotedSize0,
//    uint64_t generationSize1,
//    uint64_t totalPromotedSize1,
//    uint64_t generationSize2,
//    uint64_t totalPromotedSize2,
//    uint64_t generationSize3,
//    uint64_t totalPromotedSize3,
//    uint64_t generationSize4,
//    uint64_t totalPromotedSize4,
//    uint64_t finalizationPromotedSize,
//    uint64_t finalizationPromotedCount,
//    uint32_t pinnedObjectCount,
//    uint32_t sinkBlockCount,
//    uint32_t gcHandleCount);

    FIRE_EVENT(GCHeapStats_V2,
        m_occupancy[0], m_occupancy[0],
        m_occupancy[1], m_occupancy[1],
        m_occupancy[2], m_occupancy[2],
        (size_t)0, (size_t)0,
        (size_t)0, (size_t)0,
        (size_t)0,
        (size_t)m_heap->FinalizationQueue()->Count(),
        (uint32_t)0,
        (uint32_t)0,
        (uint32_t)0);

    if (m_forceCompact)
    {
        VolatileStore(&m_compactionRequests[0].m_completed, m_compactionRequests[0].m_started);
        if (m_condemnedGeneration == 2)
        {
            VolatileStore(&m_compactionRequests[1].m_completed, m_compactionRequests[1].m_started);
        }
    }
    if (m_forceTrim)
    {
        VolatileStore(&m_trimRequest.m_completed, m_trimRequest.m_started);
    }
    if (m_forceBlocking)
    {
        VolatileStore(&m_blockingRequests[0].m_completed, m_blockingRequests[0].m_started);
        if (m_condemnedGeneration == 2)
        {
            VolatileStore(&m_blockingRequests[1].m_completed, m_blockingRequests[1].m_started);
        }
    }

    m_prevCondemnedGeneration = m_condemnedGeneration;
    m_condemnedGeneration = 0;
    m_heap->Allocator()->ResetWorkChunkFailure();
    m_gcState = GC_STATE_NONE;

    bool deferredSweep = SatoriUtil::IsConcurrentEnabled() && !m_deferredSweepRegions->IsEmpty();
    if (deferredSweep)
    {
        m_deferredSweepCount = m_deferredSweepRegions->Count();
    }
    else
    {
        // no deferred sweep, can update occupancy earlier (this is optional)
        UpdateGenerationOccupancies();
    }

    if (deferredSweep || !m_deferredHandleFrees.IsEmpty())
    {
        m_activeWorkerFn = &SatoriRecycler::DrainDeferredSweepQueueWorkerFn;
        MaybeAskForHelp();
    }

    // The handshake with the trimmer relies on no GC starting between m_gcState = GC_STATE_NONE above and this call: a GC that started
    // before it would have its stop request undone here, and in the conservative mode it would mark while the trimmer frees regions.
    // That holds because the EE is still suspended here and every GC starts from a thread in the cooperative mode.
    // For the same reason, a no-GC region stops the trimmer only after its confirmation pause, and lets it run again before it allows
    // collections again. (see StartNoGcRegion and TearDownNoGcRegion)
    m_trimmer.SetOkToRun();

    m_gcNextTimeTarget = GetNowMillis() + SatoriUtil::GcRate();
}

void SatoriRecycler::RunWithHelp(void(SatoriRecycler::* method)())
{
    m_activeWorkerFn = method;
    do
    {
        (this->*method)();
        YieldProcessor();
    } while (ActiveWorkers() > 0);

    m_activeWorkerFn = nullptr;
    // make sure everyone sees the new Fn before waiting for workers to drain.
    MemoryBarrier();
    while (ActiveWorkers() > 0)
    {
        // TUNING: are we wasting too many cycles here?
        //         should we find something more useful to do than mmpause,
        //         or perhaps Sleep(0) after a few spins?
        YieldProcessor();
    }
}

void SatoriRecycler::BlockingMark()
{
    // tell EE we will be marking
    // NB: we may have done some marking concurrently already, but anything that watches
    //     for GC marking only cares about blocking/final marking phase.
    GCToEEInterface::BeforeGcScanRoots(m_condemnedGeneration, /* is_bgc */ false, /* is_concurrent */ false);

    MarkStrongReferences();
    ASSERT_NO_WORK();
    DependentHandlesScan();
    ASSERT_NO_WORK();

#ifdef FEATURE_JAVAMARSHAL
    MarkBridgeObjects();
    ASSERT_NO_WORK();
#endif

    // Tell EE we have done marking strong references before scanning finalizables.
    // What actually happens here is detaching COM wrappers when exposed object is not reachable.
    // The object may stay around for finalization and become F-reachable, so the check needs to happen here.
    ScanContext sc;
    GCToEEInterface::AfterGcScanRoots(m_condemnedGeneration, max_generation, &sc);

    ShortWeakPtrScan();
    ScanFinalizables();
    MarkNewReachable();
    ASSERT_NO_WORK();
    LongWeakPtrScan();
}

void SatoriRecycler::DrainAndCleanWorker()
{
    do
    {
        DrainMarkQueues();
        CleanCards();
    } while (!m_workList->IsEmpty() || HasDirtyCards());
}

void SatoriRecycler::MarkNewReachable()
{
    // it is nearly impossible to have dirty cards and empty work queue.
    // basically only if we completely ran out of chunks.
    // we will just check for simplicity.
    while (!m_workList->IsEmpty() || HasDirtyCards())
    {
        RunWithHelp(&SatoriRecycler::DrainAndCleanWorker);
        DependentHandlesRescan();
    }
}

void SatoriRecycler::DependentHandlesScan()
{
    DependentHandlesInitialScan();
    MarkNewReachable();
}

void SatoriRecycler::MarkStrongReferences()
{
    // stack and handles do not track dirtying writes,
    // therefore we must rescan even after concurrent mark completed its work
    IncrementRootScanTicket();
    SatoriHandlePartitioner::StartNextScan();

    RunWithHelp(&SatoriRecycler::MarkStrongReferencesWorker);

    // the demoted drain above is lock-free, restore the queue before it takes pushes again
    m_ephemeralWithUnmarkedDemoted->ResetAfterUnsafeDrain();
}

void SatoriRecycler::MarkStrongReferencesWorker()
{
    // in concurrent case the current stack is unlikely to have anything unmarked
    // it is still preferred to look at own stack on the same thread.
    // this will also ask for help.
    MarkOwnStackAndDrainQueues();
    MarkHandles();
    MarkAllStacksFinalizationAndDemotedRoots();

    if (m_condemnedGeneration == 1)
    {
        DrainMarkQueues();
        MarkThroughCards();
    }

    DrainAndCleanWorker();
}

void SatoriRecycler::ASSERT_NO_WORK()
{
    _ASSERTE(m_workList->IsEmpty());

    m_heap->ForEachPage(
        [&](SatoriPage* page)
        {
            _ASSERTE(page->CardState() < Satori::CardState::PROCESSING);
        }
    );
}

/* static */
void SatoriRecycler::DeactivateFn(gc_alloc_context* gcContext, void* param)
{
    SatoriAllocationContext* context = (SatoriAllocationContext*)gcContext;
    SatoriRecycler* recycler = (SatoriRecycler*)param;

    context->Deactivate(recycler, /*detach*/ recycler->m_promoteAllRegions);
}

void SatoriRecycler::DeactivateAllocatingRegions()
{
    GCToEEInterface::GcEnumAllocContexts(DeactivateFn, m_heap->Recycler());

    // make shared regions parseable, in case we have byrefs pointing to them.
    m_heap->Allocator()->DeactivateSharedRegions(m_promoteAllRegions);
}

void SatoriRecycler::PushToMarkQueuesSlow(SatoriWorkChunk*& currentWorkChunk, SatoriObject* o)
{
    _ASSERTE(o->ContainingRegion()->Generation() <= m_condemnedGeneration);

    if (currentWorkChunk)
    {
        m_workList->Push(currentWorkChunk);
        MaybeAskForHelp();
    }

    currentWorkChunk = m_heap->Allocator()->TryGetWorkChunk();
    if (currentWorkChunk)
    {
        currentWorkChunk->Push(o);
    }
    else
    {
        // handle mark overflow by dirtying the cards
        o->DirtyCardsForContent();
        _ASSERTE(!o->IsUnmovable() || o->ContainingRegion()->HasPinnedObjects());
    }
}

/* static */
template <bool isConservative>
void SatoriRecycler::MarkFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    size_t location = (size_t)*ppObject;
    if (location == 0)
    {
        return;
    }

    MarkContext* markContext = (MarkContext*)sc->_unused1;
    SatoriObject* o = (SatoriObject*)location;

#if _DEBUG
    if (isConservative)
    {
        markContext->m_recycler->AssertTrimmerInactiveForMarker();
    }
#endif

    SatoriRegion* containingRegion;
    if (flags & GC_CALL_INTERIOR)
    {
        // byrefs may point to stack, use checked here
        containingRegion = markContext->m_heap->RegionForAddressChecked(location);
        if (!containingRegion ||
            (isConservative && (containingRegion->Generation() < 0)))
        {
            return;
        }

        o = containingRegion->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }
    else
    {
        if (o->IsExternal())
        {
            return;
        }

        containingRegion = o->ContainingRegion();
    }

    if (containingRegion->Generation() <= markContext->m_condemnedGeneration)
    {
        markContext->MarkAndPush(o, containingRegion);

        if (flags & GC_CALL_PINNED)
        {
            containingRegion->SetPinnedByMark();
        }
    }
};

/* static */
template <bool isConservative>
void SatoriRecycler::UpdateFn(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    size_t location = (size_t)*ppObject;
    if (location == 0)
    {
        return;
    }

    SatoriObject* o = (SatoriObject*)location;
#if _DEBUG
    if (isConservative)
    {
        ((MarkContext*)sc->_unused1)->m_recycler->AssertTrimmerInactiveForMarker();
    }
#endif

    if (flags & GC_CALL_INTERIOR)
    {
        MarkContext* markContext = (MarkContext*)sc->_unused1;
        // byrefs may point to stack, use checked here
        SatoriRegion* containingRegion = markContext->m_heap->RegionForAddressChecked(location);
        if (!containingRegion ||
            (isConservative && (containingRegion->Generation() < 0)))
        {
            return;
        }

        o = containingRegion->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }

    SatoriObject* newLocation;
    if (o->IsRelocatedTo(&newLocation))
    {
        if (flags & GC_CALL_INTERIOR)
        {
            *ppObject = (PTR_Object)(location + ((size_t)newLocation - o->Start()));
        }
        else
        {
            *ppObject = (PTR_Object)newLocation;
        }
    }
};

template <bool isConservative>
void SatoriRecycler::MarkFnConcurrent(PTR_PTR_Object ppObject, ScanContext* sc, uint32_t flags)
{
    size_t location = (size_t)VolatileLoadWithoutBarrier(ppObject);
    if (location == 0)
    {
        return;
    }

#ifdef DEBUG_DestroyedHandleValue
    // we can race with destroy handle during concurrent scan
    if (location == (size_t)DEBUG_DestroyedHandleValue)
        return;
#endif //DEBUG_DestroyedHandleValue

    SatoriRegion* containingRegion;
    MarkContext* markContext = (MarkContext*)sc->_unused1;
    SatoriObject* o = (SatoriObject*)location;

#if _DEBUG
    if (isConservative)
    {
        markContext->m_recycler->AssertTrimmerInactiveForMarker();
    }
#endif

    if (flags & GC_CALL_INTERIOR)
    {
        // byrefs may point to stack, use checked here
        containingRegion = markContext->m_heap->RegionForAddressChecked(location);
        if (!containingRegion)
        {
            return;
        }

        // In the conservative mode the ref may be stale, and point into a region that is not in use: in the cache,
        // holding work chunks, the finalization queue or what AllocOnHeap allocates, or not given out yet.
        // Such a region has generation -1 and nothing to mark.
        // The region that we have found stays what it is while we mark: regions are not split, and in the conservative mode
        // no region is freed into the free granules while a thread scans a stack (see SatoriAllocator::FreeToBitmap).
        // A region that is put to use gets its generation last, with a release (see SetGenerationRelease).
        if (isConservative && containingRegion->GenerationAcquire() < 0)
        {
            return;
        }

        // Concurrent FindObject is unsafe in active regions. While ref may be in a real obj,
        // the path to it from the first obj or prev indexed may cross unparsable ranges.
        // The check must acquire to be sure we check before actually doing FindObject.
        if (containingRegion->MaybeAllocatingAcquire())
        {
            return;
        }

        o = containingRegion->FindObject(location);
        if (isConservative && o->IsFree())
        {
            return;
        }
    }
    else
    {
        if (o->IsExternal())
        {
            return;
        }

        containingRegion = o->ContainingRegion();
        // can't mark in regions which are tracking escapes, bitmap is in use.
        // unless it is a gen0 reuse candidate that we can take and switch to gen1.
        if (containingRegion->MaybeEscapeTrackingAcquire() &&
            !markContext->m_recycler->TryTakeGen0CandidateForMarking(containingRegion))
        {
            return;
        }
    }

    // no need for fences here. a published obj cannot become gen2 concurrently. 
    if (containingRegion->Generation() <= markContext->m_condemnedGeneration)
    {
        markContext->MarkAndPush(o, containingRegion);

        if (flags & GC_CALL_PINNED)
        {
            containingRegion->SetPinnedByMark();
        }
    }
};

#if _DEBUG
// A conservative marker may follow a stale pointer to the header of a region that is not in use any more.
// That is safe only while the trimmer, which frees regions in the conservative mode, cannot run: between its acknowledgement
// of the stop and SetOkToRun.
void SatoriRecycler::AssertTrimmerInactiveForMarker()
{
    _ASSERTE(!m_trimmer.IsActive());
}
#endif

bool SatoriRecycler::MarkDemotedAndDrainQueuesConcurrent(int64_t deadline)
{
    _ASSERTE(!IsBlockingPhase());
    _ASSERTE(deadline > 0);

    MarkContext markContext = MarkContext(this);

    // Going through demoted could be contentious.
    // If there are workers, let workers do that.
    if (IsWorkerThread() || ActiveWorkers() == 0)
    {
        // in blocking case we go through demoted together with marking all stacks
        // in concurrent case we do it here, since going through demoted does not need EE stopped.
        SatoriRegion* curRegion = m_ephemeralWithUnmarkedDemoted->TryPop();
        if (curRegion)
        {
            MaybeAskForHelp();
            do
            {
                MarkDemoted(curRegion, &markContext);
                PushToEphemeralQueues(curRegion);

                if ((SatoriUtil::GetTimeStamp() - deadline) > 0)
                {
                    if (markContext.m_WorkChunk != nullptr)
                    {
                        m_workList->Push(markContext.m_WorkChunk);
                    }

                    return true;
                }
            } while ((curRegion = m_ephemeralWithUnmarkedDemoted->TryPop()));
        }
    }

    return DrainMarkQueuesConcurrent(markContext.m_WorkChunk, deadline) ||
        !m_ephemeralWithUnmarkedDemoted->IsEmpty();
}

// Demoted regions that are reusable sit in m_reusableRegions, which the prep stage can only
// filter with EE stopped. Move them to the alternate queue and mark them here instead -
// prep will splice the alternate back and only deal with what we did not get to.
// Popping takes a lock, so this is for workers only - an app thread must not block here.
bool SatoriRecycler::MarkDemotedInReusableConcurrent(int64_t deadline)
{
    _ASSERTE(!IsBlockingPhase());
    _ASSERTE(deadline > 0);

    if (!IsWorkerThread())
    {
        return false;
    }

    // Once prep has started, there is nothing to do here. Do not touch the count then - prep is polling it.
    if (m_ccStackMarkState != CC_MARK_STATE_NONE)
    {
        return false;
    }

    Interlocked::Increment(&m_reusableFilterThreadsNum);

    // Paired with prep: it publishes the state, then reads this count. Both sides fence
    // between their write and their read, so if prep sees 0 here, we see a state != NONE.
    bool revisit = false;
    if (m_ccStackMarkState == CC_MARK_STATE_NONE)
    {
        MarkContext markContext = MarkContext(this);
        SatoriRegion* curRegion = m_reusableRegions->TryPop();
        if (curRegion)
        {
            MaybeAskForHelp();
            do
            {
                MarkDemotedInReusable(curRegion, &markContext);

                // reusables are kept with the top-bucket-free ones at the tail, which is the
                // end TryGetReusableForLarge takes from. re-derive that, same as KeepRegion does.
                if (curRegion->HasFreeSpaceInTopBucket())
                {
                    m_reusableRegionsAlternate->Enqueue(curRegion);
                }
                else
                {
                    m_reusableRegionsAlternate->Push(curRegion);
                }

                if ((SatoriUtil::GetTimeStamp() - deadline) > 0)
                {
                    revisit = !m_reusableRegions->IsEmpty();
                    break;
                }
            } while ((curRegion = m_reusableRegions->TryPop()));
        }

        if (markContext.m_WorkChunk != nullptr)
        {
            m_workList->Push(markContext.m_WorkChunk);
        }
    }

    Interlocked::Decrement(&m_reusableFilterThreadsNum);
    return revisit;
}

void SatoriRecycler::MarkOwnStackAndDrainQueues()
{
    MarkContext markContext = MarkContext(this);

    if (!IsWorkerThread())
    {
        gc_alloc_context* aContext = GCToEEInterface::GetAllocContext();
        int threadScanTicket = VolatileLoadWithoutBarrier(&aContext->alloc_count);
        int currentScanTicket = GetRootScanTicket();
        if (threadScanTicket != currentScanTicket)
        {
            // claim our own stack for scanning
            if (Interlocked::CompareExchange(&aContext->alloc_count, currentScanTicket, threadScanTicket) == threadScanTicket)
            {
                MaybeAskForHelp();
                MarkOwnStack(aContext, &markContext);
            }
        }
    }

    DrainMarkQueues(markContext.m_WorkChunk);
}

void SatoriRecycler::MarkOwnStackOrDrainQueuesConcurrent(int64_t deadline)
{
    MarkContext markContext = MarkContext(this);

    if (!IsWorkerThread())
    {
        gc_alloc_context* aContext = GCToEEInterface::GetAllocContext();
        int threadScanTicket = VolatileLoadWithoutBarrier(&aContext->alloc_count);
        int currentScanTicket = GetRootScanTicket();
        if (threadScanTicket != currentScanTicket)
        {
            // claim our own stack for scanning
            if (Interlocked::CompareExchange(&aContext->alloc_count, currentScanTicket, threadScanTicket) == threadScanTicket)
            {
                MaybeAskForHelp();
                MarkOwnStack(aContext, &markContext);

                // prep is about to suspend us, so hand off what we found rather than draining it here
                if (markContext.m_WorkChunk != nullptr)
                {
                    m_workList->Push(markContext.m_WorkChunk);
                }

                return;
            }
        }
    }

    DrainMarkQueuesConcurrent(markContext.m_WorkChunk, deadline);
}

void SatoriRecycler::MarkOwnStack(gc_alloc_context* aContext, MarkContext* markContext)
{
    bool isBlockingPhase = IsBlockingPhase();
    if (!isBlockingPhase)
    {
        SatoriRegion* region = ((SatoriAllocationContext*)aContext)->RegularRegion();
        if (region)
        {
            region->StopEscapeTracking();
        }
    }

    ScanContext sc;
    sc.promotion = TRUE;
    sc._unused1 = markContext;

    if (SatoriUtil::IsConservativeMode())
    {
        ConservativeScanScope scan(this);
        GCToEEInterface::GcScanCurrentStackRoots(isBlockingPhase ? MarkFn<true> : MarkFnConcurrent<true>, &sc);
    }
    else
    {
        GCToEEInterface::GcScanCurrentStackRoots(isBlockingPhase ? MarkFn<false> : MarkFnConcurrent<false>, &sc);
    }
}

void SatoriRecycler::MarkDemoted(SatoriRegion* curRegion, MarkContext* markContext)
{
    _ASSERTE(curRegion->Generation() == 1);
    curRegion->HasUnmarkedDemotedObjects() = false;

    if (m_condemnedGeneration == 1)
    {
        // the region stays in place. (see SatoriRegion::IsUnmovable)
        _ASSERTE(!curRegion->MaybeEscapeTrackingAcquire());

        SatoriWorkChunk* gen2Objects = curRegion->DemotedObjects();
        while (gen2Objects)
        {
            for (size_t i = 0; i < gen2Objects->Count(); i++)
            {
                SatoriObject* o = gen2Objects->Item(i);
                // demotion put these in a gen1 region, so they may already be marked
                if (!o->IsMarkedAtomic())
                {
                    o->SetMarkedAtomic();
                    markContext->PushToMarkQueues(o);
                }
            }

            gen2Objects = gen2Objects->Next();
        }
    }
    else
    {
        curRegion->FreeDemotedTrackers();
    }
}

// Marks demoted objects of a region taken out of a reusable queue during concurrent marking.
// A gen0 candidate cannot be marked in, since its bitmap may be in use for escape tracking
// once an allocator takes it. We switch the region to gen1 first. That is ok without stopping EE:
//  - the region is not in a queue now, thus no allocator can take it while it is still a gen0 candidate.
//    When it goes back to a queue, the queue lock publishes the new level to whoever takes it next.
//  - concurrent markers that still see the old level just defer marking via dirty cards.
//    The bitmap is not in use either way, so marking in it right away is fine too.
void SatoriRecycler::MarkDemotedInReusable(SatoriRegion* curRegion, MarkContext* markContext)
{
    _ASSERTE(!IsBlockingPhase());
    _ASSERTE(!curRegion->IsAttachedToAllocatingOwner());
    _ASSERTE(!curRegion->IsEscapeTracking());

    if (curRegion->HasUnmarkedDemotedObjects())
    {
        if (curRegion->ReusableFor() == SatoriRegion::ReuseLevel::Gen0)
        {
            VolatileStore(&curRegion->ReusableFor(), SatoriRegion::ReuseLevel::Gen1);
        }

        MarkDemoted(curRegion, markContext);
    }
}

// Concurrent marking cannot mark in a gen0 reuse candidate, since an allocator that takes the region uses its bitmap
// for escape tracking. A reference into the region is then left for the blocking stage, as a dirty card or a root that
// it visits again, and so is everything that is reachable only through the region, which can be a lot. For example,
// the region may have the few objects of a thread that hold all the data that the thread works with.
// If the region is still in a reusable queue though, taking it out makes it ours, same as when the concurrent filter
// pops it (see MarkDemotedInReusable), so we switch it to gen1, which we can mark in, and put it back.
// The queue lock publishes the new level to whoever takes the region next.
// We synchronize with prep, which swaps the queues, the same way as the filter does (see MarkDemotedInReusableConcurrent):
//  - before prep, the region goes where the filter puts what it has filtered. Prep waits for us before the swap.
//  - while prep suspends EE and marks stacks, we stay out.
//  - after that, the region goes to the queue that prep has swapped in. The other one is only drained from then on.
// The blocking stage drains the queues only after EE is suspended and the workers have left, so not while we are here.
// Returns true if the region can be marked in now.
bool SatoriRecycler::TryTakeGen0CandidateForMarking(SatoriRegion* region)
{
    _ASSERTE(!IsBlockingPhase());

    // check before touching the counter. While prep is underway, it spins until the counter is 0.
    int state = m_ccStackMarkState;
    if (VolatileLoadWithoutBarrier((uint8_t*)&region->ReusableFor()) != (uint8_t)SatoriRegion::ReuseLevel::Gen0 ||
        (state != CC_MARK_STATE_NONE && state != CC_MARK_STATE_DONE))
    {
        return false;
    }

    bool canMark = false;
    Interlocked::Increment(&m_reusableFilterThreadsNum);

    // Paired with prep: it publishes the state, then reads this count. Both sides fence between their write
    // and their read, so if prep sees 0 here, we see a state != NONE.
    // Acquire, so that once the stacks are marked, we see the swapped queues.
    state = VolatileLoad((int*)&m_ccStackMarkState);
    if ((state == CC_MARK_STATE_NONE || state == CC_MARK_STATE_DONE) &&
        // the queue checks under its lock that it still has the region. Otherwise an allocator or the filter has taken it.
        (m_reusableRegions->TryRemove(region) || m_reusableRegionsAlternate->TryRemove(region)))
    {
        // another thread may have switched it already, after our check and before we took it out
        if (region->ReusableFor() == SatoriRegion::ReuseLevel::Gen0)
        {
            VolatileStore(&region->ReusableFor(), SatoriRegion::ReuseLevel::Gen1);
        }

        // the region goes where the filtered ones go, so filter it now
        MarkContext markContext(this);
        MarkDemotedInReusable(region, &markContext);
        if (markContext.m_WorkChunk != nullptr)
        {
            m_workList->Push(markContext.m_WorkChunk);
        }

        // the region may also have stale escape marks. Check while it is still ours.
        canMark = !region->MaybeEscapeTrackingAcquire();

        // To the tail, so that allocators take the regions that are still gen0 candidates first.
        // NB: large allocations look for free space in the top bucket only at the tails of the shards
        //     (see TryGetReusableForLarge). If this region has none there, its shard hides the regions behind it,
        //     and when no shard offers one, a large allocation falls back to the slower general lookup.
        //     We think that is acceptable. We are marking, so a GC is near anyway.
        SatoriShardedRegionQueue* queue = state == CC_MARK_STATE_NONE ? m_reusableRegionsAlternate : m_reusableRegions;
        queue->Enqueue(region);
    }

    Interlocked::Decrement(&m_reusableFilterThreadsNum);
    return canMark;
}

void SatoriRecycler::MarkAllStacksFinalizationAndDemotedRoots()
{
    // mark roots for all stacks
    ScanContext sc;
    sc.promotion = TRUE;
    MarkContext markContext = MarkContext(this);
    sc._unused1 = &markContext;

    bool isBlockingPhase = IsBlockingPhase();

    if (SatoriUtil::IsConservativeMode())
    {
        ConservativeScanScope scan(this);
        //generations are meaningless here, so we pass -1
        GCToEEInterface::GcScanRoots(isBlockingPhase ? MarkFn<true> : MarkFnConcurrent<true>, -1, -1, &sc);
    }
    else
    {
        GCToEEInterface::GcScanRoots(isBlockingPhase ? MarkFn<false> : MarkFnConcurrent<false>, -1, -1, &sc);
    }

    SatoriFinalizationQueue* fQueue = m_heap->FinalizationQueue();
    if (fQueue->TryUpdateScanTicket(this->GetRootScanTicket()) &&
        fQueue->HasItems())
    {
        fQueue->ForEachObjectRef(
            [&](SatoriObject** ppObject)
            {
                SatoriObject* o = *ppObject;
                SatoriRegion* region = o->ContainingRegion();

                // can't mark in regions which are tracking escapes, bitmap is in use
                if (!isBlockingPhase && region->MaybeEscapeTrackingAcquire())
                {
                    return;
                }

                if (region->Generation() <= markContext.m_condemnedGeneration)
                {
                    markContext.MarkAndPush(o, region);
                }
            }
        );
    }

    // EE is stopped here for root marking, but this could be either
    // a part of the blocking phase or a part of concurrent GC 
    if (isBlockingPhase)
    {
        SatoriRegion* curRegion = m_ephemeralWithUnmarkedDemoted->TryPopDrainOnly();
        if (curRegion)
        {
            MaybeAskForHelp();
            do
            {
                MarkDemoted(curRegion, &markContext);
                PushToEphemeralQueues(curRegion);
            } while ((curRegion = m_ephemeralWithUnmarkedDemoted->TryPopDrainOnly()));
        }
    }
    else
    {
        // going through demoted queue does not require EE stopped,
        // so in concurrent case we will do that later.
        // but there could be demoted regions in reusable queue
        // we can mark tenured objects in those.
        SatoriRegion* curRegion = m_reusableRegionsAlternate->TryPop();
        if (curRegion)
        {
            MaybeAskForHelp();
            do
            {
                MarkDemotedInReusable(curRegion, &markContext);

                if (curRegion->HasFreeSpaceInTopBucket())
                {
                    m_reusableRegions->Enqueue(curRegion);
                }
                else
                {
                    m_reusableRegions->Push(curRegion);
                }
            } while ((curRegion = m_reusableRegionsAlternate->TryPop()));
        }
    }

    if (markContext.m_WorkChunk != nullptr)
    {
        m_workList->Push(markContext.m_WorkChunk);
    }
}

void SatoriRecycler::PushOrReturnWorkChunk(SatoriWorkChunk * chunk)
{
    if (chunk)
    {
        if (chunk->Count() > 0)
        {
            m_workList->Push(chunk);
        }
        else
        {
            m_heap->Allocator()->ReturnWorkChunk(chunk);
        }
    }
}

// Draining a mark chunk visits objects in a known order, since new work goes to a different chunk.
// Prefetching the object this many pops ahead hides most of the latency of reading it.
// (1 -> 16 made concurrent marking ~15% cheaper per object on a large heap)
static const int MARK_PREFETCH_DISTANCE = 16;

template <bool recording>
bool SatoriRecycler::DrainMarkQueuesConcurrentCore(SatoriWorkChunk* srcChunk, int64_t deadline)
{
    _ASSERTE(deadline > 0);

    if (!srcChunk)
    {
        srcChunk = m_workList->TryPop();
    }

    if (!m_workList->IsEmpty())
    {
        MaybeAskForHelp();
    }

    SatoriWorkChunk* dstChunk = nullptr;
    SatoriObject* o = nullptr;

    // Newly marked children go through a prefetch queue. When a child comes out, its type is likely in cache.
    // Children without references are done at that point, only the rest go to dstChunk to be scanned.
    SatoriPrefetchQueue<8> childQueue;

    // records references to incremental relocation candidates. publishes the rest on any exit.
    RefRecorder<recording> recorder(this);

    // does not change during a GC. a local copy is not reloaded from the recycler for every reference.
    const int condemnedGeneration = m_condemnedGeneration;

    auto pushToChunk = [&](SatoriObject* child)
    {
        if (!dstChunk || !dstChunk->TryPush(child))
        {
            this->PushToMarkQueuesSlow(dstChunk, child);
        }
    };

    auto processChild = [&](SatoriObject* child)
    {
        // the type of the child is likely in cache now, count its bytes if it is in a candidate
        recorder.CountLiveBytes(child, recorder.CandidateIndexOf(child));
        if (child->RawGetMethodTable()->ContainsGCPointersOrCollectible())
        {
            pushToChunk(child);
        }
        else
        {
            _ASSERTE(!child->IsUnmovable() || child->ContainingRegion()->HasPinnedObjects());
        }
    };

    auto markChildFn = [&](SatoriObject** ref)
    {
        SatoriObject* child = VolatileLoadWithoutBarrier(ref);
        if (child && !child->IsExternal())
        {
            SatoriRegion* childRegion = child->ContainingRegion();

            // this must happen for every reference, not just for the first visit of the child.
            int candidateIndex = recorder.Record(ref, childRegion);

            if (!childRegion->MaybeEscapeTrackingAcquire() ||
                this->TryTakeGen0CandidateForMarking(childRegion))
            {
                if (!child->IsMarkedOrOlderThan(condemnedGeneration) &&
                    recorder.Mark(child, candidateIndex))
                {
                    if (SatoriObject* oldest = childQueue.Push(child))
                    {
                        processChild(oldest);
                    }
                }
                return;
            }

            // cannot mark the child in a thread local region. just mark the ref as dirty to visit later.
            // if ref is outside of the containing region, it is a fake ref to collectible allocator.
            // dirty the MT location as if it points to the allocator object.
            // technically it does reference the allocator, by indirection.
            SatoriRegion* parentRegion = o->ContainingRegion();
            if ((size_t)ref - parentRegion->Start() > parentRegion->Size())
            {
                ref = (SatoriObject**)o->Start();
            }

            parentRegion->ContainingPage()->DirtyCardForAddressConcurrent((size_t)ref);
        }
    };

    while (srcChunk)
    {
        // Order preceding mark-bit updates before scanning this chunk's references.
        // Covers caller-owned chunks, local chunk swaps, and range chunks.
        // Not needed on x86/x64, where the locked instruction that sets a mark bit is a full fence.
#if !defined(TARGET_X86) && !defined(TARGET_AMD64)
        MemoryBarrier();
#endif

        if (srcChunk->IsRange())
        {
            size_t start, end;
            srcChunk = TakeObjectRange(srcChunk, o, start, end, Satori::MARK_RANGE_THRESHOLD);
            if (srcChunk)
            {
                if (!dstChunk)
                {
                    dstChunk = srcChunk;
                }
                else
                {
                    m_heap->Allocator()->ReturnWorkChunk(srcChunk);
                }
            }

            srcChunk = nullptr;
            // mark children in the range
            o->ForEachObjectRef(markChildFn, o->Size(), start, end, /* includeCollectibleAllocator */ true);
        }
        else
        {
            // share half of work if current work list shard has nothing to share
            if (srcChunk->Count() > Satori::SHARE_WORK_THRESHOLD &&
                m_workList->IsCurrentShardEmpty())
            {
                size_t half = srcChunk->Count() / 2;
                SatoriWorkChunk* halfChunk = m_heap->Allocator()->TryGetWorkChunk();
                if (halfChunk)
                {
                    halfChunk->TakeFrom(srcChunk, half);
                    m_workList->Push(srcChunk);
                    srcChunk = halfChunk;
                    MaybeAskForHelp();
                }
            }

            // drain srcChunk to dst chunk
            while (srcChunk->Count() > 0)
            {
                o = srcChunk->Pop();
                srcChunk->PrefetchNext(MARK_PREFETCH_DISTANCE);

                _ASSERTE(o->IsMarkedAtomic());
                _ASSERTE(!o->IsUnmovable() || o->ContainingRegion()->HasPinnedObjects());

                // do not get engaged with big objects, reschedule them as child ranges.
                size_t size = o->Size();
                if (size > Satori::MARK_RANGE_THRESHOLD)
                {
                    ScheduleMarkAsChildRanges(o);
                    continue;
                }

                o->ForEachObjectRef(markChildFn, size, /* includeCollectibleAllocator */ true);
            }
        }

        // finish the queued children, so that dstChunk has all the new work.
        while (SatoriObject* child = childQueue.Pop())
        {
            processChild(child);
        }

        _ASSERTE(srcChunk == nullptr || srcChunk->Count() == 0);

        // every once in a while check for the deadline.
        // check after processing one chunk to:
        // - amortize cost of reading the timestamp and
        // - establish the minimum amount of work per help quantum
        if ((SatoriUtil::GetTimeStamp() - deadline) > 0)
        {
            PushOrReturnWorkChunk(srcChunk);
            PushOrReturnWorkChunk(dstChunk);
            return true;
        }

        // done with srcChunk
        // if we have nonempty dstChunk (i.e. produced more work),
        // swap src and dst and continue
        if (dstChunk && dstChunk->Count() > 0)
        {
            SatoriWorkChunk* tmp = srcChunk;
            srcChunk = dstChunk;
            dstChunk = tmp;
        }
        else
        {
            if (srcChunk)
            {
                if (!dstChunk)
                {
                    dstChunk = srcChunk;
                }
                else
                {
                    m_heap->Allocator()->ReturnWorkChunk(srcChunk);
                }
            }

            srcChunk = m_workList->TryPop();
        }
    }

    if (dstChunk)
    {
        _ASSERTE(dstChunk->Count() == 0);
        m_heap->Allocator()->ReturnWorkChunk(dstChunk);
    }

    return false;
}

// selects the marking loop once per call, so that only a recording GC pays for recording per reference.
bool SatoriRecycler::DrainMarkQueuesConcurrent(SatoriWorkChunk* srcChunk, int64_t deadline)
{
    return m_incrRecording ?
        DrainMarkQueuesConcurrentCore<true>(srcChunk, deadline) :
        DrainMarkQueuesConcurrentCore<false>(srcChunk, deadline);
}

SatoriWorkChunk* SatoriRecycler::TakeObjectRange(SatoriWorkChunk* chunk, SatoriObject*& o, size_t& start, size_t& end, size_t scanSize)
{
    chunk->GetRange(o, start, end);
    size_t next = start + min(scanSize, end - start);
    if (next < end)
    {
        // Expose more parallel work without materializing every scan range.
        // Round the split to scan units so only the final range has a short tail.
        size_t units = (end - next) / scanSize;
        if (units > 1)
        {
            SatoriWorkChunk* half = m_heap->Allocator()->TryGetWorkChunk();
            if (half)
            {
                size_t middle = next + (units / 2) * scanSize;
                half->SetRange(o, middle, end);
                m_workList->Push(half);
                end = middle;
            }
        }

        // Publish the remainder before scanning so other workers can claim it.
        // Reuse the original chunk even if allocating a second chunk failed.
        chunk->SetRange(o, next, end);
        m_workList->Push(chunk);
        MaybeAskForHelp();
        end = next;
        return nullptr;
    }

    chunk->Clear();
    return chunk;
}

void SatoriRecycler::ScheduleMarkAsChildRanges(SatoriObject* o)
{
    if (o->RawGetMethodTable()->ContainsGCPointersOrCollectible())
    {
        size_t start = o->Start();
        size_t end = start + o->Size();
        SatoriWorkChunk* chunk = m_heap->Allocator()->TryGetWorkChunk();
        if (chunk == nullptr)
        {
            o->ContainingRegion()->ContainingPage()->DirtyCardsForRange(start, end);
            return;
        }

        chunk->SetRange(o, start, end);
        m_workList->Push(chunk);
    }
}

bool SatoriRecycler::ScheduleUpdateAsChildRanges(SatoriObject* o)
{
    _ASSERTE(o->RawGetMethodTable()->ContainsGCPointers());

    SatoriWorkChunk* chunk = m_heap->Allocator()->TryGetWorkChunk();
    if (chunk == nullptr)
    {
        return false;
    }

    // Skip the method table, it is not a reference.
    // TakeObjectRange splits the range into pieces that do not overlap, so every reference is updated once.
    // NB: that is not needed for correctness. Updating a reference again would find it already updated,
    //     since the new location is not in a relocated region. It would just be wasted work.
    chunk->SetRange(o, o->Start() + sizeof(size_t), o->Start() + o->Size());
    m_workList->Push(chunk);
    return true;
}

template <bool recording>
void SatoriRecycler::DrainMarkQueuesCore(SatoriWorkChunk* srcChunk)
{
    if (!srcChunk)
    {
        srcChunk = m_workList->TryPop();
    }

    if (!m_workList->IsEmpty())
    {
        MaybeAskForHelp();
    }

    SatoriWorkChunk* dstChunk = nullptr;

    // Newly marked children go through a prefetch queue. When a child comes out, its type is likely in cache.
    // Children without references are done at that point, only the rest go to dstChunk to be scanned.
    SatoriPrefetchQueue<8> childQueue;

    // records references to incremental relocation candidates
    RefRecorder<recording> recorder(this);

    // does not change during a GC. a local copy is not reloaded from the recycler for every reference.
    const int condemnedGeneration = m_condemnedGeneration;

    auto pushToChunk = [&](SatoriObject* child)
    {
        if (!dstChunk || !dstChunk->TryPush(child))
        {
            this->PushToMarkQueuesSlow(dstChunk, child);
        }
    };

    auto processChild = [&](SatoriObject* child)
    {
        // the type of the child is likely in cache now, count its bytes if it is in a candidate
        recorder.CountLiveBytes(child, recorder.CandidateIndexOf(child));
        if (child->RawGetMethodTable()->ContainsGCPointersOrCollectible())
        {
            pushToChunk(child);
        }
        else
        {
            _ASSERTE(!child->IsUnmovable() || child->ContainingRegion()->HasPinnedObjects());
        }
    };

    auto markChildFn = [&](SatoriObject** ref)
    {
        SatoriObject* child = *ref;
        if (child && !child->IsExternal())
        {
            // this must happen for every reference, not just for the first visit of the child.
            int candidateIndex = recorder.Record(ref, child->ContainingRegion());

            if (!child->IsMarkedOrOlderThan(condemnedGeneration) &&
                recorder.Mark(child, candidateIndex))
            {
                if (SatoriObject* oldest = childQueue.Push(child))
                {
                    processChild(oldest);
                }
            }
        }
    };

    while (srcChunk)
    {
        if (srcChunk->IsRange())
        {
            SatoriObject* o;
            size_t start, end;
            srcChunk = TakeObjectRange(srcChunk, o, start, end, Satori::MARK_RANGE_THRESHOLD);
            if (srcChunk)
            {
                if (!dstChunk)
                {
                    dstChunk = srcChunk;
                }
                else
                {
                    m_heap->Allocator()->ReturnWorkChunk(srcChunk);
                }
            }

            srcChunk = nullptr;
            // mark children in the range
            o->ForEachObjectRef(markChildFn, o->Size(), start, end, /* includeCollectibleAllocator */ true);
        }
        else
        {
            // share half of work if current work list shard has nothing to share
            if (srcChunk->Count() > Satori::SHARE_WORK_THRESHOLD &&
                m_workList->IsCurrentShardEmpty())
            {
                size_t half = srcChunk->Count() / 2;
                SatoriWorkChunk* halfChunk = m_heap->Allocator()->TryGetWorkChunk();
                if (halfChunk)
                {
                    halfChunk->TakeFrom(srcChunk, half);
                    m_workList->Push(srcChunk);
                    srcChunk = halfChunk;
                    MaybeAskForHelp();
                }
            }

            // mark objects in the chunk
            while (srcChunk->Count() > 0)
            {
                SatoriObject* o = srcChunk->Pop();
                srcChunk->PrefetchNext(MARK_PREFETCH_DISTANCE);

                _ASSERTE(o->IsMarkedAtomic());
                _ASSERTE(!o->IsUnmovable() || o->ContainingRegion()->HasPinnedObjects());

                // do not get engaged with big objects, reschedule them as child ranges.
                size_t size = o->Size();
                if (size > Satori::MARK_RANGE_THRESHOLD)
                {
                    ScheduleMarkAsChildRanges(o);
                    continue;
                }

                o->ForEachObjectRef(markChildFn, size, /* includeCollectibleAllocator */ true);
            }
        }

        // finish the queued children, so that dstChunk has all the new work.
        while (SatoriObject* child = childQueue.Pop())
        {
            processChild(child);
        }

        _ASSERTE(!srcChunk || srcChunk->Count() == 0);

        // done with srcChunk
        // if we have nonempty dstChunk (i.e. produced more work),
        // swap src and dst and continue
        if (dstChunk && dstChunk->Count() > 0)
        {
            SatoriWorkChunk* tmp = srcChunk;
            srcChunk = dstChunk;
            dstChunk = tmp;
        }
        else
        {
            if (srcChunk)
            {
                m_heap->Allocator()->ReturnWorkChunk(srcChunk);
            }

            srcChunk = m_workList->TryPop();
        }
    }

    if (dstChunk)
    {
        _ASSERTE(dstChunk->Count() == 0);
        m_heap->Allocator()->ReturnWorkChunk(dstChunk);
    }
}

void SatoriRecycler::DrainMarkQueues(SatoriWorkChunk* srcChunk)
{
    m_incrRecording ?
        DrainMarkQueuesCore<true>(srcChunk) :
        DrainMarkQueuesCore<false>(srcChunk);
}

// Just a number that is likely be different for different threads making the same call.
// Mix in the gcId to not get stuck with the same combination across threads, in case
// it is not a good combination. (most combinations are good, but there can be rare bad ones)
size_t ThreadSpecificNumber(int64_t gcId)
{
    size_t result = (((size_t)&result ^ (size_t)gcId) * 11400714819323198485llu) >> 32;
    return result;
}

int64_t SatoriRecycler::GlobalGcIndex()
{
    return m_gcCount[0];
}

struct ConcurrentCardsRestart
{
    // which GC and which kind of walk the state belongs to
    int64_t walkId;
    SatoriPage* page;
    size_t mapIndex;
    size_t ii;
    size_t rndOffset;
    // only cleaning without claiming stops within a group and keeps track of its pass.
    size_t j;
    bool passDone;
};

// Concurrent marking through cards and both kinds of concurrent cleaning share the restart state, each with its own walkId.
// A walk that finds the state of another walk starts over. Positions are not interchangeable: claiming advances the ticket
// of a page once it is past all groups of the page, thus it must not continue from where cleaning without claiming stopped.
// Starting over is rare. Marking is done before cleaning starts, and a thread switches between cleaning with and without
// claiming only when GC workers join or leave.
thread_local
ConcurrentCardsRestart t_concurrentCardState;

bool SatoriRecycler::MarkThroughCardsConcurrent(int64_t deadline)
{
    SatoriWorkChunk* dstChunk = nullptr;
    bool revisit = false;

    // Use Gen1 count to identify the current GC. Not Gen0 as that could be changing concurrently.
    // Multiply by 3 to not intersect with concurrent card cleaning, which uses the same restart state.
    int64_t walkId = m_gcCount[1] * 3;
    ConcurrentCardsRestart* pRestart = &t_concurrentCardState;
    if (pRestart->walkId != walkId)
    {
        pRestart->walkId = walkId;
        pRestart->page = nullptr;
        pRestart->mapIndex = SIZE_MAX;
        pRestart->ii = 0;
        pRestart->rndOffset = ThreadSpecificNumber(walkId);
    }

    m_heap->ForEachPageUntil(
        [&](SatoriPage* page)
        {
            int8_t pageState = page->CardState();
            // Visit and advance tickets of all non-blank pages and groups, not just remembered as that also sets them for
            // revisit in concurrent clearing. Anything non-blank can be or become dirty, so clear will take a look.
            // Blank ones will not match any tickets and will be visited by clearing pass, if become dirty.
            if (pageState != Satori::CardState::BLANK)
            {
                uint8_t currentScanTicket = GetCardScanTicket();
                if (page->ScanTicket() == currentScanTicket)
                {
                    // this is not a timeout, continue to next page
                    return false;
                }

                // there is unfinished page. Maybe should ask for help
                MaybeAskForHelp();

                size_t groupCount = page->CardGroupCount();

                // if restarting with the same page, continue with the last ii and offset
                size_t offset = pRestart->rndOffset % groupCount;
                size_t ii = pRestart->ii;
                if (pRestart->page != page)
                {
                    // it is a new page
                    pRestart->page = page;
                    ii = 0;
                }

                while (ii < groupCount)
                {
                    size_t i = SatoriUtil::WrapIndex(ii + offset, groupCount);
                    ii++;

                    int8_t groupState = page->CardGroupState(i);
                    // Visit and advance tickets of all non-blank groups, not just remembered as that also
                    // sets them for clearing later.
                    if (groupState != Satori::CardState::BLANK)
                    {
                        uint8_t groupTicket = page->CardGroupScanTicket(i);
                        if (groupTicket == currentScanTicket)
                        {
                            continue;
                        }

                        // claim the group as complete
                        page->CardGroupScanTicket(i) = currentScanTicket;

                        // now we have to finish, since we have clamed the group
                        // NB: two threads may claim the same group and do overlapping work
                        //     that is correct, but redundant. We could claim using interlocked operation
                        //     and avoid that, but such collisions appear to be too rare to worry about.
                        //     It may be worth watching this in the future though.

                        // NB: It is safe to get a region even if region map may be changing because
                        //    a region with remembered/dirty marks must be there and cannot be destroyed.
                        SatoriRegion* region = page->RegionForCardGroup(i);
                        // A region brought into use during marking can expose a dirty group before
                        // its allocation-generation release is visible here. Acquiring that release
                        // observes the preceding setup; -1 means defer.
                        // Mark-start synchronization covers pre-existing tenured remembered-set sources,
                        // so on -1 we can leave the cards and group state intact for the cleaners.
                        if (region->GenerationAcquire() < 0)
                        {
                            continue;
                        }

                        // we should not be marking when there could be dead objects
                        _ASSERTE(!region->HasMarksSet());

                        // sometimes we set cards without knowing dst generation, but REMEMBERED only has meaning in tenured
                        if (region->Generation() < 2)
                        {
                            // Wiping the group if ephemeral+remembered is an optimization.
                            // If the group is not covered by a tenured region, we wipe the group, to not look at it again in the next scans.
                            // The actual cards do not matter, we will look at cards in ephemeral regions only if group is dirty,
                            // and then cleaner will reset them appropriately.
                            // There is no marking work in this region, so ticket is also irrelevant. It will be wiped if region gets promoted.
                            // As a result cards that do not belong to tenured regions may occasionally have remembered state set.
                            // It is ignorable and we are too lazy to clean that.until the region is promoted.
                            if (groupState == Satori::CardState::REMEMBERED)
                            {
                                Interlocked::CompareExchange(&page->CardGroupState(i), Satori::CardState::BLANK, Satori::CardState::REMEMBERED);
                            }

                            continue;
                        }

                        // invariant check: when marking through cards the gen2 remset stays remset, thus should be marked through on every GC
                        // and should not fall far behind the tickets
                        _ASSERTE(groupTicket == 0 || groupTicket == 0xff || (uint8_t)(currentScanTicket - groupTicket) == 1);
                        int8_t resetValue = Satori::CardState::REMEMBERED;
                        int8_t* cards = page->CardsForGroup(i);
                        // where the previous walk in this group stopped, see FindObject
                        SatoriObject* hint = nullptr;
                        for (size_t j = 0; j < Satori::CARD_BYTES_IN_CARD_GROUP; j++)
                        {
                            // cards are often sparsely set, if j is aligned, check the entire size_t for unset value
                            if (((j & (sizeof(size_t) - 1)) == 0) && *((size_t*)&cards[j]) == 0)
                            {
                                j += sizeof(size_t) - 1;
                                continue;
                            }

                            // skip unset cards
                            int8_t origValue = cards[j];
                            if (origValue <= Satori::CardState::BLANK)
                            {
                                continue;
                            }

                            size_t start = page->LocationForCard(&cards[j]);
                            bool cleaned = false;
                            do
                            {
                                // since we are going to look at the card, we can clean its dirty state.
                                // just need to make sure we do the state change before looking at objects - in case it gets dirty again.
                                if (cards[j] == Satori::CardState::DIRTY)
                                {
                                    cleaned = true;
                                    cards[j] = resetValue;
                                }
                            } while (++j < Satori::CARD_BYTES_IN_CARD_GROUP && cards[j] > Satori::CardState::BLANK);

                            size_t end = page->LocationForCard(&cards[j]);
                            size_t objLimit = min(end, region->Start() + Satori::REGION_SIZE_GRANULARITY);
                            SatoriObject* o = region->FindObject(start, hint);

                            if (cleaned)
                            {
                                // do not allow card cleaning to delay until after checking IsMarkedAtomic
                                MemoryBarrier();
                            }

                            do
                            {
                                size_t size = o->Size();

                                // everything is effectively marked in gen2 remembered set
                                // if (o->IsMarkedAtomic())
                                {
                                    o->ForEachObjectRef(
                                    [&](SatoriObject** ref)
                                    {
                                        SatoriObject* child = VolatileLoadWithoutBarrier(ref);
                                        // same region: tenured too, nothing to mark. (first, as it reads no memory)
                                        if (child && !child->SameRegion(region) && !child->IsExternal())
                                        {
                                            SatoriRegion* childRegion = child->ContainingRegion();
                                            if (!childRegion->MaybeEscapeTrackingAcquire() ||
                                                this->TryTakeGen0CandidateForMarking(childRegion))
                                            {
                                                if (!child->IsMarkedOrOlderThan(1))
                                                {
                                                    child->SetMarkedAtomic();
                                                    if (!dstChunk || !dstChunk->TryPush(child))
                                                    {
                                                        this->PushToMarkQueuesSlow(dstChunk, child);
                                                    }
                                                }
                                                return;
                                            }

                                            // cannot mark stuff in thread local regions. just mark as dirty to visit later.
                                            // if ref is outside of the containing region, it is a fake ref to collectible allocator.
                                            // dirty the MT location as if it points to the allocator object
                                            // technically it does reference the allocator, by indirection.
                                            SatoriRegion* parentRegion = o->ContainingRegion();
                                            if ((size_t)ref - parentRegion->Start() > parentRegion->Size())
                                            {
                                                ref = (SatoriObject**)o->Start();
                                            }

                                            parentRegion->ContainingPage()->DirtyCardForAddressConcurrent((size_t)ref);
                                        }
                                    }, size, start, end, /* includeCollectibleAllocator */ true);
                                }
                                o = (SatoriObject*)(o->Start() + size);
                                hint = o;
                            } while (o->Start() < objLimit);
                        }

                        _ASSERTE(deadline != 0);
                        if (SatoriUtil::GetTimeStamp() - deadline > 0)
                        {
                            // timed out, there could be more work
                            // save where we would restart if we see this page again
                            pRestart->ii = ii;
                            revisit = true;
                            return true;
                        }
                    }
                }

                // All groups/cards are accounted in this page - either visited or claimed.
                // No marking work is left here, set the ticket to indicate that.
                page->ScanTicket() = currentScanTicket;
            }

            // not a timeout, continue iterating
            return false;
        }
    );

    if (dstChunk)
    {
        m_workList->Push(dstChunk);
    }

    return revisit;
}

// Returns true if timed out, with possibly more to clean.
// Claiming cleaners advance the tickets of the groups and pages that they visit. Cleaning is complete once all are advanced.
// Cleaning without claiming is a help in short runs, for app threads that should not overshoot their quantum by much.
// It cleans what it finds in groups that are not claimed yet, but leaves the groups for the claimers to advance.
// Not claiming, it cannot tell from the tickets what it has visited, thus it makes one pass and continues where it stopped.
template <bool recording, bool claiming>
bool SatoriRecycler::CleanCardsConcurrentCore(int64_t deadline)
{
    // Use Gen1 count to identify the current GC. Not Gen0 as that could be changing concurrently.
    // Multiply by 3 and add 1 or 2 to not intersect with concurrent marking or with the other kind of cleaning,
    // which use the same restart state.
    int64_t walkId = m_gcCount[1] * 3 + (claiming ? 1 : 2);
    ConcurrentCardsRestart* pRestart = &t_concurrentCardState;
    if (pRestart->walkId != walkId)
    {
        pRestart->walkId = walkId;
        pRestart->page = nullptr;
        pRestart->mapIndex = SIZE_MAX;
        pRestart->ii = 0;
        pRestart->rndOffset = ThreadSpecificNumber(walkId);
        pRestart->j = 0;
        pRestart->passDone = false;
    }

    if (!claiming && pRestart->passDone)
    {
        return false;
    }

    SatoriWorkChunk* dstChunk = nullptr;
    bool revisit = false;

    // records references to incremental relocation candidates. publishes the rest on any exit.
    RefRecorder<recording> recorder(this);

    // does not change during a GC. a local copy is not reloaded from the recycler for every reference.
    const int condemnedGeneration = m_condemnedGeneration;

    // when not claiming, resume directly from the map index where the previous assist stopped.
    size_t startMapIndex = claiming ? SIZE_MAX : pRestart->mapIndex;
    size_t skipped = 0;

    m_heap->ForEachPageUntil(
        startMapIndex,
        [&](SatoriPage* page, size_t mapIndex)
        {
            int8_t pageState = page->CardState();
            // visit and advance all non-blank pages/groups, not just dirty as that would leave remembered for nonconcurrent visit.
            // the completion criteria is all non-blank pages/groups checked for dirty, cleaned if needed and advanced to current ticket
            // Effectively we want to look at each dirty thing to have less work in blocking stage, but only once.
            // If it gets dirty again - blocking stage will have to deal with it.
            if (pageState != Satori::CardState::BLANK)
            {
                uint8_t currentScanTicket = GetCardScanTicket();
                if (page->ScanTicket() == currentScanTicket)
                {
                    if (!claiming && (skipped += 8) >= 128)
                    {
                        skipped = 0;
                        _ASSERTE(deadline != 0);
                        if (SatoriUtil::GetTimeStamp() - deadline > 0)
                        {
                            if (mapIndex > 1)
                            {
                                pRestart->mapIndex = mapIndex - 1;
                                revisit = true;
                            }

                            return true;
                        }
                    }

                    // this is not a timeout, continue to next page
                    return false;
                }

                // there is unfinished page. Maybe should ask for help
                MaybeAskForHelp();

                size_t groupCount = page->CardGroupCount();

                // if restarting with the same page, continue with the last ii and offset
                size_t offset = pRestart->rndOffset % groupCount;
                size_t ii = pRestart->ii;
                // and, when not claiming, with the card where the group was left
                size_t restartCard = claiming ? 0 : pRestart->j;
                if (pRestart->page != page)
                {
                    // it is a new page
                    pRestart->page = page;
                    pRestart->mapIndex = mapIndex;
                    ii = 0;
                    restartCard = 0;
                }

                while (ii < groupCount)
                {
                    if (!claiming && ++skipped >= 128)
                    {
                        skipped = 0;
                        _ASSERTE(deadline != 0);
                        if (SatoriUtil::GetTimeStamp() - deadline > 0)
                        {
                            pRestart->ii = ii;
                            pRestart->j = restartCard;
                            revisit = true;
                            return true;
                        }
                    }

                    size_t i = SatoriUtil::WrapIndex(ii + offset, groupCount);
                    ii++;

                    // only the first group continues from a card
                    size_t firstCard = restartCard;
                    restartCard = 0;

                    int8_t groupState = page->CardGroupState(i);
                    // visit and advance all non-blank GROUPS, not just dirty as we must advance remembered as well.
                    if (groupState != Satori::CardState::BLANK)
                    {
                        uint8_t groupTicket = page->CardGroupScanTicket(i);
                        if (groupTicket == currentScanTicket)
                        {
                            continue;
                        }

                        if (claiming)
                        {
                            // claim the group as complete, now it is ours
                            page->CardGroupScanTicket(i) = currentScanTicket;
                        }

                        // Unlike marking we do not have to actually clean cards or commit to finish anything.
                        // The blocking cleaner does not use tickets for completion and will deal with what we might miss here.
                        // For our completion tracking we need to ensure that all non-blank gen2 groups advance
                        // and claiming has just done that for this group.
                        // Other than that we would like to make a good effort at cleaning cards if the group is dirty.
                        // The race with dirtying is obviously unavoidable, but unimportant here.
                        if (groupState != Satori::CardState::DIRTY)
                        {
                            continue;
                        }

                        // NB: two threads may claim the same group and do overlapping work
                        //     that is correct, but redundant. We could claim using interlocked operation
                        //     and avoid that, but such collisions appear to be too rare to worry about.
                        //     It may be worth watching this in the future though.
                        //     Cleaning without claiming may overlap with others in the same way.

                        // NB: It is safe to get a region even if region map may be changing because
                        //    a region with remembered/dirty marks must be there and cannot be destroyed.
                        SatoriRegion* region = page->RegionForCardGroup(i);
                        // A region that is put to use is attached first, then gets its generation with a release (see SetGenerationRelease).
                        // With this acquire, generation set means that MaybeAllocatingAcquire below sees the attach.
                        // Not set means the region is not ready to be looked at. The blocking cleaner takes the group.
                        if (region->GenerationAcquire() < 0)
                        {
                            continue;
                        }

                        // we should not be marking when there could be dead objects
                        _ASSERTE(!region->HasMarksSet());

                        int8_t resetValue = Satori::CardState::REMEMBERED;
                        if (region->Generation() < 2)
                        {
                            // We will not wipe remembered+ephemeral here.
                            // If we are going gen2 GC, we will not care about rememebered set after this and cards will be reset in the end,
                            // otherwise the wiping must have been done already.
                            if (groupState == Satori::CardState::REMEMBERED)
                            {
                                _ASSERTE(m_condemnedGeneration == 2);
                                // we will not find anything dirty here.
                                continue;
                            }

                            if (region->MaybeAllocatingAcquire())
                            {
                                // Allocating region is not parseable. Can't do much here.
                                continue;
                            }

                            resetValue = Satori::CardState::EPHEMERAL;
                        }

                        // invariant check: when marking through cards the gen2 remset stays remset, thus should be marked through on every GC
                        // and should not fall far behind the tickets
                        _ASSERTE(region->Generation() != 2 || groupTicket == 0 || groupTicket == 0xff || (uint8_t)(currentScanTicket - groupTicket) == 1);

                        bool considerAllMarked = region->Generation() > condemnedGeneration;
                        int8_t* cards = page->CardsForGroup(i);
                        // where the previous walk in this group stopped, see FindObject
                        SatoriObject* hint = nullptr;

                        _ASSERTE(Satori::CardState::DIRTY == (int8_t)0x04);
                        const size_t dirtyBits = 0x0404040404040404;
                        for (size_t j = firstCard; j < Satori::CARD_BYTES_IN_CARD_GROUP; j++)
                        {
                            // cards are often sparsely set, if j is aligned, check if any card in entire size_t is dirty
                            if (((j & (sizeof(size_t) - 1)) == 0) && (*((size_t*)&cards[j]) & dirtyBits) == 0)
                            {
                                j += sizeof(size_t) - 1;
                                continue;
                            }

                            // skip nondirty cards
                            if (cards[j] != Satori::CardState::DIRTY)
                            {
                                continue;
                            }

                            size_t runEnd = claiming ?
                                Satori::CARD_BYTES_IN_CARD_GROUP :
                                min(j + Satori::NONCLAIMING_CARD_RUN, (size_t)Satori::CARD_BYTES_IN_CARD_GROUP);

                            size_t start = page->LocationForCard(&cards[j]);
                            do
                            {
                                // clean the card since it is going to be visited and marked through.
                                cards[j++] = resetValue;
                            } while (j < runEnd && cards[j] == Satori::CardState::DIRTY);

                            size_t end = page->LocationForCard(&cards[j]);
                            size_t objLimit = min(end, region->Start() + Satori::REGION_SIZE_GRANULARITY);

                            // do not allow card cleaning to delay until after checking IsMarkedAtomic or fetching children
                            MemoryBarrier();

                            // Only marked objects need visiting, those can be found via the mark bitmap.
                            // That is much cheaper than walking objects from a known object start (FindObject),
                            // since that touches memory of every object on the way.
                            SatoriObject* o = considerAllMarked ?
                                region->FindObject(start, hint) :
                                region->FindMarkedObjectFrom(start, objLimit, hint);
                            if (o->Start() < objLimit)
                            {
                                hint = o;
                            }

                            // the lookup may find nothing in the range
                            while (o->Start() < objLimit)
                            {
                                if (!considerAllMarked)
                                {
                                    o = region->SkipUnmarked(o, objLimit);
                                    if (o->Start() == objLimit)
                                    {
                                        break;
                                    }
                                }

                                size_t size = o->Size();

                                // if (considerAllMarked || o->IsMarkedAtomic())
                                {
                                    o->ForEachObjectRef(
                                        [&](SatoriObject** ref)
                                        {
                                            SatoriObject* child = VolatileLoadWithoutBarrier(ref);
                                            // same region and older than condemned: nothing to mark. (first, as it reads no memory)
                                            if (child &&
                                                !(considerAllMarked && child->SameRegion(region)) &&
                                                !child->IsExternal())
                                            {
                                                SatoriRegion* childRegion = child->ContainingRegion();

                                                // this must happen for every reference, not just for the first visit of the child.
                                                int candidateIndex = recorder.Record(ref, childRegion);

                                                if (!childRegion->MaybeEscapeTrackingAcquire() ||
                                                    this->TryTakeGen0CandidateForMarking(childRegion))
                                                {
                                                    if (!child->IsMarkedOrOlderThan(condemnedGeneration) &&
                                                        recorder.Mark(child, candidateIndex))
                                                    {
                                                        // the child is scanned from the chunk, not via a prefetch queue, so its bytes are counted now
                                                        recorder.CountLiveBytes(child, candidateIndex);
                                                        if (!dstChunk || !dstChunk->TryPush(child))
                                                        {
                                                            this->PushToMarkQueuesSlow(dstChunk, child);
                                                        }
                                                    }

                                                    return;
                                                }

                                                // cannot mark stuff in thread local regions. just mark as dirty to visit later.
                                                // if ref is outside of the containing region, it is a fake ref to collectible allocator.
                                                // dirty the MT location as if it points to the allocator object
                                                // technically it does reference the allocator, by indirection.
                                                SatoriRegion* parentRegion = o->ContainingRegion();
                                                if ((size_t)ref - parentRegion->Start() > parentRegion->Size())
                                                {
                                                    ref = (SatoriObject**)o->Start();
                                                }

                                                parentRegion->ContainingPage()->DirtyCardForAddressConcurrent((size_t)ref);
                                            }
                                        }, size, start, end, /* includeCollectibleAllocator */ true);
                                }
                                o = (SatoriObject*)(o->Start() + size);
                                hint = o;
                            }

                            if (!claiming)
                            {
                                _ASSERTE(deadline != 0);
                                if (SatoriUtil::GetTimeStamp() - deadline > 0)
                                {
                                    // timed out, the rest of this group could have more to clean.
                                    pRestart->ii = ii - 1;
                                    pRestart->j = j;
                                    revisit = true;
                                    return true;
                                }

                                // the run could be cut short before a dirty card, do not skip that card.
                                j--;
                            }
                        }

                        _ASSERTE(deadline != 0);
                        if (SatoriUtil::GetTimeStamp() - deadline > 0)
                        {
                            // timed out, there could be more work
                            // save where we would restart if we see this page again
                            if (!claiming && ii >= groupCount)
                            {
                                if (mapIndex > 1)
                                {
                                    pRestart->mapIndex = mapIndex - 1;
                                    revisit = true;
                                }
                            }
                            else
                            {
                                pRestart->ii = ii;
                                pRestart->j = 0;
                                revisit = true;
                            }

                            return true;
                        }
                    }
                }

                if (claiming)
                {
                    // All groups/cards are accounted in this page - either visited or claimed.
                    // No marking work is left here, set the ticket to indicate that.
                    page->ScanTicket() = currentScanTicket;
                }
            }
            else if (!claiming && (skipped += 8) >= 128)
            {
                skipped = 0;
                _ASSERTE(deadline != 0);
                if (SatoriUtil::GetTimeStamp() - deadline > 0)
                {
                    if (mapIndex > 1)
                    {
                        pRestart->mapIndex = mapIndex - 1;
                        revisit = true;
                    }

                    return true;
                }
            }

            // not a timeout, continue iterating
            return false;
        },
        [&](size_t nextMapIndex)
        {
            if (!claiming && ++skipped >= 128)
            {
                skipped = 0;
                _ASSERTE(deadline != 0);
                if (SatoriUtil::GetTimeStamp() - deadline > 0)
                {
                    if (nextMapIndex > 0)
                    {
                        pRestart->mapIndex = nextMapIndex;
                        revisit = true;
                    }

                    return true;
                }
            }

            return false;
        }
    );

    if (dstChunk)
    {
        m_workList->Push(dstChunk);
    }

    if (!claiming && !revisit)
    {
        // went through all the pages, done for this GC.
        pRestart->passDone = true;
    }

    return revisit;
}

bool SatoriRecycler::CleanCardsConcurrent(int64_t deadline, bool claiming)
{
    if (claiming)
    {
        return m_incrRecording ?
            CleanCardsConcurrentCore<true, true>(deadline) :
            CleanCardsConcurrentCore<false, true>(deadline);
    }

    return m_incrRecording ?
        CleanCardsConcurrentCore<true, false>(deadline) :
        CleanCardsConcurrentCore<false, false>(deadline);
}

void SatoriRecycler::MarkThroughCards()
{
    SatoriWorkChunk* dstChunk = nullptr;

    m_heap->ForEachPage(
        [&](SatoriPage* page)
        {
            int8_t pageState = page->CardState();
            if (pageState != Satori::CardState::BLANK)
            {
                uint8_t currentScanTicket = GetCardScanTicket();
                if (page->ScanTicket() == currentScanTicket)
                {
                    // continue to next page
                    return;
                }

                // there is unfinished page. Maybe should ask for help
                MaybeAskForHelp();

                size_t groupCount = page->CardGroupCount();
                // add thread specific offset, to separate somewhat what threads read
                size_t offset = ThreadSpecificNumber(GlobalGcIndex()) % groupCount;
                for (size_t ii = 0; ii < groupCount; ii++)
                {
                    size_t i = SatoriUtil::WrapIndex(offset + ii, groupCount);
                    int8_t groupState = page->CardGroupState(i);
                    if (groupState != Satori::CardState::BLANK)
                    {
                        uint8_t groupTicket = page->CardGroupScanTicket(i);
                        if (groupTicket == currentScanTicket)
                        {
                            continue;
                        }

                        // claim the group as complete, now we have to finish
                        page->CardGroupScanTicket(i) = currentScanTicket;

                        //NB: It is safe to get a region even if region map may be changing because
                        //    a region with remembered/dirty mark must be there and cannot be destroyed.
                        SatoriRegion* region = page->RegionForCardGroup(i);
                        _ASSERTE(region->Generation() >= 0);

                        // we should not be marking when there could be dead objects
                        _ASSERTE(!region->HasMarksSet());

                        // sometimes we set cards without knowing dst generation, but REMEMBERED only has meaning in tenured
                        if (region->Generation() < 2)
                        {
                            // Wiping the group if ephemeral+remembered is an optimization.
                            // If the group is not covered by a tenured region, we wipe the group, to not look at it again in the next scans.
                            // It must use interlocked, even if not concurrent - in case it gets dirty by mark ovrflow (it can since it is < gen2)
                            // The actual cards do not matter, we will look at cards in ephemeral regions only if group is dirty,
                            // and then cleaner will reset them appropriately.
                            // There is no marking work in this region, so ticket is also irrelevant. It will be wiped if region gets promoted.
                            // As a result cards that do not belong to tenured regions may occasionally have remembered state set.
                            // It is ignorable and we are too lazy to clean that.until the region is promoted.

                            if (groupState == Satori::CardState::REMEMBERED)
                            {
                                Interlocked::CompareExchange(&page->CardGroupState(i), Satori::CardState::BLANK, Satori::CardState::REMEMBERED);
                            }

                            continue;
                        }

                        // invariant check: when marking through cards the gen2 remset stays remset, thus should be marked through on every GC
                        // and should not fall far behind the tickets
                        _ASSERTE(groupTicket == 0 || groupTicket == 0xff || (uint8_t)(currentScanTicket - groupTicket) == 1);
                        const int8_t resetValue = Satori::CardState::REMEMBERED;
                        int8_t* cards = page->CardsForGroup(i);
                        // where the previous walk in this group stopped, see FindObject
                        SatoriObject* hint = nullptr;

                        // clean the group if dirty, but must do that before reading the cards.
                        if (groupState == Satori::CardState::DIRTY)
                        {
                            Interlocked::CompareExchange(&page->CardGroupState(i), resetValue, Satori::CardState::DIRTY);
                        }

                        for (size_t j = 0; j < Satori::CARD_BYTES_IN_CARD_GROUP; j++)
                        {
                            // cards are often sparsely set, if j is aligned, check the entire size_t for 0
                            if (((j & (sizeof(size_t) - 1)) == 0) && *((size_t*)&cards[j]) == 0)
                            {
                                j += sizeof(size_t) - 1;
                                continue;
                            }

                            // skip empty cards
                            if (!cards[j])
                            {
                                continue;
                            }

                            size_t start = page->LocationForCard(&cards[j]);
                            do
                            {
                                if (cards[j] != resetValue)
                                {
                                    // clean the card since it is going to be visited and marked through.
                                    // order relative to visiting the objects is unimportant since fields are not changing
                                    cards[j] = resetValue;
                                }
                                j++;
                            } while (j < Satori::CARD_BYTES_IN_CARD_GROUP && cards[j]);

                            size_t end = page->LocationForCard(&cards[j]);
                            size_t objLimit = min(end, region->Start() + Satori::REGION_SIZE_GRANULARITY);
                            SatoriObject* o = region->FindObject(start, hint);
                            do
                            {
                                size_t size = o->Size();
                                o->ForEachObjectRef(
                                    [&](SatoriObject** ref)
                                    {
                                        SatoriObject* child = VolatileLoadWithoutBarrier(ref);
                                        // same region: tenured too, nothing to mark. (first, as it reads no memory)
                                        if (child &&
                                            !child->SameRegion(region) &&
                                            !child->IsExternal() &&
                                            !child->IsMarkedOrOlderThan(1))
                                        {
                                            child->SetMarkedAtomic();
                                            if (!dstChunk || !dstChunk->TryPush(child))
                                            {
                                                this->PushToMarkQueuesSlow(dstChunk, child);
                                            }
                                        }
                                    }, size, start, end, /* includeCollectibleAllocator */ true);
                                o = (SatoriObject*)(o->Start() + size);
                                hint = o;
                            } while (o->Start() < objLimit);
                        }
                    }
                }

                // All groups/cards are accounted in this page - either visited or claimed.
                // No updating work is left for this page, set the ticket to indicate that.
                page->ScanTicket() = currentScanTicket;
            }
        }
    );

    if (dstChunk)
    {
        m_workList->Push(dstChunk);
    }
}

bool SatoriRecycler::HasDirtyCards()
{
    bool isDirty = false;
    m_heap->ForEachPageUntil([&](SatoriPage* page) { return page->CardState() == Satori::CardState::DIRTY ? (isDirty = true) : false; });
    return isDirty;
}

// cleaning is not concurrent, but could be parallel
template <bool recording>
void SatoriRecycler::CleanCardsCore()
{
    SatoriWorkChunk* dstChunk = nullptr;

    // records references to incremental relocation candidates
    RefRecorder<recording> recorder(this);

    // does not change during a GC. a local copy is not reloaded from the recycler for every reference.
    const int condemnedGeneration = m_condemnedGeneration;

    m_heap->ForEachPage(
        [&](SatoriPage* page)
        {
            // NOTE: we may concurrently make cards dirty due to mark stack overflow.
            // Thus the page must be checked first, then group, then cards.
            // Dirtying due to overflow will have to do writes in the opposite order. (the barrier dirtying only orders cards after assignments)
            int8_t pageState = page->CardState();
            if (pageState >= Satori::CardState::PROCESSING)
            {
                // move the page to PROCESSING state and make sure it does not reorder past reading the card group states
                pageState = Interlocked::CompareExchange(& page->CardState(), Satori::CardState::PROCESSING, Satori::CardState::DIRTY);
                if (pageState < Satori::CardState::PROCESSING)
                {
                    return;
                }

                // there is unfinished page. Maybe should ask for help
                MaybeAskForHelp();

                size_t groupCount = page->CardGroupCount();
                // add thread specific offset, to separate somewhat what threads read
                size_t offset = ThreadSpecificNumber(GlobalGcIndex()) % groupCount;

                for (size_t ii = 0; ii < groupCount; ii++)
                {
                    size_t i = SatoriUtil::WrapIndex(offset + ii, groupCount);
                    int8_t groupState = page->CardGroupState(i);
                    if (groupState == Satori::CardState::DIRTY)
                    {
                        SatoriRegion* region = page->RegionForCardGroup(i);
                        _ASSERTE(region->Generation() >= 0);

                        // clean the group, but must do that before reading the cards.
                        const int8_t groupResetValue = region->Generation() >= 2 ? Satori::CardState::REMEMBERED : Satori::CardState::BLANK;
                        if (Interlocked::CompareExchange(&page->CardGroupState(i), groupResetValue, Satori::CardState::DIRTY) != Satori::CardState::DIRTY)
                        {
                            // at this point in time the card group is no longer dirty, try the next one
                            continue;
                        }

                        bool considerAllMarked = region->Generation() > condemnedGeneration;

                        int8_t* cards = page->CardsForGroup(i);
                        // where the previous walk in this group stopped, see FindObject
                        SatoriObject* hint = nullptr;
                        const int8_t resetValue = region->Generation() >= 2 ? Satori::CardState::REMEMBERED : Satori::CardState::EPHEMERAL;

                        _ASSERTE(Satori::CardState::DIRTY == (int8_t)0x04);
                        const size_t dirtyBits = 0x0404040404040404;
                        for (size_t j = 0; j < Satori::CARD_BYTES_IN_CARD_GROUP; j++)
                        {
                            // cards are often sparsely set, if j is aligned, check if any card in entire size_t is dirty
                            if (((j & (sizeof(size_t) - 1)) == 0) && (*((size_t*)&cards[j]) & dirtyBits) == 0)
                            {
                                j += sizeof(size_t) - 1;
                                continue;
                            }

                            // skip nondirty
                            if (cards[j] != Satori::CardState::DIRTY)
                            {
                                continue;
                            }

                            size_t start = page->LocationForCard(&cards[j]);
                            do
                            {
                                // clean the card since it is going to be visited and marked through.
                                cards[j++] = resetValue;
                            } while (j < Satori::CARD_BYTES_IN_CARD_GROUP && cards[j] == Satori::CardState::DIRTY);

                            size_t end = page->LocationForCard(&cards[j]);
                            size_t objLimit = min(end, region->Start() + Satori::REGION_SIZE_GRANULARITY);

                            // do not allow card cleaning to delay until after checking IsMarkedAtomic
                            if (!considerAllMarked)
                            {
                                MemoryBarrier();
                            }

                            // Only marked objects need visiting, those can be found via the mark bitmap.
                            // That is much cheaper than walking objects from a known object start (FindObject),
                            // since that touches memory of every object on the way.
                            SatoriObject* o = considerAllMarked ?
                                region->FindObject(start, hint) :
                                region->FindMarkedObjectFrom(start, objLimit, hint);
                            if (o->Start() < objLimit)
                            {
                                hint = o;
                            }

                            // the lookup may find nothing in the range
                            while (o->Start() < objLimit)
                            {
                                if (!considerAllMarked)
                                {
                                    o = region->SkipUnmarked(o, objLimit);
                                    if (o->Start() == objLimit)
                                    {
                                        break;
                                    }
                                }

                                size_t size = o->Size();

                                // if (considerAllMarked || o->IsMarkedAtomic())
                                {
                                    o->ForEachObjectRef(
                                        [&](SatoriObject** ref)
                                        {
                                            SatoriObject* child = *ref;
                                            // same region and older than condemned: nothing to mark or record. (first, as it reads no memory)
                                            // (a candidate is condemned, so the region of such a child is not a candidate)
                                            if (child &&
                                                !(considerAllMarked && child->SameRegion(region)) &&
                                                !child->IsExternal())
                                            {
                                                // this must happen for every reference, not just for the first visit of the child.
                                                int candidateIndex = recorder.Record(ref, child->ContainingRegion());

                                                if (!child->IsMarkedOrOlderThan(condemnedGeneration) &&
                                                    recorder.Mark(child, candidateIndex))
                                                {
                                                    // the child is scanned from the chunk, not via a prefetch queue, so its bytes are counted now
                                                    recorder.CountLiveBytes(child, candidateIndex);
                                                    if (!dstChunk || !dstChunk->TryPush(child))
                                                    {
                                                        this->PushToMarkQueuesSlow(dstChunk, child);
                                                    }
                                                }
                                            }
                                        }, size, start, end, /* includeCollectibleAllocator */ true);
                                }
                                o = (SatoriObject*)(o->Start() + size);
                                hint = o;
                            }
                        }
                    }
                }

                // we do not see more cleaning work so clean the page state, use interlocked in case the page went dirty while we were working on it
                int8_t origState = Interlocked::CompareExchange(&page->CardState(), Satori::CardState::REMEMBERED, Satori::CardState::PROCESSING);
                _ASSERTE(origState != Satori::CardState::BLANK);
            }
        }
    );

    if (dstChunk)
    {
        m_workList->Push(dstChunk);
    }
}

void SatoriRecycler::CleanCards()
{
    m_incrRecording ?
        CleanCardsCore<true>() :
        CleanCardsCore<false>();
}

void SatoriRecycler::UpdatePointersThroughCards()
{
    SatoriWorkChunk* dstChunk = nullptr;
    m_heap->ForEachPage(
        [&](SatoriPage* page)
        {
            int8_t pageState = page->CardState();
            _ASSERTE(pageState < Satori::CardState::PROCESSING);
            if (pageState == Satori::CardState::REMEMBERED)
            {
                uint8_t currentScanTicket = GetCardScanTicket();
                if (page->ScanTicket() == currentScanTicket)
                {
                    // continue to next page
                    return;
                }

                // there is unfinished page. Maybe should ask for help
                MaybeAskForHelp();

                size_t groupCount = page->CardGroupCount();
                // add thread specific offset, to separate somewhat what threads read
                size_t offset = ThreadSpecificNumber(GlobalGcIndex()) % groupCount;
                for (size_t ii = 0; ii < groupCount; ii++)
                {
                    size_t i = SatoriUtil::WrapIndex(offset + ii, groupCount);
                    int8_t groupState = page->CardGroupState(i);
                    _ASSERTE(groupState < Satori::CardState::PROCESSING);
                    if (groupState == Satori::CardState::REMEMBERED)
                    {
                        uint8_t groupTicket = page->CardGroupScanTicket(i);
                        if (groupTicket == currentScanTicket)
                        {
                            continue;
                        }

                        // claim the group as complete, now we have to finish
                        page->CardGroupScanTicket(i) = currentScanTicket;

                        SatoriRegion* region = page->RegionForCardGroup(i);
                        _ASSERTE(region->Generation() >= 0);

                        // Wiping the group if ephemeral+remembered is an optimization,
                        // but, since we do that, we expect that it is done by now.
                        _ASSERTE(region->Generation() >= 2);

                        // invariant check: when marking/updating through cards the gen2 remset stays remset,
                        // thus should be marked through on every GC and should not fall far behind the tickets
                        _ASSERTE(groupTicket == 0 || groupTicket == 0xff || (uint8_t)(currentScanTicket - groupTicket) == 1);
                        int8_t* cards = page->CardsForGroup(i);
                        // where the previous walk in this group stopped, see FindObject
                        SatoriObject* hint = nullptr;
                        SatoriRelocatedRefQueue<16> updateQueue;
                        for (size_t j = 0; j < Satori::CARD_BYTES_IN_CARD_GROUP; j++)
                        {
                            // cards are often sparsely set, if j is aligned, check the entire size_t for 0
                            if (((j & (sizeof(size_t) - 1)) == 0) && *((size_t*)&cards[j]) == 0)
                            {
                                j += sizeof(size_t) - 1;
                                continue;
                            }

                            _ASSERTE(cards[j] < Satori::CardState::PROCESSING);
                            if (cards[j] != Satori::CardState::REMEMBERED)
                            {
                                continue;
                            }

                            size_t start = page->LocationForCard(&cards[j]);
                            do
                            {
                                _ASSERTE(cards[j] < Satori::CardState::PROCESSING);
                                // wipe the card. if the card is still valid we will set it back shortly.
                                // this is an optimization. we do not need this for correctness.
                                cards[j] = Satori::CardState::BLANK;
                                j++;
                            } while (j < Satori::CARD_BYTES_IN_CARD_GROUP && cards[j] == Satori::CardState::REMEMBERED);

                            size_t end = page->LocationForCard(&cards[j]);
                            size_t objLimit = min(end, region->Start() + Satori::REGION_SIZE_GRANULARITY);
                            SatoriObject* o = region->FindObject(start, hint);

                            // Refs are visited in address order, so refs in the same card come one after another
                            // and a card often has several that need it. Set each card once, when the first one is seen.
                            // (cards are aligned in absolute addresses, since pages are, thus address / card size
                            //  identifies the card)
                            size_t lastRememberedCard = 0;
                            do
                            {
                                size_t size = o->Size();
                                o->ForEachObjectRef(
                                    [&](SatoriObject** ppObject)
                                    {
                                        // prevent re-reading o, someone else could be doing the same update.
                                        SatoriObject* child = VolatileLoadWithoutBarrier(ppObject);
                                        // ignore common cases - child is null or in the same region, also skip externals
                                        if (child &&
                                            (((size_t)ppObject ^ (size_t)child) >= Satori::REGION_SIZE_GRANULARITY) &&
                                            !child->IsExternal())
                                        {
                                            if (child->IsRelocated</*notExternal*/true>())
                                            {
                                                updateQueue.Push(ppObject, child);
                                            }

                                            if (child->ContainingRegion()->Generation() < 2)
                                            {
                                                size_t card = (size_t)ppObject / Satori::BYTES_PER_CARD_BYTE;
                                                if (card != lastRememberedCard)
                                                {
                                                    page->SetCardForAddressOnly((size_t)ppObject);
                                                    lastRememberedCard = card;
                                                }
                                            }
                                        }
                                    },
                                    size,
                                    start,
                                    end,
                                    // The allocator is updated through its handle; its synthetic ref location
                                    // must not be used as a card address.
                                    /* includeCollectibleAllocator */ false
                                );

                                // The synthetic loader-allocator edge is remembered at the MethodTable slot.
                                if (start <= o->Start() && o->HasEphemeralCollectibleAllocator())
                                {
                                    page->SetCardForAddressOnly(o->Start());
                                }

                                o = (SatoriObject*)(o->Start() + size);
                                hint = o;
                            } while (o->Start() < objLimit);
                        }

                        updateQueue.Flush();
                    }
                }

                // All groups/cards are accounted in this page - either visited or claimed.
                // No updating work is left for this page, set the ticket to indicate that.
                page->ScanTicket() = currentScanTicket;
            }
        }
    );
}

bool SatoriRecycler::MarkHandles(int64_t deadline)
{
    ScanContext sc;
    sc.promotion = TRUE;
    sc.concurrent = !IsBlockingPhase();
    MarkContext c = MarkContext(this);
    sc._unused1 = &c;

    bool askedForHelp = false;
    bool revisit = SatoriHandlePartitioner::ForEachUnscannedPartition(
        [&](int p)
        {
            // there is work for us, so maybe there is more
            MaybeAskForHelpOnce(askedForHelp);
            _ASSERTE(m_condemnedGeneration > 0);

            sc.thread_number = p;
            GCScan::GcScanHandles(
                IsBlockingPhase() ? MarkFn</*isConservative*/ false> : MarkFnConcurrent</*isConservative*/ false>,
                m_condemnedGeneration,
                2,
                &sc);
        },
        deadline
    );

    if (c.m_WorkChunk != nullptr)
    {
        m_workList->Push(c.m_WorkChunk);
    }

    return revisit;
}

// Marks the secondaries of dependent handles whose primaries are marked, while the EE runs. Otherwise only the blocking
// phase does that, and the secondaries can hold large graphs that nothing else references. (a ConditionalWeakTable keeps
// its values like that)
// A secondary can make more primaries reachable, so the handles are scanned in rounds while a round finds something to mark,
// up to CC_DH_ROUNDS. A round starts once what is marked so far is drained, and ends when all its partitions are scanned.
// The blocking phase scans dependent handles as before. This only leaves less for it to mark.
// The rounds do not invite helpers on start because partitions are often tiny; a round that marks
// a lot invites when it publishes full work chunks. Surplus workers stand down once all partitions
// of the round are claimed and the mark queue is empty.
// Returns true if there is more work.
bool SatoriRecycler::MarkDependentHandlesConcurrent(int64_t deadline, bool* pWaitingForDh)
{
    int state = VolatileLoad(&m_ccDhState);
    if (state == CC_DH_STATE_DONE)
    {
        return false;
    }

    int count = SatoriHandlePartitioner::PartitionCount();
    if (state == CC_DH_STATE_IDLE)
    {
        // what is marked so far makes the primaries reachable, so that is drained first
        if (DrainMarkQueuesConcurrent(nullptr, deadline) || !m_workList->IsEmpty())
        {
            return true;
        }

        if (Interlocked::CompareExchange(&m_ccDhState, CC_DH_STATE_SCANNING, CC_DH_STATE_IDLE) == CC_DH_STATE_IDLE)
        {
            _ASSERTE(m_ccDhNext == count + 1);
            m_ccDhRound++;
            m_ccDhFinished = 0;
            m_ccDhMarked = 0;
            // publishes the round fields above before another thread can claim a partition of the round
            VolatileStore((int*)&m_ccDhNext, 0);
            state = CC_DH_STATE_SCANNING;
        }
        else
        {
            state = VolatileLoad(&m_ccDhState);
            if (state == CC_DH_STATE_DONE)
            {
                return false;
            }
        }
    }

    if (state == CC_DH_STATE_SCANNING)
    {
        ScanContext sc;
        sc.promotion = TRUE;
        sc.concurrent = true;
        MarkContext c = MarkContext(this);
        sc._unused1 = &c;

        while (true)
        {
            // a stale thread may claim a partition of a later round here, which is fine, the claim is all that is needed to scan it
            int p = VolatileLoad(&m_ccDhNext);
            if (p >= count)
            {
                break;
            }

            if (Interlocked::CompareExchange(&m_ccDhNext, p + 1, p) != p)
            {
                continue;
            }

            size_t marked = c.m_marked;
            sc.thread_number = p;
            GCScan::GcDhConcurrentScan(MarkDhSecondaryConcurrent, m_condemnedGeneration, 2, &sc);

            // what the partition marked is published before the round can end, so that the next round waits for it to be drained
            if (c.m_WorkChunk != nullptr)
            {
                m_workList->Push(c.m_WorkChunk);
                c.m_WorkChunk = nullptr;
            }

            if (c.m_marked != marked)
            {
                Interlocked::ExchangeAdd64(&m_ccDhMarked, (int64_t)(c.m_marked - marked));
            }

            if (Interlocked::Increment(&m_ccDhFinished) == count)
            {
                // the last partition of the round. Another round, if this one marked something.
                bool another = m_ccDhMarked != 0 && m_ccDhRound < CC_DH_ROUNDS;
                if (another)
                {
                    // keep the next round unclaimable and distinct from an active fully-claimed round
                    VolatileStore((int*)&m_ccDhNext, count + 1);
                }

                Interlocked::Exchange(&m_ccDhState, another ? CC_DH_STATE_IDLE : CC_DH_STATE_DONE);
                if (!IsWorkerThread() && m_activeWorkerFn)
                {
                    // Surplus workers stand down while the last partition is scanned. If an app
                    // thread finishes the round, invite a worker to run the next round or finish cleaning.
                    AskForHelp();
                }
            }

            if (deadline && (SatoriUtil::GetTimeStamp() - deadline > 0))
            {
                break;
            }
        }
    }

    // help with what the round has marked, while it is still going on elsewhere
    DrainMarkQueuesConcurrent(nullptr, deadline);

    if (pWaitingForDh != nullptr &&
        VolatileLoad(&m_ccDhState) == CC_DH_STATE_SCANNING &&
        VolatileLoad(&m_ccDhNext) == count &&
        m_workList->IsEmpty())
    {
        *pWaitingForDh = true;
    }

    return true;
}

// Marks the secondary of a dependent handle if its primary is marked. (see MarkDependentHandlesConcurrent)
// The handle may be freed or reused while we look at it. Then we may mark something that is not reachable, which is just
// floating garbage, since every value that a handle had since the last GC is a valid object until this GC is done.
/* static */
void SatoriRecycler::MarkDhSecondaryConcurrent(PTR_PTR_Object ppPrimary, PTR_PTR_Object ppSecondary, ScanContext* sc)
{
    size_t primary = (size_t)VolatileLoadWithoutBarrier(ppPrimary);
    if (primary == 0)
    {
        return;
    }

#ifdef DEBUG_DestroyedHandleValue
    // we can race with destroy handle during concurrent scan
    if (primary == (size_t)DEBUG_DestroyedHandleValue)
        return;
#endif //DEBUG_DestroyedHandleValue

    MarkContext* markContext = (MarkContext*)sc->_unused1;
    SatoriObject* o = (SatoriObject*)primary;
    if (!o->IsExternal())
    {
        SatoriRegion* region = o->ContainingRegion();
        // can't see marks in regions which are tracking escapes, bitmap is in use. The blocking scan will look again.
        if (region->MaybeEscapeTrackingAcquire())
        {
            return;
        }

        if (region->Generation() <= markContext->m_condemnedGeneration && !o->IsMarkedAtomic())
        {
            return;
        }
    }

    // a freed handle has its secondary cleared after the primary, to 0
    size_t secondary = (size_t)VolatileLoadWithoutBarrier(ppSecondary);
    if (secondary == 0)
    {
        return;
    }

    o = (SatoriObject*)secondary;
    if (o->IsExternal())
    {
        return;
    }

    SatoriRegion* region = o->ContainingRegion();
    // can't mark in regions which are tracking escapes, bitmap is in use
    if (region->MaybeEscapeTrackingAcquire())
    {
        return;
    }

    if (region->Generation() <= markContext->m_condemnedGeneration &&
        !o->IsMarkedAtomic() &&
        o->TrySetMarkedAtomic())
    {
        uint16_t candidateIndex = region->RelocationCandidateIndex();
        if (candidateIndex != 0)
        {
            markContext->m_recycler->CountDirectCandidateMark(candidateIndex, o);
        }

        markContext->PushToMarkQueues(o);
        markContext->m_marked++;
    }
}

#ifdef FEATURE_JAVAMARSHAL
void SatoriRecycler::MarkBridgeObjects()
{
    _ASSERTE(IsBlockingPhase());

    ScanContext sc;
    sc.promotion = TRUE;

    // Analyze the unreachable graph with all marking workers stopped. The bridge
    // temporarily borrows object headers and restores them before returning.
    size_t count;
    uint8_t** objects = GCScan::GcProcessBridgeObjects(m_condemnedGeneration, max_generation, &sc, &count);

    // Keep every bridge alive until the client releases its handle, including
    // when it is still processing the results of a previous collection.
    MarkContext c = MarkContext(this);
    sc._unused1 = &c;
    for (size_t i = 0; i < count; i++)
    {
        MarkFn</*isConservative*/ false>((Object**)&objects[i], &sc, 0);
    }

    if (c.m_WorkChunk != nullptr)
    {
        m_workList->Push(c.m_WorkChunk);
    }

    // Bridge roots can also make dependent-handle secondaries reachable.
    MarkNewReachable();
}
#endif

void SatoriRecycler::ShortWeakPtrScan()
{
    SatoriHandlePartitioner::StartNextScan();
    RunWithHelp(&SatoriRecycler::ShortWeakPtrScanWorker);
}

void SatoriRecycler::ShortWeakPtrScanWorker()
{
    ScanContext sc;
    sc.promotion = TRUE;
    bool askedForHelp = false;
    SatoriHandlePartitioner::ForEachUnscannedPartition(
        [&](int p)
        {
            // there is work for us, so maybe there is more
            MaybeAskForHelpOnce(askedForHelp);

            sc.thread_number = p;
            GCScan::GcShortWeakPtrScan(m_condemnedGeneration, 2, &sc);
        }
    );
}

void SatoriRecycler::LongWeakPtrScan()
{
    SatoriHandlePartitioner::StartNextScan();
    m_syncBlockCacheScanDone = 0;
    RunWithHelp(&SatoriRecycler::LongWeakPtrScanWorker);
}

void SatoriRecycler::LongWeakPtrScanWorker()
{
    ScanContext sc;
    sc.promotion = TRUE;
    bool askedForHelp = false;
    SatoriHandlePartitioner::ForEachUnscannedPartition(
        [&](int p)
        {
            // there is work for us, so maybe there is more
            MaybeAskForHelpOnce(askedForHelp);

            sc.thread_number = p;
            GCScan::GcWeakPtrScan(m_condemnedGeneration, 2, &sc);
        }
    );

    if (!m_syncBlockCacheScanDone &&
        Interlocked::CompareExchange(&m_syncBlockCacheScanDone, 1, 0) == 0)
    {
        // scan for deleted entries in the syncblk cache
        // sc is not really used, but must have "promotion == TRUE" if HeapVerify is on.
        GCScan::GcWeakPtrScanBySingleThread(m_condemnedGeneration, 2, &sc);
    }
}

void SatoriRecycler::ScanFinalizables()
{
    SatoriFinalizationQueue* queue = m_heap->FinalizationQueue();
    queue->ResetOverflow(m_condemnedGeneration);
    RunWithHelp(&SatoriRecycler::ScanAllFinalizableRegionsWorker);

    // the drains above are lock-free, restore what was actually drained
    m_ephemeralFinalizationTrackingRegions->ResetAfterUnsafeDrain();
    if (m_condemnedGeneration == 2)
    {
        m_tenuredFinalizationTrackingRegions->ResetAfterUnsafeDrain();
    }

    RunWithHelp(&SatoriRecycler::QueueCriticalFinalizablesWorker);
    m_finalizationPendingRegions->ResetAfterUnsafeDrain();

    // Marking-work allocation can fail; an empty overflowed queue also needs a finalizer retry.
    if (queue->HasItems() || queue->OverflowedGen() != 0)
    {
        GCToEEInterface::EnableFinalization(true);
    }
}

// A thread that scans finalizables collects here the handles that eager finalization destroys. (see DeferHandleDestroy)
struct DeferredHandles
{
    SatoriRecycler* recycler;
    SatoriWorkChunk* chunk;
};

static thread_local DeferredHandles t_deferredHandles;

void SatoriRecycler::ScanAllFinalizableRegionsWorker()
{
    MarkContext c = MarkContext(this);

    // Eager finalization of a weak reference destroys its handle, which takes the lock of the handle table often enough
    // to be a large part of the pause. Leave that for after the pause, except when the sweeping is not left either. (see UpdateRegions)
    bool deferHandles = SatoriUtil::IsConcurrentEnabled() && !m_forceCompact && !m_forceBlocking;
    if (deferHandles)
    {
        t_deferredHandles.recycler = this;
        GCScan::SetDeferHandleDestroy(&SatoriRecycler::DeferHandleDestroy);
    }

    // every scanned region gets rerouted, so stage the pushes and splice once per destination
    SatoriShardedRegionQueue::Batch pending(m_finalizationPendingRegions);
    SatoriShardedRegionQueue::Batch eph(m_ephemeralRegions);
    SatoriShardedRegionQueue::Batch ten(m_tenuredRegions);

    ScanFinalizableRegions(m_ephemeralFinalizationTrackingRegions, &c, &pending, &eph, &ten);
    _ASSERTE(m_reusableRegions->IsEmpty());
    
    if (m_condemnedGeneration == 2)
    {
        ScanFinalizableRegions(m_tenuredFinalizationTrackingRegions, &c, &pending, &eph, &ten);
    }

    m_finalizationPendingRegions->Append(&pending);
    m_ephemeralRegions->Append(&eph);
    m_tenuredRegions->Append(&ten);

    if (deferHandles)
    {
        GCScan::SetDeferHandleDestroy(nullptr);
        if (t_deferredHandles.chunk != nullptr)
        {
            PushDeferredHandles(t_deferredHandles.chunk);
        }

        t_deferredHandles = {};
    }

    if (c.m_WorkChunk != nullptr)
    {
        m_workList->Push(c.m_WorkChunk);
    }
}

// Takes a handle that eager finalization destroys, to destroy it after the pause. (see ScanAllFinalizableRegionsWorker)
// Until then, the rest of this GC treats it as any other handle: the long weak scan clears a dead target and
// relocation updates a live one. The target of a strong handle is already marked, since strong handles are roots.
// The next GC destroys what is left before it scans any handles. (see DrainDeferredSweepQueueConcurrent)
bool SatoriRecycler::DeferHandleDestroy(OBJECTHANDLE handle, uint32_t type)
{
    // the type goes into the low bits of the handle, which is pointer aligned
    if (type > 3)
    {
        return false;
    }

    DeferredHandles& d = t_deferredHandles;
    SatoriWorkChunk* chunk = d.chunk;
    if (chunk == nullptr || !chunk->HasSpace())
    {
        SatoriWorkChunk* fresh = d.recycler->m_heap->Allocator()->TryGetWorkChunk();
        if (fresh == nullptr)
        {
            // nowhere to keep the handle, destroy it now
            return false;
        }

        if (chunk != nullptr)
        {
            d.recycler->PushDeferredHandles(chunk);
        }

        d.chunk = chunk = fresh;
    }

    chunk->Push((SatoriObject*)((size_t)handle | type));
    return true;
}

void SatoriRecycler::PushDeferredHandles(SatoriWorkChunk* chunk)
{
    // counted before it is pushed, so that the count is never behind the list
    Interlocked::Increment(&m_deferredHandleFreeCount);
    m_deferredHandleFrees.Push(chunk);
}

void SatoriRecycler::FreeDeferredHandles(SatoriWorkChunk* chunk)
{
    // Many threads may free chunks at once, and freeing one handle at a time contends for the handle caches.
    // Free the handles of each type together instead. The type is in the low bits. (see DeferHandleDestroy)
    size_t count = chunk->Count();
    size_t start = 0;
    for (uint32_t type = 0; start < count; type++)
    {
        _ASSERTE(type <= 3);
        size_t end = start;
        for (size_t i = start; i < count; i++)
        {
            size_t item = (size_t)chunk->Item(i);
            if ((item & 3) == type)
            {
                chunk->Item(i) = chunk->Item(end);
                chunk->Item(end++) = (SatoriObject*)(item & ~(size_t)3);
            }
        }

        if (end > start)
        {
            GCScan::DestroyDeferredHandles((OBJECTHANDLE*)&chunk->Item(start), end - start, type);
        }

        start = end;
    }

    chunk->Clear();
    m_heap->Allocator()->ReturnWorkChunk(chunk);
    Interlocked::Decrement(&m_deferredHandleFreeCount);
}

void SatoriRecycler::ScanFinalizableRegions(SatoriShardedRegionQueue* queue, MarkContext* markContext, SatoriShardedRegionQueue::Batch* pending, SatoriShardedRegionQueue::Batch* eph, SatoriShardedRegionQueue::Batch* ten)
{
    SatoriRegion* region = queue->TryPopDrainOnly();
    if (region)
    {
        MaybeAskForHelp();
        do
        {
            _ASSERTE(region->Generation() <= m_condemnedGeneration);
            uint16_t candidateIndex = region->RelocationCandidateIndex();
            bool hasCF = region->PendFinalizables(
                [&](SatoriObject* finalizable)
                {
                    // Only us look at finalizables from this region right now
                    // and no other marking is happening.
                    // No need for this to be atomic.
                    finalizable->SetMarked();
                    if (candidateIndex != 0)
                    {
                        CountDirectCandidateMark(candidateIndex, finalizable);
                    }

                    markContext->PushToMarkQueues(finalizable);
                },
                m_condemnedGeneration
            );

            if (hasCF)
            {
                pending->Push(region);
            }
            else
            {
                if (region->Generation() == 2)
                {
                    ten->Push(region);
                }
                else
                {
                    PushToEphemeralBatch(eph, region);
                }
            }
        } while ((region = queue->TryPopDrainOnly()));
    }
}

void SatoriRecycler::QueueCriticalFinalizablesWorker()
{
    SatoriShardedRegionQueue::Batch eph(m_ephemeralRegions);
    SatoriShardedRegionQueue::Batch ten(m_tenuredRegions);

    SatoriRegion* region = m_finalizationPendingRegions->TryPopDrainOnly();
    if (region)
    {
        MaybeAskForHelp();
        do
        {
            region->PendCfFinalizables(m_condemnedGeneration);
            if (region->Generation() == 2)
            {
                ten.Push(region);
            }
            else
            {
                PushToEphemeralBatch(&eph, region);
            }
        } while ((region = m_finalizationPendingRegions->TryPopDrainOnly()));

        m_ephemeralRegions->Append(&eph);
        m_tenuredRegions->Append(&ten);
    }
}

void SatoriRecycler::DependentHandlesInitialScan()
{
    SatoriHandlePartitioner::StartNextScan();
    RunWithHelp(&SatoriRecycler::DependentHandlesInitialScanWorker);
}

void SatoriRecycler::DependentHandlesInitialScanWorker()
{
    ScanContext sc;
    sc.promotion = TRUE;
    MarkContext c = MarkContext(this);
    sc._unused1 = &c;

    bool askedForHelp = false;
    SatoriHandlePartitioner::ForEachUnscannedPartition(
        [&](int p)
        {
            // there is work for us, so maybe there is more
            MaybeAskForHelpOnce(askedForHelp);

            sc.thread_number = p;
            GCScan::GcDhInitialScan(MarkFn</*isConservative*/ false>, m_condemnedGeneration, 2, &sc);
        }
    );

    if (c.m_WorkChunk != nullptr)
    {
        m_workList->Push(c.m_WorkChunk);
    }
}

void SatoriRecycler::DependentHandlesRescan()
{
    SatoriHandlePartitioner::StartNextScan();
    RunWithHelp(&SatoriRecycler::DependentHandlesRescanWorker);
}

void SatoriRecycler::DependentHandlesRescanWorker()
{
    ScanContext sc;
    sc.promotion = TRUE;
    MarkContext c = MarkContext(this);
    sc._unused1 = &c;

    bool askedForHelp = false;
    SatoriHandlePartitioner::ForEachUnscannedPartition(
        [&](int p)
        {
            sc.thread_number = p;
            if (GCScan::GcDhUnpromotedHandlesExist(&sc))
            {
                // there is work for us, so maybe there is more
                MaybeAskForHelpOnce(askedForHelp);

                GCScan::GcDhReScan(&sc);
            }
        }
    );

    if (c.m_WorkChunk != nullptr)
    {
        m_workList->Push(c.m_WorkChunk);
    }
}

void SatoriRecycler::PromoteHandlesAndFreeRelocatedRegions()
{
    // NB: we may promote some objects in gen1 gc, but it is ok if handles stay young.
    //     promote handles only after en-masse promotion. Then every survivor is in gen2, or demoted and
    //     marked as a root by gen1 GCs, so the young handles can go straight to gen2.
    if (m_promoteAllRegions)
    {
        SatoriHandlePartitioner::StartNextScan();
    }

    RunWithHelp(&SatoriRecycler::PromoteSurvivedHandlesAndFreeRelocatedRegionsWorker);

    // the relocated drain above is lock-free
    m_relocatedRegions->ResetAfterUnsafeDrain();
}

void SatoriRecycler::PromoteSurvivedHandlesAndFreeRelocatedRegionsWorker()
{
    if (m_promoteAllRegions)
    {
        ScanContext sc;
        sc.promotion = TRUE;
        // no need for scan context. we do not create more work here.
        sc._unused1 = nullptr;

        bool askedForHelp = false;
        SatoriHandlePartitioner::ForEachUnscannedPartition(
            [&](int p)
            {
                // there is work for us, so maybe there is more
                MaybeAskForHelpOnce(askedForHelp);

                sc.thread_number = p;
                // promote gen1 handles
                GCScan::GcPromotionsGranted(1, 2, &sc);
            }
        );
    }

    FreeRelocatedRegionsWorker();
}

void SatoriRecycler::FreeLogicallyEmptyRegion(SatoriRegion* curRegion, bool hasMarks)
{
    // Blank and return an unoccupied region.
    // The biggest cost here could be clearing marks, which is often is not needed
    // as logically empty regions would have nothing marked. (one exception: evacuated regions)
    // The rest is a fairly relatively cheap wiping of metadata fields.
    // Thus we do not defer freeing - once we know a region is empty, we free it.

    _ASSERTE(!curRegion->IsPinnedByMark());

    // NOTE: MakeBlank will assert that nothing is marked.
    if (hasMarks)
    {
        curRegion->ClearMarks();
    }

    bool isNurseryRegion = curRegion->IsAttachedToAllocatingOwner();
    if (isNurseryRegion)
    {
        curRegion->DetachFromAlocatingOwnerRelease();
    }

    curRegion->MakeBlank();
    // GC work-chunk allocations and the non-suspendable trimmer can use allocator queues even during blocking GC.
    m_heap->Allocator()->ReturnRegion(curRegion);
}

void SatoriRecycler::FreeRelocatedRegionsWorker()
{
    SatoriRegion* curRegion = m_relocatedRegions->TryPopDrainOnly();
    if (curRegion)
    {
        MaybeAskForHelp();
        do
        {
            FreeLogicallyEmptyRegion(curRegion, /* hasMarks */ true);
        } while ((curRegion = m_relocatedRegions->TryPopDrainOnly()));
    }
}

NOINLINE
void SatoriRecycler::Plan()
{
    _ASSERTE(m_ephemeralFinalizationTrackingRegions->IsEmpty());
    if (m_condemnedGeneration == 2)
    {
        _ASSERTE(m_tenuredFinalizationTrackingRegions->IsEmpty());
    }

#if _DEBUG
    auto setHasMarksFn = [&](SatoriRegion* region)
    {
        _ASSERTE(!region->HasMarksSet());
        region->HasMarksSet() = true;
    };

    // we have just marked all condemened generations
    m_ephemeralRegions->ForEachRegion(setHasMarksFn);
    if (m_condemnedGeneration == 2)
    {
        m_tenuredRegions->ForEachRegion(setHasMarksFn);
    }
#endif

    // Gen1 allocations are accounted for by every blocking collection.
    size_t allocatedInCycle = m_gen1AddedSinceLastCollection;
    m_gen1AddedSinceLastCollection = 0;
    m_lastAllocatedInCycle = allocatedInCycle;

    // The budget says when a GC is requested, not how much is allocated before it completes.
    // Include what mutators allocated past the previous budget while waiting for GcRate and concurrent marking.
    size_t overrun = allocatedInCycle > m_prevGen1Budget ? allocatedInCycle - m_prevGen1Budget : 0;
    m_gen1OverrunPerCycle = max(overrun, (m_gen1OverrunPerCycle * 7 + overrun) / 8);
    size_t expectedGen1 = min(m_availableMemory, m_gen1Budget + m_gen1OverrunPerCycle);
    // When memory is low, any free space that the allocations can take saves memory. (see AdjustHeuristics)
    m_reusableLimit = m_isMemoryLow ? INT64_MAX : (int64_t)(expectedGen1 / 100 * m_reusableTargetPercent);
    m_reusableLimitAtPlan = m_reusableLimit;
    m_expectedGen1 = expectedGen1;

    size_t estimatedReclaim = m_estimatedEphemeralReclaim;
    if (m_condemnedGeneration == 2)
    {
        estimatedReclaim += m_estimatedTenuredReclaim;
    }

    // gen1 is always rebuilt, clear counters
    m_occupancyAcc[1] = 0;
    m_estimatedEphemeralReclaim = 0;
    if (m_incrSummary == nullptr && SatoriUtil::IsIncrementalRelocation() && IsLowLatencyMode())
    {
        IncrStartSummarizing();
    }

    if (m_incrGen1Summary != nullptr)
    {
        IncrGen1SummaryReset();
    }

    if (m_promoteAllRegions)
    {
        // Direct Gen2 allocations enter occupancy when Gen2 is rebuilt.
        m_gen2AddedSinceLastCollection = 0;
        m_occupancyAcc[2] = 0;
        m_estimatedTenuredReclaim = 0;
        m_demotedOccupancyAcc = 0;

        // All tenured regions leave the queues now and the ones that stay will be pushed back.
        if (m_incrSummary != nullptr)
        {
            IncrSummaryReset();
        }
    }

    // If we do relocation, we are committed to do pointer updates.
    // At an extreme we do not want to relocate one region
    // and then go through 100 regions and update pointers.
    //
    // As crude criteria, we will do relocations if at least some fraction
    // of condemned regions wants to participate. And at least 2 total.
    // And an average region would yield 1/2 region free space.
    // NOTE: Regions must be no more than 1/2 full to be considered candidates,
    //       but for presweepable we only guess that they would have that much.
    //       After presweep we may find otherwise. Too many mispredicted cases
    //       could add up to denying relocation after planning. That is not a
    //       problem, just some regions would be swept in STW and the rest
    //       concurrently. It is actually when we compact, then presweeping is
    //       a bit of a waste if we end up relocating the swept region.
    //       We pay presweep price for the quality of relocation. Relocation
    //       is not cheap, so better be effective.
    size_t desiredReclaim = 0;
    // forced compaction relocates whatever can be relocated.
    if (!m_forceCompact && !SatoriUtil::IsForceCompact())
    {
        // Note: this is relative to region count not occupancy,
        //       since relocation has no effect on occipancy.
        if (m_condemnedGeneration == 2)
        {
            // gen2 free space may hang around for a while, so we compact if can reclaim ~1/6 of space
            desiredReclaim = (m_condemnedRegionsCount / 3 + 2) * Satori::REGION_SIZE_GRANULARITY / 2;
        }
        else
        {
            // gen1 can reuse most of free space, so compact only if ~1/2 can be reclaimed
            desiredReclaim = (m_condemnedRegionsCount / 1 + 2) * Satori::REGION_SIZE_GRANULARITY / 2;
        }
    }

    if (m_isRelocating == false)
    {
        // This is the case when we do not do regular relocation (low latency mode or gcRelocatingGen2=0).
        // We may still relocate incrementally, if candidates were selected before marking. (only in low latency mode)
        if (m_incrSelectionDone)
        {
            PlanIncrementalRelocation();
        }
        else
        {
            DenyRelocation();
        }

        return;
    }

    // Candidates were selected in low latency mode, but the mode has changed since. We relocate regularly then.
    if (m_incrSelectionDone)
    {
        CancelIncrementalRelocation();
    }

    if (estimatedReclaim < desiredReclaim)
    {
        DenyRelocation();
        return;
    }

    // plan relocations
    RunWithHelp(&SatoriRecycler::PlanWorker);

    // the drains above are lock-free, restore what was actually drained
    m_ephemeralRegions->ResetAfterUnsafeDrain();
    if (m_condemnedGeneration == 2)
    {
        m_tenuredRegions->ResetAfterUnsafeDrain();
    }

    // The actual relocatable number could be less than the estimate due to pinning
    // or if this is gen1, which can reuse more.
    // Check again if it we are still meeting the relocation criteria.
    size_t relocatableActual = m_estimatedEphemeralReclaim;
    m_estimatedEphemeralReclaim = 0;

    // This can happen when we are too optimistic about preswept candidates
    // and they did not result in 1/2 reclaim as we thought.
    // We could have skipped presweeping, if we could know.
    //    _ASSERTE(relocatableActual <= relocatableEstimate);
    if (relocatableActual <= desiredReclaim)
    {
        m_stayingRegions->AppendUnsafe(m_relocatingRegions);
        DenyRelocation();
    }
}

void SatoriRecycler::DenyRelocation()
{
    m_isRelocating = false;

    // put all affected regions into staying queue
    if (m_promoteAllRegions)
    {
        m_stayingRegions->AppendUnsafe(m_ephemeralRegions);
        m_stayingRegions->AppendUnsafe(m_tenuredRegions);
        m_stayingRegions->AppendUnsafe(m_tenuredFinalizationTrackingRegions);
    }
    else
    {
        m_stayingRegions->AppendUnsafe(m_ephemeralRegions);
    }
}

void SatoriRecycler::PlanWorker()
{
    PlanRegions(m_ephemeralRegions);

    if (m_condemnedGeneration == 2)
    {
        PlanRegions(m_tenuredRegions);
    }
}

void SatoriRecycler::PlanRegions(SatoriShardedRegionQueue* regions)
{
    _ASSERTE(m_isRelocating);

    SatoriRegion* curRegion = regions->TryPopDrainOnly();
    if (curRegion)
    {
        MaybeAskForHelp();

        do
        {
            _ASSERTE(curRegion->Generation() <= m_condemnedGeneration);

            if (curRegion->IsPreSweepCandidate(m_condemnedGeneration == 2))
            {
                curRegion->PreSweep();
            }

            if (curRegion->Occupancy() == 0)
            {
                FreeLogicallyEmptyRegion(curRegion, /* hasMarks */ false);
            }
            // select relocation candidates and relocation targets according to sizes.
            else
            {
                size_t reclaim = curRegion->IsUnmovable() ? 0 : curRegion->ReclaimSizeIfRelocated(m_promoteAllRegions);
                if (reclaim)
                {
                    // we use m_estimatedEphemeralReclaim to accumulate current estimate
                    // which is likely to come up with a better estimate if we did any presweeping.
                    Interlocked::ExchangeAdd64(&m_estimatedEphemeralReclaim, reclaim);

                    // When relocating, we want to start with larger regions
                    // They are harder to fit and if cannot fit, we get extra targets.
                    // It is better to get extra targets early, to have more ways to use them.
                    if (curRegion->Occupancy() > Satori::REGION_SIZE_GRANULARITY * 2 / 5)
                    {
                        m_relocatingRegions->Push(curRegion);
                    }
                    else
                    {
                        m_relocatingRegions->Enqueue(curRegion);
                    }

                    continue;
                }
                else
                {
                    // no point to relocate
                    AddRelocationTarget(curRegion);
                }
            }
        } while ((curRegion = regions->TryPopDrainOnly()));
    }
}

void SatoriRecycler::AddRelocationTarget(SatoriRegion* region)
{
    int maxFreeBucket = region->GetMaxFreeBucket();
    if (maxFreeBucket < 0)
    {
        m_stayingRegions->Push(region);
    }
    else
    {
        _ASSERTE(maxFreeBucket < Satori::FREELIST_COUNT);
        // within the same bucket, we'd prefer to fill up pinned ones first
        if (region->IsUnmovable())
        {
            m_relocationTargets[maxFreeBucket]->Push(region);
        }
        else
        {
            m_relocationTargets[maxFreeBucket]->Enqueue(region);
        }
    }
}

SatoriRegion* SatoriRecycler::GetOrAddRelocationTarget(SatoriRegion* region, size_t allocSize)
{
    int maxFreeBucket = region->GetMaxFreeBucket();
    _ASSERTE(maxFreeBucket >= 0);
    _ASSERTE(maxFreeBucket < Satori::FREELIST_COUNT);
    _ASSERTE(!region->IsUnmovable());

    SatoriRegion* result = m_relocationTargets[maxFreeBucket]->PopOrPush(region);
    if (result)
    {
        size_t allocStart = result->StartAllocating(allocSize);
        _ASSERTE(allocStart);
    }

    return result;
}

SatoriRegion* SatoriRecycler::TryGetRelocationTarget(size_t allocSize, bool existingRegionOnly)
{
    //make this occasionally fail in debug to be sure we can handle low memory case.
#if _DEBUG
    if (allocSize % 1024 == 0)
    {
        return nullptr;
    }
#endif

    int32_t bucket = SatoriUtil::BucketForAlloc(allocSize);
    _ASSERTE(bucket >= 0);

    // Note: If we ever want to relocate more than half region (to force compaction or whatever),
    // we will not find any suitable buckets.
    // That is ok, it will have to be to a fresh region, which will always fit.
    for (; bucket < Satori::FREELIST_COUNT; bucket++)
    {
        SatoriShardedRegionQueue* queue = m_relocationTargets[bucket];
        if (queue)
        {
            SatoriRegion* region = queue->TryPop();
            if (region)
            {
                size_t allocStart = region->StartAllocating(allocSize);
                _ASSERTE(allocStart);
                return region;
            }
        }
    }

    if (existingRegionOnly)
    {
        return nullptr;
    }

    _ASSERTE(SatoriRegion::RegionSizeForAlloc(allocSize) == Satori::REGION_SIZE_GRANULARITY);
    SatoriRegion* newRegion = m_heap->Allocator()->GetRegion(Satori::REGION_SIZE_GRANULARITY);
    if (newRegion)
    {
        newRegion->SetGeneration(m_condemnedGeneration);
        newRegion->DoNotSweep() = true;
        if (newRegion->Generation() == 2)
        {
            newRegion->RearmCardsForTenured();
        }
    }

    return newRegion;
}

void SatoriRecycler::Relocate()
{
    if (m_isRelocating)
    {
        int64_t startTicks = m_isIncrementalRelocation ? minipal_hires_ticks() : 0;
        RunWithHelp(&SatoriRecycler::RelocateWorker);
        if (m_isIncrementalRelocation)
        {
            m_incrMeasuredTicks += minipal_hires_ticks() - startTicks;
        }

        // the drains above are lock-free, restore what was actually drained
        m_relocatingRegions->ResetAfterUnsafeDrain();
        if (m_condemnedGeneration != 2 && m_promoteAllRegions)
        {
            m_tenuredRegions->ResetAfterUnsafeDrain();
            m_tenuredFinalizationTrackingRegions->ResetAfterUnsafeDrain();
        }
    }
}

void SatoriRecycler::AddTenuredRegionsToPlan(SatoriShardedRegionQueue* regions)
{
    _ASSERTE(m_isRelocating);

    SatoriRegion* curRegion = regions->TryPopDrainOnly();
    if (curRegion)
    {
        MaybeAskForHelp();
        do
        {
            // we mark only condemened generations
            _ASSERTE(!curRegion->HasMarksSet());
            // condemned regions should go through Plan
            _ASSERTE(curRegion->Generation() > m_condemnedGeneration);
            AddRelocationTarget(curRegion);
        } while ((curRegion = regions->TryPopDrainOnly()));
    }
}

void SatoriRecycler::RelocateWorker()
{
    _ASSERTE(m_isRelocating);

    if (m_condemnedGeneration != 2 && m_promoteAllRegions)
    {
        AddTenuredRegionsToPlan(m_tenuredRegions);
        AddTenuredRegionsToPlan(m_tenuredFinalizationTrackingRegions);
    }

    SatoriRegion* curRegion = m_relocatingRegions->TryPopDrainOnly();
    if (curRegion)
    {
        MaybeAskForHelp();
        do
        {
            RelocateRegion(curRegion);
        } while ((curRegion = m_relocatingRegions->TryPopDrainOnly()));
    }
}

void SatoriRecycler::RelocateRegion(SatoriRegion* relocationSource)
{
    // the region must be in after marking and before sweeping state
    _ASSERTE(relocationSource->HasMarksSet());
    // TODO: VS we could relocate demoted if next GC is Full GC,
    //       but would need to free the gen2 trackers.
    //       Also see ReclaimSizeIfRelocated, which assumes these do not relocate.
    //       Think if that is worth the trouble.
    _ASSERTE(!relocationSource->IsDemoted());

    relocationSource->Verify(true);

    size_t maxBytesToCopy = relocationSource->Occupancy();

    // If the region could be used as a target for itself,
    // there could be more like this, do not ask for a free region.
    // We would rather make this one a target of relocations.
    bool existingRegionOnly = relocationSource->GetMaxFreeBucket() >= SatoriUtil::BucketForAlloc(maxBytesToCopy);

    if (m_isIncrementalRelocation)
    {
        // The occupancy is from the last sweep and includes what has died since then.
        // We know what is alive now, and that is what we need a target for.
        // We selected this region to be relocated, so we do not want to make it a target instead.
        size_t objLimit = relocationSource->Start() + Satori::REGION_SIZE_GRANULARITY;
        size_t liveBytes = 0;
        SatoriObject* liveObj = relocationSource->FirstObject();
        // This is the first pass over the live objects of a sparse region and it waits on their headers, like a sweep.
        SatoriRegion::SweepPrefetcher livePrefetcher;
        relocationSource->SweepPrefetchStart(livePrefetcher, liveObj);
        do
        {
            liveObj = relocationSource->SkipUnmarked(liveObj);
            if (liveObj->Start() >= objLimit)
            {
                break;
            }

            relocationSource->SweepPrefetchAdvance(livePrefetcher, liveObj);
            size_t size = liveObj->Size();
            liveBytes += size;
            liveObj = (SatoriObject*)(liveObj->Start() + size);
        } while (liveObj->Start() < objLimit);

        if (liveBytes == 0)
        {
            // nothing to copy and no live references to it to update.
            SatoriRegion::NoteDeadBytes(relocationSource->Occupancy(), 0, relocationSource->SweptOccupancy());
            FreeLogicallyEmptyRegion(relocationSource, /* hasMarks */ false);
            return;
        }

        maxBytesToCopy = max(liveBytes, (size_t)Satori::MIN_FREELIST_CAPACITY);
        existingRegionOnly = false;
    }

    // In gen2 a source that no existing span fits as a whole is spread over existing spans
    // before it takes a fresh region. (see RelocateRegionSplit)
    bool split = m_condemnedGeneration == 2 &&
        !m_isIncrementalRelocation &&
        !existingRegionOnly;

    SatoriRegion* relocationTarget = TryGetRelocationTarget(maxBytesToCopy, existingRegionOnly || split);
    if (!relocationTarget && split && !RelocateRegionSplit(relocationSource, maxBytesToCopy))
    {
        // the objects of types with finalizers did not fit an existing span. All of the source goes to one region.
        relocationTarget = TryGetRelocationTarget(maxBytesToCopy, /*existingRegionOnly*/ false);
        split = false;
    }

    if (!relocationTarget)
    {
        if (existingRegionOnly)
        {
            // we did not found a target, but the region could fit into its own free.
            // we will make it a target instead.
            // however, there could be be more like this, and we do not want all become targets,
            // so we use GetOrAdd.
            relocationTarget = GetOrAddRelocationTarget(relocationSource, maxBytesToCopy);
            if (!relocationTarget)
            {
                return;
            }
        }
        else if (split)
        {
            // RelocateRegionSplit took care of the source.
            return;
        }
        else
        {
            // we could not get a region. we must be low on available memory.
            // we can still try using the source region as a target for other relocations.
            AddRelocationTarget(relocationSource);
            return;
        }
    }

    // allocate space for relocated objects
    size_t dst = relocationTarget->Allocate(maxBytesToCopy, /*zeroInitialize*/ false);
    if (dst == 0)
    {
        // Restore the target's free span and keep the source intact for sweeping.
        relocationTarget->StopAllocating();
        AddRelocationTarget(relocationTarget);
        AddRelocationTarget(relocationSource);
        return;
    }

    // transfer finalization trackers only after the destination is secured
    bool sourceHasFinalizables = relocationSource->HasFinalizables();
    relocationTarget->TakeFinalizerInfoFrom(relocationSource);

    // actually relocate src objects into the allocated space.
    size_t dstOrig = dst;
    size_t objLimit = relocationSource->Start() + Satori::REGION_SIZE_GRANULARITY;
    SatoriObject* o = relocationSource->FirstObject();

    // the target is typically marked, unless it is freshly allocated or in a higher generation
    // preserve marked state by copying marks
    bool relocationIsPromotion = relocationTarget->Generation() > m_condemnedGeneration;
    bool needToCopyMarks = !(relocationIsPromotion || relocationTarget->DoNotSweep());
    _ASSERTE(relocationTarget->HasMarksSet() == needToCopyMarks);

    int32_t objectsRelocated = 0;
    SatoriRegion::SweepPrefetcher prefetcher;
    relocationSource->SweepPrefetchStart(prefetcher, o);
    do
    {
        o = relocationSource->SkipUnmarked(o);
        if (o->Start() >= objLimit)
        {
            _ASSERTE(o->Start() == objLimit);
            break;
        }

        // marking is done and we have the region to ourselves
        _ASSERTE(o->IsMarked());
        _ASSERTE(!o->IsFree());
        _ASSERTE(!o->IsUnmovable());
        relocationSource->SweepPrefetchAdvance(prefetcher, o);

        size_t size = o->Size();
        memcpy((void*)(dst - sizeof(size_t)), (void*)(o->Start() - sizeof(size_t)), size);
        // record the new location of the object by storing it in the syncblock space.
        *((size_t*)o - 1) = dst;

        if (needToCopyMarks)
        {
            ((SatoriObject*)dst)->SetMarked();
        }

        relocationTarget->SetIndicesForObject((SatoriObject*)dst, dst + size);

        dst += size;
        objectsRelocated++;
        o = (SatoriObject*)(o->Start() + size);
    } while (o->Start() < objLimit);

    size_t used = dst - dstOrig;
    // we have new marks, but have not swept at this point, so could use less.
    _ASSERTE(used <= maxBytesToCopy);
    SatoriRegion::NoteDeadBytes(relocationSource->Occupancy(), used, relocationSource->SweptOccupancy());

    relocationTarget->StopAllocating(dst);

    // just update the obj count, if target is not marked this will be correct
    // otherwise sweep will update anyways.
    relocationTarget->SetOccupancy(relocationTarget->Occupancy(), relocationTarget->ObjCount() + objectsRelocated);

    // the target may yet have more space and be a target for more relocations.
    AddRelocationTarget(relocationTarget);

    if (objectsRelocated > 0)
    {
        relocationSource->IsRelocated() = true;
        if (m_isIncrementalRelocation)
        {
            // Regular relocation updates all regions after relocating.
            // Incremental relocation updates only the copies and the regions that got finalizer trackers.
            if (sourceHasFinalizables)
            {
                relocationTarget->AcceptedRelocatedFinalizables() = true;
            }

            // These objects are the only thing in the target that needs its references updated.
            int index = Interlocked::Increment(&m_incrCopyRangeCount) - 1;
            _ASSERTE(index < INCR_MAX_REGIONS);
            IncrCopyRange& range = m_incrCandidates->m_copyRanges[index];
            range.m_region = relocationTarget;
            range.m_start = dstOrig;
            range.m_end = dst;
        }

        if (relocationIsPromotion)
        {
            // Targets in a higher generation are added to the plan only when all regions are promoted.
            // NB: UpdatePointersInPromotedObjects relies on that and does not remember the loader allocator edge
            //     of collectible objects - the allocator is promoted as well.
            _ASSERTE(m_promoteAllRegions);
            relocationTarget->AcceptedPromotedObjects() = true;
            m_relocatedToHigherGenRegions.Push(relocationSource);
        }
        else
        {
            m_relocatedRegions->Push(relocationSource);
        }
    }
    else
    {
        // relocationSource happened to be empty
        FreeLogicallyEmptyRegion(relocationSource, /* hasMarks */ false);
    }
}

// A gen2 relocation source that no existing span fits as a whole is spread over existing spans, the largest first,
// and only what they cannot take goes to one more target, a fresh region if need be.
// Only gen2, where no target is a promotion target, and only regular relocation, where the copies need no tracking.
// The trackers of finalizable objects must stay in the region of their objects,
// so all objects of types with finalizers go together to one existing span, and that target takes the trackers of the source.
// Thus a source takes at most one fresh region, for the rest.
// Returns false, with nothing done, when no existing span takes the objects of types with finalizers.
// The targets stay with this thread until the source is done. If there is no region for the rest of the source,
// what was copied is put back and the source stays, as when there is no target for it at all.
bool SatoriRecycler::RelocateRegionSplit(SatoriRegion* relocationSource, size_t maxBytesToCopy)
{
    _ASSERTE(m_condemnedGeneration == 2);
    _ASSERTE(!m_isIncrementalRelocation);

    const int MAX_TARGETS = 64;
    SatoriRegion* targets[MAX_TARGETS];
    int32_t targetObjects[MAX_TARGETS];
    int targetCount = 0;

    // the last of the span targets, while it has an allocation span
    SatoriRegion* target = nullptr;
    int targetIndex = -1;
    bool needToCopyMarks = false;
    // once the rest of the source has a target, the objects go there one after another
    bool inRest = false;
    size_t restDst = 0;

    auto addTarget = [&](SatoriRegion* region) -> int
    {
        _ASSERTE(targetCount < MAX_TARGETS);
        _ASSERTE(region->Generation() <= m_condemnedGeneration);
        targets[targetCount] = region;
        targetObjects[targetCount] = 0;
        return targetCount++;
    };

    // allocates the object in the largest span of the region, if that certainly fits it
    auto allocInLargestSpan = [&](SatoriRegion* region, size_t size) -> size_t
    {
        int32_t bucket = region->GetMaxFreeBucket();
        if (bucket < SatoriUtil::BucketForAlloc(size))
        {
            return 0;
        }

        size_t allocStart = region->StartAllocating((size_t)1 << (bucket + Satori::MIN_FREELIST_CAPACITY_BITS));
        _ASSERTE(allocStart);
        size_t dst = region->Allocate(size, /*zeroInitialize*/ false);
        if (!dst)
        {
            // could not commit
            region->StopAllocating();
        }

        return dst;
    };

    // finds an existing span for an object that the current span cannot take
    auto allocInNextSpan = [&](size_t size) -> size_t
    {
        if (target)
        {
            target->StopAllocating();
            size_t dst = allocInLargestSpan(target, size);
            if (dst)
            {
                return dst;
            }

            target = nullptr;
        }

        int32_t minBucket = SatoriUtil::BucketForAlloc(size);
        // keep a slot for the rest of the source
        while (targetCount < MAX_TARGETS - 1)
        {
            SatoriRegion* region = nullptr;
            for (int32_t bucket = Satori::FREELIST_COUNT - 1; bucket >= minBucket && !region; bucket--)
            {
                region = m_relocationTargets[bucket]->TryPop();
            }

            if (!region)
            {
                break;
            }

            int index = addTarget(region);
            size_t dst = allocInLargestSpan(region, size);
            if (dst)
            {
                target = region;
                targetIndex = index;
                needToCopyMarks = !region->DoNotSweep();
                _ASSERTE(region->HasMarksSet() == needToCopyMarks);
                return dst;
            }
        }

        return (size_t)0;
    };

    size_t objLimit = relocationSource->Start() + Satori::REGION_SIZE_GRANULARITY;

    // The objects of types with finalizers go to their own target, which then takes the trackers of the source.
    // We get it first, so that without it the source can just stay.
    // NB: when no such object is alive, the finalization scan has left no trackers in the source.
    bool withFinalizables = relocationSource->HasFinalizables();
    SatoriRegion* finTarget = nullptr;
    int finIndex = -1;
    bool finNeedsMarks = false;
    size_t finBytes = 0;
    size_t finCopied = 0;
    size_t finDst = 0;
    if (withFinalizables)
    {
        if (relocationSource->IsPreSwept())
        {
            // presweep has walked the live objects already
            finBytes = relocationSource->PreSweptFinalizableBytes();
        }
        else
        {
            SatoriObject* f = relocationSource->FirstObject();
            SatoriRegion::SweepPrefetcher finPrefetcher;
            relocationSource->SweepPrefetchStart(finPrefetcher, f);
            do
            {
                f = relocationSource->SkipUnmarked(f);
                if (f->Start() >= objLimit)
                {
                    break;
                }

                relocationSource->SweepPrefetchAdvance(finPrefetcher, f);
                size_t size = f->Size();
                if (f->RawGetMethodTable()->HasFinalizer())
                {
                    finBytes += size;
                }

                f = (SatoriObject*)(f->Start() + size);
            } while (f->Start() < objLimit);
        }

        if (finBytes > 0)
        {
            finTarget = TryGetRelocationTarget(finBytes, /*existingRegionOnly*/ true);
            if (finTarget)
            {
                finDst = finTarget->Allocate(finBytes, /*zeroInitialize*/ false);
                if (!finDst)
                {
                    finTarget->StopAllocating();
                    AddRelocationTarget(finTarget);
                    finTarget = nullptr;
                }
            }

            if (!finTarget)
            {
                return false;
            }

            finIndex = addTarget(finTarget);
            finNeedsMarks = !finTarget->DoNotSweep();
            _ASSERTE(finTarget->HasMarksSet() == finNeedsMarks);
        }
    }

    int32_t objectsRelocated = 0;
    size_t copied = 0;
    bool failed = false;
    SatoriObject* o = relocationSource->FirstObject();
    SatoriRegion::SweepPrefetcher prefetcher;
    relocationSource->SweepPrefetchStart(prefetcher, o);
    do
    {
        o = relocationSource->SkipUnmarked(o);
        if (o->Start() >= objLimit)
        {
            _ASSERTE(o->Start() == objLimit);
            break;
        }

        // marking is done and we have the region to ourselves
        _ASSERTE(o->IsMarked());
        _ASSERTE(!o->IsFree());
        _ASSERTE(!o->IsUnmovable());
        relocationSource->SweepPrefetchAdvance(prefetcher, o);

        size_t size = o->Size();
        size_t dst;
        SatoriRegion* dstRegion;
        int dstIndex;
        bool dstNeedsMarks;
        if (finTarget && o->RawGetMethodTable()->HasFinalizer())
        {
            dst = finDst;
            finDst += size;
            finCopied += size;
            _ASSERTE(finCopied <= finBytes);
            dstRegion = finTarget;
            dstIndex = finIndex;
            dstNeedsMarks = finNeedsMarks;
        }
        else
        {
            if (inRest)
            {
                dst = restDst;
                restDst += size;
            }
            else
            {
                dst = target ? target->Allocate(size, /*zeroInitialize*/ false) : 0;
                if (!dst)
                {
                    dst = allocInNextSpan(size);
                }

                if (!dst)
                {
                    // The existing spans ran out. The rest goes to one target that fits all of it, a fresh region if need be.
                    // The finalizable objects that are left have their target already.
                    _ASSERTE(!target);
                    _ASSERTE(copied + (finBytes - finCopied) + size <= maxBytesToCopy);
                    size_t restSize = maxBytesToCopy - copied - (finBytes - finCopied);
                    SatoriRegion* restTarget = TryGetRelocationTarget(restSize, /*existingRegionOnly*/ false);
                    if (restTarget)
                    {
                        dst = restTarget->Allocate(restSize, /*zeroInitialize*/ false);
                        if (!dst)
                        {
                            restTarget->StopAllocating();
                            AddRelocationTarget(restTarget);
                        }
                    }

                    if (!dst)
                    {
                        failed = true;
                        break;
                    }

                    targetIndex = addTarget(restTarget);
                    target = restTarget;
                    needToCopyMarks = !restTarget->DoNotSweep();
                    _ASSERTE(restTarget->HasMarksSet() == needToCopyMarks);
                    inRest = true;
                    restDst = dst + size;
                }
            }

            dstRegion = target;
            dstIndex = targetIndex;
            dstNeedsMarks = needToCopyMarks;
        }

        memcpy((void*)(dst - sizeof(size_t)), (void*)(o->Start() - sizeof(size_t)), size);
        // record the new location of the object by storing it in the syncblock space.
        *((size_t*)o - 1) = dst;
        if (dstNeedsMarks)
        {
            ((SatoriObject*)dst)->SetMarked();
        }

        dstRegion->SetIndicesForObject((SatoriObject*)dst, dst + size);
        targetObjects[dstIndex]++;
        copied += size;
        objectsRelocated++;
        o = (SatoriObject*)(o->Start() + size);
    } while (o->Start() < objLimit);

    // we have new marks, but have not swept at this point, so could use less.
    _ASSERTE(copied <= maxBytesToCopy);
    if (target)
    {
        _ASSERTE(!failed);
        inRest ? target->StopAllocating(restDst) : target->StopAllocating();
    }

    if (finTarget)
    {
        _ASSERTE(failed || finCopied == finBytes);
        finTarget->StopAllocating(finDst);
        if (!failed)
        {
            // all the tracked objects are in this target now
            finTarget->TakeFinalizerInfoFrom(relocationSource);
        }
    }

    if (failed)
    {
        // Put back the headers that the forwarding addresses took. The copies become garbage that sweeping reclaims,
        // except in the regions that are not swept. There they stay until the next gen2, like any unreachable object.
        SatoriObject* u = relocationSource->FirstObject();
        for (int32_t i = 0; i < objectsRelocated; i++)
        {
            u = relocationSource->SkipUnmarked(u);
            SatoriObject* copy = (SatoriObject*)*((size_t*)u - 1);
            *((size_t*)u - 1) = *((size_t*)copy - 1);
            size_t size = u->Size();
            // in gen2 the targets that are swept are the marked ones (see the asserts above)
            SatoriRegion* copyRegion = copy->ContainingRegion();
            if (!copyRegion->DoNotSweep())
            {
                copy->ClearMarked();
                // A preswept target is not swept again and its references are updated only in the marked objects,
                // thus the copy must not stay there as an object.
                if (copyRegion->IsPreSwept())
                {
                    SatoriObject::FormatAsFree(copy->Start(), size);
                }
            }

            u = (SatoriObject*)(u->Start() + size);
        }
    }

    for (int i = 0; i < targetCount; i++)
    {
        SatoriRegion* t = targets[i];
        // just update the obj count, if target is not marked this will be correct
        // otherwise sweep will update anyways.
        t->SetOccupancy(t->Occupancy(), t->ObjCount() + targetObjects[i]);
        AddRelocationTarget(t);
    }

    if (failed)
    {
        // we could not get a region. we must be low on available memory.
        // we can still try using the source region as a target for other relocations.
        AddRelocationTarget(relocationSource);
    }
    else if (objectsRelocated > 0)
    {
        SatoriRegion::NoteDeadBytes(relocationSource->Occupancy(), copied, relocationSource->SweptOccupancy());
        relocationSource->IsRelocated() = true;
        m_relocatedRegions->Push(relocationSource);
    }
    else
    {
        // relocationSource happened to be empty
        SatoriRegion::NoteDeadBytes(relocationSource->Occupancy(), 0, relocationSource->SweptOccupancy());
        FreeLogicallyEmptyRegion(relocationSource, /* hasMarks */ false);
    }

    return true;
}

NOINLINE
void SatoriRecycler::Update()
{
    // if we ended up not moving anything, this is no longer a relocating GC.
    m_isRelocating = m_relocatedRegions->Count() > 0 ||
        m_relocatedToHigherGenRegions.Count() > 0;

    m_CurrentGcInfo->m_compaction = m_isRelocating;

    if (m_isIncrementalRelocation && !m_isRelocating)
    {
        // Nothing was actually relocated, thus there is nothing to update.
        m_isIncrementalRelocation = false;
        FreeRecordedRefs();
    }

    int64_t updateRootsStartTicks = m_isIncrementalRelocation ? minipal_hires_ticks() : 0;
    if (m_isRelocating)
    {
        IncrementRootScanTicket();
        SatoriHandlePartitioner::StartNextScan();
        if (m_condemnedGeneration != 2)
        {
            IncrementCardScanTicket();
        }
    }

    m_incrRootsStartTicks = (size_t)updateRootsStartTicks;
    m_incrRootsDoneTicks = (size_t)updateRootsStartTicks;
    RunWithHelp(&SatoriRecycler::UpdateRootsWorker);
    if (m_isIncrementalRelocation)
    {
        m_incrMeasuredTicks += minipal_hires_ticks() - updateRootsStartTicks;

#if _DEBUG
        VerifyIncrementalRelocation();
#endif
    }

    // the promoted-region drain above is lock-free
    m_relocatedToHigherGenRegions.ResetAfterUnsafeDrain();

    // regions must me updated 
    // after updating through cards since region update may change generations

    _ASSERTE(m_ephemeralRegions->IsEmpty());
    _ASSERTE(m_ephemeralFinalizationTrackingRegions->IsEmpty());

    // The following must be reset in Plan, just want to be sure
    // it did not change since then.
    // We will be rebuilding these counters, possibly in deferred sweep.
    _ASSERTE(m_occupancyAcc[0] == 0);
    _ASSERTE(m_occupancyAcc[1] == 0);
    _ASSERTE(m_estimatedEphemeralReclaim == 0);
    _ASSERTE(m_gen1AddedSinceLastCollection == 0);

    _ASSERTE(m_promoteAllRegions || m_condemnedGeneration != 2);
    if (m_promoteAllRegions)
    {
        _ASSERTE(m_tenuredRegions->IsEmpty());
        _ASSERTE(m_tenuredFinalizationTrackingRegions->IsEmpty());
        _ASSERTE(m_gen2AddedSinceLastCollection == 0);
        _ASSERTE(m_occupancyAcc[2] == 0);
        _ASSERTE(m_demotedOccupancyAcc == 0);
        _ASSERTE(m_estimatedTenuredReclaim == 0);
    }

    // enable accumulating and reporting
    m_occupancyReportingEnabled = true;

    RunWithHelp(&SatoriRecycler::UpdateRegionsWorker);

    // the drain above leaves tails stale, the queues are reusable only after this
    for (int i = 0; i < Satori::FREELIST_COUNT; i++)
    {
        m_relocationTargets[i]->ResetAfterUnsafeDrain();
    }

    m_stayingRegions->ResetAfterUnsafeDrain();

    // promoting handles must be after handles are updated (since update needs to know unpromoted generations).
    // relocated regions can be freed after live regions are updated (since update gets new locations from relocated regions).
    // we will combine these two passes here after both prerequisites are complete.
    int64_t freeStartTicks = m_isIncrementalRelocation ? minipal_hires_ticks() : 0;
    PromoteHandlesAndFreeRelocatedRegions();
    if (m_isIncrementalRelocation)
    {
        m_incrMeasuredTicks += minipal_hires_ticks() - freeStartTicks;
        CalibrateIncrementalRelocation();
    }

    if (m_promoteAllRegions)
    {
        // the following must be after cards are reset
        m_heap->ForEachPage(
            [](SatoriPage* page)
            {
                page->CardState() = Satori::CardState::BLANK;
                page->ScanTicket() = 0;
            }
        );
    }

}

void SatoriRecycler::UpdateRootsWorker()
{
    if (m_isRelocating)
    {
        ScanContext sc;
        sc.promotion = FALSE;
        MarkContext c = MarkContext(this);
        sc._unused1 = &c;

        bool askedForHelp = false;
        bool updatedRoots = false;
        SatoriHandlePartitioner::ForEachUnscannedPartition(
            [&](int p)
            {
                // there is work for us, so maybe there is more
                MaybeAskForHelpOnce(askedForHelp);

                updatedRoots = true;
                sc.thread_number = p;
                GCScan::GcScanHandles(UpdateFn</*isConservative*/ false>, m_condemnedGeneration, 2, &sc);
            }
        );

        if (SatoriUtil::IsConservativeMode())
        {
            ConservativeScanScope scan(this);
            //generations are meaningless here, so we pass -1
            GCToEEInterface::GcScanRoots(UpdateFn<true>, -1, -1, &sc);
        }
        else
        {
            GCToEEInterface::GcScanRoots(UpdateFn<false>, -1, -1, &sc);
        }

        // the scan sets the thread that it crawls, if any.
        updatedRoots |= sc.thread_under_crawl != nullptr;

        SatoriFinalizationQueue* fQueue = m_heap->FinalizationQueue();
        if (fQueue->TryUpdateScanTicket(this->GetRootScanTicket()))
        {
            updatedRoots = true;
            if (fQueue->HasItems())
            {
                fQueue->ForEachObjectRef(
                    [&](SatoriObject** ppObject)
                    {
                        SatoriObject* o = *ppObject;
                        SatoriObject* newLocation;
                        if (o->IsRelocatedTo</*notExternal*/true>(&newLocation))
                        {
                            *ppObject = newLocation;
                        }
                    }
                );
            }
        }

        if (m_isIncrementalRelocation && updatedRoots)
        {
            // Updating roots is the fixed part of the pause. Note when it is done, for calibration.
            size_t now = (size_t)minipal_hires_ticks();
            size_t done;
            while (now > (done = m_incrRootsDoneTicks) &&
                Interlocked::CompareExchange(&m_incrRootsDoneTicks, now, done) != done)
            {
            }
        }

        _ASSERTE(c.m_WorkChunk == nullptr);

        UpdatePointersInPromotedObjects();

        if (m_condemnedGeneration != 2)
        {
            UpdatePointersThroughCards();
        }

        if (m_isIncrementalRelocation)
        {
            UpdateRecordedRefsWorker();
        }
   }
}

void SatoriRecycler::UpdateRegionsWorker()
{
    // nearly every region here ends up in the deferred sweep queue, so stage the pushes
    // off to the side and splice them in once rather than taking its lock per region.
    SatoriShardedRegionQueue::Batch deferredFirst(m_deferredSweepRegions, /* prepend */ true);
    SatoriShardedRegionQueue::Batch deferredRest(m_deferredSweepRegions);

    // update and return target regions
    for (int i = 0; i < Satori::FREELIST_COUNT; i++)
    {
        UpdateRegions(m_relocationTargets[i], &deferredFirst, &deferredRest);
    }

    // update and return staying regions
    UpdateRegions(m_stayingRegions, &deferredFirst, &deferredRest);

    // reuse candidates are swept first, so they go in at the head
    m_deferredSweepRegions->Append(&deferredRest);
    m_deferredSweepRegions->Prepend(&deferredFirst);

    // if we saw large objects we may have ranges to update
    if (!m_workList->IsEmpty())
    {
        UpdatePointersInObjectRanges();
    }
}

void SatoriRecycler::UpdatePointersInObjectRanges()
{
    SatoriWorkChunk* srcChunk = m_workList->TryPop();
    if (srcChunk)
    {
        MaybeAskForHelp();
        SatoriRelocatedRefQueue<16> updateQueue;
        do
        {
            _ASSERTE(srcChunk->IsRange());
            SatoriObject* o;
            size_t start, end;
            srcChunk = TakeObjectRange(srcChunk, o, start, end, Satori::MARK_RANGE_THRESHOLD);
            if (srcChunk)
            {
                m_heap->Allocator()->ReturnWorkChunk(srcChunk);
            }

            // update children in the range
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
                o->Size(),
                start,
                end,
                /* includeCollectibleAllocator */ false);
        } while ((srcChunk = m_workList->TryPop()));

        updateQueue.Flush();
    }
}

void SatoriRecycler::UpdatePointersInPromotedObjects()
{
    SatoriRegion* curRegion;
    while ((curRegion = m_relocatedToHigherGenRegions.TryPopDrainOnly()))
    {
        m_promoteAllRegions ?
            curRegion->UpdatePointersInPromotedObjects<true>():
            curRegion->UpdatePointersInPromotedObjects<false>();

        m_relocatedRegions->Push(curRegion);
    }
}

void SatoriRecycler::UpdateRegions(SatoriShardedRegionQueue* queue, SatoriShardedRegionQueue::Batch* deferredFirst, SatoriShardedRegionQueue::Batch* deferredRest)
{
    // These queues are filled in Plan and Relocate and only drained here, so the pop needs
    // no lock. ResetAfterUnsafeDrain below puts them back into a usable state.
    SatoriRegion* curRegion = queue->TryPopDrainOnly();
    if (curRegion)
    {
        MaybeAskForHelp();
        do
        {
            if (!m_promoteAllRegions && curRegion->IsPromotionCandidate())
            {
                RecordDemotedOccupancy(-(ptrdiff_t)curRegion->DemotedOccupancy());
                curRegion->IndividuallyPromote();
            }

            bool updatedPreSwept = false;
            if (curRegion->IsPreSwept())
            {
                _ASSERTE (curRegion->Generation() <= m_condemnedGeneration);
                if (m_isRelocating && !m_isIncrementalRelocation)
                {
                    // While the marks are still there, update only the marked objects.
                    // The rest of the region is free and has no references.
                    curRegion->UpdatePointersPreSwept();
                    updatedPreSwept = true;
                }

                curRegion->FinishSweepForPreSwept();
            }

            if (curRegion->Generation() > m_condemnedGeneration &&
                !curRegion->IndividuallyPromoted())
            {
                // this can only happen when promoting in gen1
                _ASSERTE(m_promoteAllRegions);
                curRegion->DoNotSweep() = true;
                if (curRegion->AcceptedPromotedObjects())
                {
                    curRegion->UpdateFinalizableTrackers();
                    curRegion->AcceptedPromotedObjects() = false;
                }
            }
            else if (m_isRelocating)
            {
                if (m_isIncrementalRelocation)
                {
                    // Incremental relocation has already updated everything that needed updating,
                    // except for the trackers of relocated finalizable objects that were moved to this region.
                    // The regions are swept later, as if we did not relocate.
                    if (curRegion->AcceptedRelocatedFinalizables())
                    {
                        curRegion->UpdateFinalizableTrackers();
                        curRegion->AcceptedRelocatedFinalizables() = false;
                    }
                }
                else
                {
                    // this can happen when relocation adds a region.
                    if (curRegion->DoNotSweep())
                    {
                        if (!updatedPreSwept)
                        {
                            curRegion->UpdatePointers();
                        }
                    }
                    else
                    {
                        if (!curRegion->Sweep</*updatePointers*/ true>())
                        {
                            FreeLogicallyEmptyRegion(curRegion, /* hasMarks */ false);
                            continue;
                        }
                    }

                    curRegion->UpdateFinalizableTrackers();
                }
            }

            // recycler owns nursery regions only temporarily, we should not keep them.
            if (curRegion->IsAttachedToAllocatingOwner())
            {
                // when promoting, all nursery regions should be detached
                _ASSERTE(!m_promoteAllRegions);
                if (!m_isRelocating)
                {
                    curRegion->Sweep</*updatePointers*/ false>();
                }

                if (curRegion->Occupancy() == 0)
                {
                    FreeLogicallyEmptyRegion(curRegion, /* hasMarks */ false);
                }
                else
                {
                    RecordOccupancy(curRegion->Generation(), curRegion->Occupancy());
                    curRegion->DoNotSweep() = false;
                }

                continue;
            }

            if (m_promoteAllRegions)
            {
                if (curRegion->Generation() == 2)
                {
                    curRegion->RearmCardsForStillTenured();
                }
                else
                {
                    curRegion->SetGeneration(2);
                    curRegion->RearmCardsForTenured();
                }
            }

            // make sure the region is swept and returned now, or later.
            // Forced blocking and compaction requests leave the heap swept even if nothing could be relocated.
            if (!SatoriUtil::IsConcurrentEnabled() || m_forceCompact || m_forceBlocking)
            {
                SweepAndReturnRegion(curRegion);
                continue;
            }

            // this happens when relocation allocates a region or promotes.         
            if (curRegion->DoNotSweep() && curRegion->Occupancy() > 0)
            {
                // no point to defer these, we will not do anything more with them
                KeepRegion(curRegion);
                continue;
            }

            // these we can sweep/return later
            if (curRegion->IsReuseCandidate())
            {
                deferredFirst->Push(curRegion);
            }
            else
            {
                deferredRest->Enqueue(curRegion);
            }
        } while ((curRegion = queue->TryPopDrainOnly()));
    }
}

// Decides if a swept region should be parked for reuse rather than returned to the
// ephemeral queues. Reusables stay usable until a blocking GC starts and drains them,
// so parking more than the mutator can consume before then only adds to that drain.
bool SatoriRecycler::ShouldReuse(SatoriRegion* curRegion)
{
    size_t freeSpace = curRegion->FreeSpaceInTopNBuckets(Satori::FREELIST_COUNT);

    // no limit to spend when memory is low (see Plan)
    if (VolatileLoadWithoutBarrier(&m_reusableLimit) == INT64_MAX)
    {
        // the allocations may take the free space that is committed without collecting. (see AdjustHeuristics)
        size_t uncommitted = curRegion->End() - curRegion->CommittedEnd();
        if (freeSpace > uncommitted)
        {
            Interlocked::ExchangeAdd64(&m_gen1Budget, freeSpace - uncommitted);
        }

        return true;
    }

    return Interlocked::ExchangeAdd64(&m_reusableLimit, -(int64_t)freeSpace) > 0;
}

void SatoriRecycler::KeepRegion(SatoriRegion* curRegion)
{
    _ASSERTE(curRegion->Occupancy() > 0);
    _ASSERTE(curRegion->Generation() > 0);

    curRegion->DoNotSweep() = false;
    curRegion->ReusableFor() = SatoriRegion::ReuseLevel::None;
    if (curRegion->IsReuseCandidate())
    {
        _ASSERTE(curRegion->Size() == Satori::REGION_SIZE_GRANULARITY);
        if ((curRegion->Generation() == 2) && curRegion->TryDemote(m_nextGcIsFullGc))
        {
            RecordDemotedOccupancy(curRegion->DemotedOccupancy());
        }

        if (curRegion->Generation() == 1 && ShouldReuse(curRegion))
        {
#if _DEBUG
            // just split 50%/50% for testing purposes.
            curRegion->ReusableFor() = curRegion->ObjCount() % 2 == 0 ?
                SatoriRegion::ReuseLevel::Gen0 :
                SatoriRegion::ReuseLevel::Gen1;

#else
            // TUNING: heuristic for gen0
            //         the cost here is inability to trace concurrently, until concurrent marking
            //         takes the region and switches it to gen1 (see TryTakeGen0CandidateForMarking).
            curRegion->ReusableFor() = curRegion->Occupancy() < (Satori::MAX_ESCAPE_SIZE / 4)?
                                            SatoriRegion::ReuseLevel::Gen0 :
                                            SatoriRegion::ReuseLevel::Gen1;
#endif
            // Demoted regions can be gen0 candidates too. When a region starts escape tracking,
            // all its objects, including the demoted ones, are escaped, so thread-local GC keeps
            // them alive and in place.
            // We can't mark in gen0 candidates concurrently, but demoted objects must be marked as roots,
            // so when concurrent marking starts, it switches demoted gen0 candidates to gen1.
            // See MarkDemotedInReusable.
            // NB: sweeping completes before concurrent marking starts, so no new candidates appear after that.
            if (!SatoriUtil::IsGen0Enabled())
            {
                curRegion->ReusableFor() = SatoriRegion::ReuseLevel::Gen1;
            }
        }
    }

    //
    // finally return the region back into recycler queues
    //

    RecordOccupancy(curRegion->Generation(), curRegion->Occupancy());
    if (curRegion->Generation() >= 2)
    {
        PushToTenuredQueues(curRegion);
    }
    else
    {
        if (curRegion->IsReusable())
        {
            _ASSERTE(curRegion->Size() <= Satori::REGION_SIZE_GRANULARITY);
            if (curRegion->HasFreeSpaceInTopBucket())
            {
                m_reusableRegions->Enqueue(curRegion);
            }
            else
            {
                m_reusableRegions->Push(curRegion);
            }
        }
        else
        {
            if (m_incrGen1Summary != nullptr)
            {
                IncrSummarizeGen1Region(curRegion);
            }

            PushToEphemeralQueues(curRegion);
        }
    }
}

void SatoriRecycler::DrainDeferredSweepQueue()
{
    SatoriRegion* curDeferredRegion = m_deferredSweepRegions->TryPopDrainOnly();
    if (curDeferredRegion)
    {
        MaybeAskForHelp();
        do
        {
            SweepAndReturnRegion(curDeferredRegion);
            Interlocked::Decrement(&m_deferredSweepCount);
        } while ((curDeferredRegion = m_deferredSweepRegions->TryPopDrainOnly()));
    }

    // the handles that the last GC left must be gone before this one scans handles
    SatoriWorkChunk* handles = m_deferredHandleFrees.TryPop();
    if (handles)
    {
        MaybeAskForHelp();
        do
        {
            FreeDeferredHandles(handles);
        } while ((handles = m_deferredHandleFrees.TryPop()));
    }

    if (SatoriUtil::IsConservativeMode())
    {
        m_trimmer.WaitForStop();
    }
}

// EE is stopped and sweeping is done, so nothing adds to the reusable queue here
// and these are just regular gen1 regions now.
// With claimShards, GC threads run this at once and each drains the shards that it claims. Otherwise this drains them all.
// (see the call site)
// NOTE: the routing below is a batched PushToEphemeralQueues.
//       Changes here likely need to be mirrored there.
void SatoriRecycler::DrainReusableQueue(bool claimShards)
{
    _ASSERTE(IsBlockingPhase());

    // sort into local batches and counters and publish each destination in one splice,
    // rather than taking a queue lock per region.
    SatoriShardedRegionQueue::Batch demotedLocal(m_ephemeralWithUnmarkedDemoted);
    SatoriShardedRegionQueue::Batch finalizationTrackingLocal(m_ephemeralFinalizationTrackingRegions);
    SatoriShardedRegionQueue::Batch ephemeralLocal(m_ephemeralRegions);
    size_t estimatedReclaim = 0;
    size_t promotionEstimate = 0;
    size_t reusableCommitted = 0;
    bool isMemoryLow = m_isMemoryLow;

    auto route = [&](SatoriRegion* curReusableRegion)
    {
        if (isMemoryLow)
        {
            // what was parked and not used, and is committed (see AdjustHeuristics)
            size_t freeSpace = curReusableRegion->FreeSpaceInTopNBuckets(Satori::FREELIST_COUNT);
            size_t uncommitted = curReusableRegion->End() - curReusableRegion->CommittedEnd();
            reusableCommitted += freeSpace > uncommitted ? freeSpace - uncommitted : 0;
        }

        curReusableRegion->ReusableFor() = SatoriRegion::ReuseLevel::None;
        if (curReusableRegion->HasUnmarkedDemotedObjects())
        {
            demotedLocal.Push(curReusableRegion);
        }
        else
        {
            // no need to assume - we are in the GC and know its generation
            estimatedReclaim += curReusableRegion->ReclaimSizeIfRelocated(m_condemnedGeneration == 2);

            if (curReusableRegion->IsPromotionCandidate())
            {
                promotionEstimate++;
            }

            if (curReusableRegion->HasFinalizables())
            {
                finalizationTrackingLocal.Push(curReusableRegion);
            }
            else
            {
                ephemeralLocal.Push(curReusableRegion);
            }
        }
    };

    if (claimShards)
    {
        bool askedForHelp = false;
        size_t shardCount = m_reusableRegions->ShardCount();
        size_t index;
        while ((index = (size_t)(Interlocked::Increment(&m_reusableDrainShard) - 1)) < shardCount)
        {
            // the shards after this one are left for helpers
            if (index + 1 < shardCount)
            {
                MaybeAskForHelpOnce(askedForHelp);
            }

            m_reusableRegions->DrainShardUnsafe(index, route);
        }
    }
    else
    {
        m_reusableRegions->DrainUnsafeInterleaved(route);
    }

    m_ephemeralWithUnmarkedDemoted->Append(&demotedLocal);
    m_ephemeralFinalizationTrackingRegions->Append(&finalizationTrackingLocal);
    m_ephemeralRegions->Append(&ephemeralLocal);

    if (estimatedReclaim > 0)
    {
        Interlocked::ExchangeAdd64(&m_estimatedEphemeralReclaim, estimatedReclaim);
    }

    if (promotionEstimate > 0)
    {
        Interlocked::ExchangeAdd64(&m_promotionEstimate, promotionEstimate);
    }

    if (reusableCommitted > 0)
    {
        Interlocked::ExchangeAdd64(&m_reusableCommittedBytes, reusableCommitted);
    }
}

void SatoriRecycler::DrainReusableQueueWorker()
{
    DrainReusableQueue(/* claimShards */ true);
}

bool SatoriRecycler::DrainDeferredSweepQueueConcurrent(int64_t deadline)
{
    bool isWorkerGCThread = IsWorkerThread();

    if (isWorkerGCThread)
    {
        SatoriFinalizationQueue* q = m_heap->FinalizationQueue();
        if (q->OverflowedGen() != 0)
        {
            MaybeAskForHelp();
            q->TryResizeIfOverflowing();
        }
    }

    // Sweeping and returning could be contentious.
    // If there are workers and we are in a low latency mode, do not participate.
    if (isWorkerGCThread || ActiveWorkers() <= 0 || !IsLowLatencyMode())
    {
        // ignore deadline on worker threads, we can't do anything else anyways.
        bool hasDeadline = !isWorkerGCThread && deadline;
        bool pastDeadline = false;

        SatoriRegion* curRegion = m_deferredSweepRegions->TryPop();
        if (curRegion)
        {
            MaybeAskForHelp();
            do
            {
                SweepAndReturnRegion(curRegion);
                Interlocked::Decrement(&m_deferredSweepCount);

                if (hasDeadline && (SatoriUtil::GetTimeStamp() - deadline > 0))
                {
                    pastDeadline = true;
                    break;
                }
            } while ((curRegion = m_deferredSweepRegions->TryPop()));
        }

        // the handles that the last GC left, see DeferHandleDestroy
        SatoriWorkChunk* handles;
        if (!pastDeadline && (handles = m_deferredHandleFrees.TryPop()))
        {
            MaybeAskForHelp();
            do
            {
                FreeDeferredHandles(handles);
                if (hasDeadline && (SatoriUtil::GetTimeStamp() - deadline > 0))
                {
                    break;
                }
            } while ((handles = m_deferredHandleFrees.TryPop()));
        }
    }

    // no work that we can claim, but we must wait for sweeping and freeing of handles to finish and
    // in conservative mode we can't start marking while trimming may change regions,
    // let other threads do their things.
    // The count is read with an acquire, as the state of the trimmer is (see SatoriTrimmer::IsActive): the sweep frees regions into
    // the free granules, and a thread that sees it done may go on to scan stacks, which in the conservative mode looks up the region map.
    // The thread must see every free that the sweep did, so that it cannot find a region that is gone. (see SatoriAllocator::FreeToBitmap)
    int cycles = 0;
    while (VolatileLoad(&m_deferredSweepCount) || VolatileLoad(&m_deferredHandleFreeCount) ||
        (SatoriUtil::IsConservativeMode() && m_trimmer.IsActive()))
    {
        // user threads should not wait, just say we have more work
        if (!isWorkerGCThread)
        {
            return true;
        }

        YieldProcessor();
        if ((++cycles & 127) == 0)
        {
            GCToOSInterface::YieldThread(0);
        }
    }

    _ASSERTE(m_deferredSweepCount == 0 && m_deferredHandleFreeCount == 0 &&
        (!SatoriUtil::IsConservativeMode() || !m_trimmer.IsActive()));

    return false;
}

void SatoriRecycler::DrainDeferredSweepQueueWorkerFn()
{
    _ASSERTE(IsWorkerThread());

    SatoriRegion* curRegion = m_deferredSweepRegions->TryPop();
    if (curRegion)
    {
        MaybeAskForHelp();
        do
        {
            SweepAndReturnRegion(curRegion);
            Interlocked::Decrement(&m_deferredSweepCount);
        } while (m_activeWorkerFn && (curRegion = m_deferredSweepRegions->TryPop()));
    }

    SatoriWorkChunk* handles;
    if (m_activeWorkerFn && (handles = m_deferredHandleFrees.TryPop()))
    {
        MaybeAskForHelp();
        do
        {
            FreeDeferredHandles(handles);
        } while (m_activeWorkerFn && (handles = m_deferredHandleFrees.TryPop()));
    }
}

void SatoriRecycler::SweepAndReturnRegion(SatoriRegion* curRegion)
{
    if (!curRegion->DoNotSweep())
    {
        curRegion->Sweep</*updatePointers*/ false>();
    }

    if (curRegion->Occupancy() == 0)
    {
        FreeLogicallyEmptyRegion(curRegion, /* hasMarks */ false);
    }
    else
    {
        KeepRegion(curRegion);
    }
}

void SatoriRecycler::RecordOccupancy(int generation, size_t occupancy)
{
    _ASSERTE(m_occupancyReportingEnabled);
    Interlocked::ExchangeAdd64(&m_occupancyAcc[generation], occupancy);
}

void SatoriRecycler::RecordDemotedOccupancy(ptrdiff_t demotedOccupancy)
{
    _ASSERTE(m_occupancyReportingEnabled);
    if (demotedOccupancy != 0)
    {
        Interlocked::ExchangeAdd64(&m_demotedOccupancyAcc, (size_t)demotedOccupancy);
    }
}

size_t SatoriRecycler::GetOccupancy(int i)
{
    if (i < 0 || i > 2)
        return 0;

    return m_occupancy[i];
}

size_t SatoriRecycler::GetTotalOccupancy()
{
    return m_occupancy[0] +
           m_occupancy[1] +
           m_occupancy[2];
}

// Read by the trimmer between GCs, when the GC is not changing the numbers below, except for what sweeping parks. (it stops the trimmer when it starts)
// The numbers are estimates and read without synchronization.
size_t SatoriRecycler::GetTrimBudget(size_t heldFree, bool& underPressure)
{
    // The next cycle takes about what the gen1 budget lets it take, and first the free space that sweeping parks in reusable regions.
    // The parked space grows while the sweeping goes on, so this is read again as the trimmer goes.
    // Once the limit runs out, ShouldReuse still takes from it the regions that it does not park, so no more than the limit counts as parked.
    size_t expectedGen1 = m_expectedGen1;
    int64_t limitAtPlan = m_reusableLimitAtPlan;
    int64_t parked = min(limitAtPlan - m_reusableLimit, limitAtPlan);
    size_t budget = parked > 0 ? expectedGen1 - min(expectedGen1, (size_t)parked) : expectedGen1;

    // Until the next gen2, the cycles after the next one grow the heap with what they promote, up to the gen2 limit.
    // The memory that a gen2 frees is then taken again over the cycles before the next gen2, and is not decommitted
    // only to be committed again. When the live set shrinks, the limit shrinks with it at the next gen2.
    // (when the next GC is a gen2 because the heap will be over the limit by then, there is nothing to add here)
    size_t occupancy = GetTotalOccupancy();
    size_t expectedSize = occupancy + expectedGen1;
    if (m_totalLimit > expectedSize)
    {
        budget += m_totalLimit - expectedSize;
    }

    // The available memory is what the last GC saw. When it cannot hold the budget, what is above it is decommitted without pacing.
    // The memory for a held peak is kept only when there is memory for it.
    size_t available = m_availableMemory;
    underPressure = available < budget;
    budget = max(budget, min(heldFree, available));

    return min(budget, available);
}

// What the heap has in use (committed and not free) is the most right before a GC frees anything, or, when the GC relocates,
// after it has taken the targets and before it frees the sources. That is what the heap needed, with the free space in its regions
// and the garbage that it allocated, whatever the fragmentation and the floating garbage were. (see SatoriTrimmer::Loop)
// The trimmer may be taking the peak at the same time, or, in the precise mode, be decommitting.
void SatoriRecycler::NoteInUse()
{
    size_t inUse = m_heap->InUseBytes();
    size_t peak = VolatileLoadWithoutBarrier(&m_inUsePeak);
    while (inUse > peak)
    {
        size_t seen = Interlocked::CompareExchange(&m_inUsePeak, inUse, peak);
        if (seen == peak)
        {
            break;
        }

        peak = seen;
    }
}

size_t SatoriRecycler::TakeInUsePeak()
{
    size_t peak = VolatileLoadWithoutBarrier(&m_inUsePeak);
    while (true)
    {
        size_t seen = Interlocked::CompareExchange(&m_inUsePeak, (size_t)0, peak);
        if (seen == peak)
        {
            return peak;
        }

        peak = seen;
    }
}

size_t SatoriRecycler::GetGcStartMillis(int generation)
{
    return m_gcStartMillis[generation];
}

size_t SatoriRecycler::GetGcDurationMillis(int generation)
{
    return m_gcDurationUsecs[generation] / 1000;
}

size_t SatoriRecycler::GetGcAccumulatingDurationMillis(int generation)
{
    return m_gcAccmulatingDurationUsecs[generation];
}

void SatoriRecycler::UpdateGcCounters(int64_t blockingStart)
{
    // Compute Time in GC
    int64_t osNow = minipal_hires_ticks();

    int64_t totalTimeInCurrentGc = osNow - blockingStart;
    int64_t timeSinceLastGcEnded = osNow - m_totalTimeAtLastGcEnd;

    // should always hold unless we switch to a nonmonotonic timer.
    _ASSERTE(timeSinceLastGcEnded >= totalTimeInCurrentGc);

    m_percentTimeInGcSinceLastGc = timeSinceLastGcEnded != 0 ? (int)(totalTimeInCurrentGc * 100 / timeSinceLastGcEnded) : 0;
    m_totalTimeAtLastGcEnd = osNow;
}
