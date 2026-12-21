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
// SatoriNoGC.cpp
//

#include "common.h"

#include "gcenv.h"
#include "../env/gcenv.os.h"
#include "../gcenv.inl"

#include "SatoriHeap.h"
#include "SatoriPage.h"
#include "SatoriPage.inl"
#include "SatoriAllocator.h"
#include "SatoriRecycler.h"
#include "SatoriFinalizationQueue.h"
#include "SatoriObject.h"
#include "SatoriObject.inl"
#include "SatoriRegion.h"
#include "SatoriRegion.inl"

// ---- no-GC regions ----
//
// While a no-GC region is active, no collection of any kind starts: no global one, concurrent or blocking, and no thread-local one.
//  - The start closes admission to new collections, lets any collection admitted earlier finish, stops the trimmer, ensures that enough
//    ordinary granules are committed in full, and activates the region inside the quiet confirmation pause before resuming the runtime.
//  - Headroom is prepared as committed capacity, not preformatted regions: StartNoGcRegion counts the cached regions, which are all
//    committed in full, and then whole free-and-warm granules across pages, precommitting only any cold shortfall directly into warm free granules.
//    SatoriRegion instances are formatted only on demand when a mutator claims a granule. Huge objects commit their memory when they are
//    allocated, as always. Running out of warm granules does not end the region, the allocator commits memory on demand, as always.
//  - Allocations are charged to the allowances of small and large objects at the entries of the allocation slow paths.
//    (see CheckNoGcAllowance, ChargeNoGcAllowance) The region ends early when an allowance runs out, or when a collection is forced;
//    EndNoGcRegion also reconciles any concurrent overrun. Ending early only reopens admission. The usual triggers decide whether a GC follows.
//  - A refill of a small allocation context is charged in full, before its bytes are allocated. What refills may hold beyond the objects
//    that asked for them comes from the slack of the small allowance (x 1.05), so a small balance goes negative only when more was
//    allocated than requested, however many threads hold unused refills. (see TakeNoGcSmallSlack)
//
// Deliberate differences from the stock GC:
//  - In the first confirmed quiet pause, trimmer acknowledgement and cold precommit on existing pages share one soft 1 ms budget;
//    when the trimmer has acknowledged its stop and usable space meets the target, the start takes one short pause and no GC.
//    Otherwise the runtime resumes once in NOGC_ENTERING to finish trimmer acknowledgement cooperatively, snapshot the deficit,
//    and prepare that deficit once (growing pages if needed) without holding private claims across resumes, followed by a second
//    quiet pause that commits any remaining residual on existing pages with no time cap. Collection counts change only if preparation
//    had to fall back to the single full blocking GC retry. It also does not suspend the runtime to deliver a callback.
//  - The stock GC treats the start as a full blocking GC. Satori collects neither at the start, unless preparation falls back to its
//    single full blocking GC, nor because of the region after it ends.
//  - After an early end, EndNoGcRegion reports induced or allocation exceeded. The stock GC reports not in progress then. All three throw.
//  - Large and pinned objects, and small ones that the large allocator serves, are charged by their size. The bytes that are already
//    in the allocation context of a thread at the start are not charged.
//  - Huge objects commit their memory when they are allocated; the reserve covers only the objects that fit in a region.
//  - An allocation within the allowances that runs out of memory, as a huge object can, throws OutOfMemoryException and the region
//    stays: the GC before its retry does not run while a region blocks collections. (see SatoriRecycler::CollectBeforeOutOfMemory)
//    In the stock GC, a collection for an allocation ends the region, as allocation exceeded.
//  - With lohSize == totalSize small objects still get one pacing quantum (PACE_BUDGET); the stock GC uses its gen0 budget then.
//  - A callback is due when an allocation would cross its threshold, or when the region ends after allocations that crossed it
//    concurrently. The stock GC runs a callback only when an allocation finds the threshold crossed already, and abandons it otherwise.
//  - A nested start ends the region in progress, same as in the stock GC, and schedules its callback as abandoned, so that the finalizer
//    frees it. The stock GC drops the callback.
//  - An OS low-memory notification does not end a region: its headroom is committed already. The collection that it requests is dropped.
//  - If an earlier full GC overflowed the finalization queue, draining it forces a full GC to enqueue the rest and ends the region.
//    (see SatoriGC::GetNextFinalizable)

void SatoriRecycler::InitializeNoGc()
{
    m_noGcState = NOGC_NONE;
    m_noGcLock.Initialize();
    m_noGcSequence = 0;
    m_noGcEndStatus = end_no_gc_success;
    m_noGcSmallAllowance = m_noGcLargeAllowance = 0;
    m_noGcSmallWithheld = m_noGcLargeWithheld = 0;
    m_noGcSmallRemaining = m_noGcLargeRemaining = 0;
    m_noGcSmallSlack = 0;
    m_noGcCallback = nullptr;
    m_finalizerWork = nullptr;
}

#if _DEBUG
struct SatoriNoGcTestState
{
    int64_t Pause1StepBudget;
    int64_t SimulatedTrimmerAckPolls;
    int64_t Pause2CommitSpinUs;
    int64_t FailColdCommits;
    int64_t FailPageAdds;
    int64_t SignalAfterOutsidePrep;
    int64_t OutsidePrepReached;
    int64_t ResumeToPause2;
    int64_t Pause1SearchBudget;
    int64_t Pause1OsCommitBudget;
    int64_t Pause1CardlessGranulesOnly;

    int64_t QuietPrepPauses;
    int64_t ColdCommitsPause1;
    int64_t ColdCommitsOutsidePause;
    int64_t ColdCommitsPause2;
    int64_t PageAddsSucceeded;
    int64_t PageAddsFailed;
    int64_t TargetGranules;
    int64_t CachedAtFirstCount;
    int64_t UsableAtPause2Start;
    int64_t Pause2ElapsedUs;
    int64_t Pause1SearchChecks;
    int64_t Pause1CardCommitsStarted;
    int64_t Pause1PayloadCommitsStarted;
    // The Satori::PrecommitPoint at which the Pause 1 precommit stopped on its deadline, or 0.
    int64_t Pause1ExpiredAt;
    int64_t CanDecommitCards;
    // Uncapped usable counts in Pause 1 right before and after the Checked finalization queue is grown, or -1.
    int64_t UsableBeforeQueueResize;
    int64_t UsableAfterQueueResize;
};

static SatoriNoGcTestState* s_noGcTestState = nullptr;
static int s_noGcTestEnabled = -1;
static bool s_deterministicPause1Active = false;

static bool IsNoGcTestHookEnabled()
{
    if (s_noGcTestEnabled < 0)
    {
        int64_t raw = 0;
        s_noGcTestEnabled = (GCToEEInterface::GetIntConfigValue("SatoriNoGcTest", nullptr, &raw) && raw == 1) ? 1 : 0;
    }

    return s_noGcTestEnabled == 1;
}

bool Satori::IsNoGcPrecommitExpired(int64_t deadline, Satori::PrecommitPoint point)
{
    _ASSERTE(deadline != 0);
    SatoriNoGcTestState* testState = s_noGcTestState;
    bool expired;
    if (s_deterministicPause1Active && testState != nullptr)
    {
        int64_t& budget = point == Satori::PrecommitPoint::Search ? testState->Pause1SearchBudget : testState->Pause1OsCommitBudget;
        if (point == Satori::PrecommitPoint::Search)
        {
            testState->Pause1SearchChecks++;
        }

        // A budget of n lets n - 1 checks pass and expires on the n-th and every later one.
        expired = budget == 1;
        if (budget > 1)
        {
            budget--;
        }
    }
    else
    {
        expired = SatoriUtil::GetTimeStamp() - deadline >= 0;
    }

    if (testState != nullptr)
    {
        if (expired)
        {
            if (testState->Pause1ExpiredAt == 0)
            {
                testState->Pause1ExpiredAt = (int64_t)point;
            }
        }
        else if (point == Satori::PrecommitPoint::CardSliceCommit)
        {
            testState->Pause1CardCommitsStarted++;
        }
        else if (point == Satori::PrecommitPoint::PayloadCommit)
        {
            testState->Pause1PayloadCommitsStarted++;
        }
    }

    return expired;
}

// Whether the Pause 1 precommit takes only the cold granules whose card slices are decommitted.
bool Satori::WantsNoGcCardlessGranules()
{
    return s_deterministicPause1Active && s_noGcTestState != nullptr && s_noGcTestState->Pause1CardlessGranulesOnly != 0;
}
#endif

// Counts distinct ordinary granules that are already committed in full, up to `target`:
//  1. The regions in the cache, by the count of the cache. Only regions that are committed in full are cached. (see TryCacheRegion)
//  2. Only if still below `target`, whole free-and-warm granules across the pages (popcount over m_freeBitmap & m_warmBitmap).
// A cached region has its free bit clear, so the two sets are disjoint once the trimmer has acknowledged its stop.
size_t SatoriAllocator::CountUsableGranules(size_t target)
{
    if (target == 0)
    {
        return 0;
    }

    size_t count = m_regionCacheCount;
#if _DEBUG
    if (s_noGcTestState != nullptr && s_noGcTestState->CachedAtFirstCount < 0)
    {
        s_noGcTestState->CachedAtFirstCount = (int64_t)count;
    }
#endif
    if (count < target)
    {
        m_heap->ForEachPageFrom(0,
            [&](SatoriPage* page)
            {
                count += page->CountWarmFreeGranules(target - count);
                return count >= target;
            }
        );
    }

    return min(count, target);
}

// Commits one cold granule from an existing page and publishes it warm and free, without formatting a region,
// waiting on m_pageAddLock, or growing the heap. When `deadline != 0`, stops searching or before starting an OS commit
// once `deadline` expires without reporting `outOfMemory`.
bool SatoriAllocator::TryPrecommitColdGranule(size_t& pageHint, bool& outOfMemory, int64_t deadline)
{
    outOfMemory = false;
#if _DEBUG
    if (s_noGcTestState != nullptr && s_noGcTestState->FailColdCommits > 0)
    {
        s_noGcTestState->FailColdCommits--;
        outOfMemory = true;
        return false;
    }
#endif

    bool committed = false;
    bool budgetExpired = false;
    m_heap->ForEachPageFrom(pageHint,
        [&](SatoriPage* page)
        {
            if (page->TryPrecommitColdGranule(outOfMemory, budgetExpired, deadline))
            {
                pageHint = ((size_t)page >> Satori::PAGE_BITS) - 1;
                committed = true;
                return true;
            }

            return outOfMemory || budgetExpired;
        },
        deadline
    );

    _ASSERTE(!(outOfMemory && budgetExpired));
    return committed;
}

// Prepares `deficit` granules once while the runtime runs, publishing each granule as warm and free right away
// without formatting SatoriRegion instances or holding private claims across resumes.
void SatoriAllocator::PrepareNoGcGranules(size_t deficit)
{
    size_t remaining = deficit;
    size_t pageHint = 0;
    size_t remainingAtLastPageAdd = SIZE_MAX;
    size_t unproductivePageAdds = 0;
    static const size_t maxUnproductivePageAdds = 3;

    while (remaining > 0)
    {
        int32_t pageAddsCompleted = VolatileLoad(&m_pageAddsCompleted);
        bool outOfMemory = false;

        while (remaining > 0 && TryPrecommitColdGranule(pageHint, outOfMemory))
        {
            remaining--;
#if _DEBUG
            if (s_noGcTestState != nullptr)
            {
                s_noGcTestState->ColdCommitsOutsidePause++;
            }
#endif
            GCToEEInterface::GcPoll();
        }

        if (remaining == 0 || outOfMemory)
        {
            return;
        }

        auto creditExternalRegularPageAdds = [&](uint32_t externalAdds)
        {
            if (externalAdds != 0 && SatoriUtil::CommitGranularity() > Satori::REGION_SIZE_GRANULARITY)
            {
                // With page-sized commit granularity, every regular page is committed in full upfront;
                // the thread that added it claims at most one normal granule under m_pageAddLock.
                size_t warmPerRegularPage =
                    ((Satori::PAGE_SIZE_GRANULARITY - Satori::PAGE_SIZE_GRANULARITY / Satori::BYTES_PER_CARD_BYTE) >> Satori::REGION_BITS) - 1;
                size_t warmAdded = warmPerRegularPage * externalAdds;
                if (warmAdded / externalAdds != warmPerRegularPage)
                {
                    warmAdded = SIZE_MAX;
                }

                remaining -= min(remaining, warmAdded);
            }
        };

        int32_t currentPageAdds = m_pageAddsCompleted;
        if (currentPageAdds != pageAddsCompleted)
        {
            creditExternalRegularPageAdds((uint32_t)(currentPageAdds - pageAddsCompleted));
            if (remaining == 0)
            {
                return;
            }
        }

        if (remaining == remainingAtLastPageAdd)
        {
            if (++unproductivePageAdds >= maxUnproductivePageAdds)
            {
                return;
            }
        }
        else
        {
            unproductivePageAdds = 0;
            remainingAtLastPageAdd = remaining;
        }

        if (currentPageAdds != pageAddsCompleted)
        {
            continue;
        }

        bool locked = m_pageAddLock.TryEnterFor(Satori::PAGE_ADD_LOCK_TIMEOUT_MS);
        bool escaped = false;
        while (!locked && m_pageAddsCompleted == pageAddsCompleted)
        {
            GCToEEInterface::GcPoll();
            if (Interlocked::CompareExchange(&m_pageAddEscapee, 1, 0) == 0)
            {
                escaped = true;
                break;
            }

            locked = m_pageAddLock.TryEnterFor(Satori::PAGE_ADD_LOCK_TIMEOUT_MS);
        }

        int32_t completedAfterWait = m_pageAddsCompleted;
        if (completedAfterWait != pageAddsCompleted)
        {
            LeavePageAdd(locked, escaped);
            creditExternalRegularPageAdds((uint32_t)(completedAfterWait - pageAddsCompleted));
            continue;
        }

        _ASSERTE(locked != escaped);
        SatoriPage* newPage = nullptr;
        bool added = false;
#if _DEBUG
        if (s_noGcTestState != nullptr && s_noGcTestState->FailPageAdds > 0)
        {
            s_noGcTestState->FailPageAdds--;
            s_noGcTestState->PageAddsFailed++;
        }
        else
#endif
        {
            added = m_heap->TryAddRegularPage(newPage);
            if (added)
            {
                Interlocked::Increment(&m_pageAddsCompleted);
#if _DEBUG
                if (s_noGcTestState != nullptr)
                {
                    s_noGcTestState->PageAddsSucceeded++;
                }
#endif
            }
#if _DEBUG
            else if (s_noGcTestState != nullptr)
            {
                s_noGcTestState->PageAddsFailed++;
            }
#endif
        }

        LeavePageAdd(locked, escaped);
        GCToEEInterface::GcPoll();

        if (!added)
        {
            return;
        }

        if (newPage != nullptr)
        {
            size_t warmAdded = newPage->InitialWarmGranuleCount();
            remaining -= min(remaining, warmAdded);
        }
        else
        {
            creditExternalRegularPageAdds(1);
        }
    }
}

// x 1.05, as the stock GC scales its budgets. Returns false on overflow.
static bool TryScaleNoGcAllowance(size_t size, size_t* scaled)
{
    size_t extra = size / 20;
    if (size > SIZE_MAX - extra - (Satori::OBJECT_ALIGNMENT - 1))
    {
        return false;
    }

    *scaled = ALIGN_UP(size + extra, Satori::OBJECT_ALIGNMENT);
    return true;
}

// The regions that the allowance needs. A region holds MAX_LARGE_OBJ_SIZE of objects, after its header.
static size_t NoGcRegionsForAllowance(size_t allowance)
{
    size_t usable = (size_t)SatoriRegion::MAX_LARGE_OBJ_SIZE;
    return allowance / usable + (allowance % usable != 0 ? 1 : 0);
}

// The holder may be waiting for a collection to finish, or suspending the runtime itself. (see StartNoGcRegion)
// Both need this thread at a safe point, so a cooperative thread polls while it waits.
void SatoriRecycler::EnterNoGcLockCooperative()
{
    while (!m_noGcLock.TryEnter())
    {
        GCToEEInterface::GcPoll();
        GCToOSInterface::YieldThread(0);
    }
}

int SatoriRecycler::StartNoGcRegion(uint64_t totalSize, bool lohSizeKnown, uint64_t lohSize, bool disallowFullBlockingGC, uint64_t physicalLimit)
{
    // validated by the managed code
    _ASSERTE(totalSize > 0);
    _ASSERTE(!lohSizeKnown || (lohSize > 0 && lohSize <= totalSize));

    // The caller is in the cooperative mode.
    EnterNoGcLockCooperative();
#if _DEBUG
    if (s_noGcTestState == nullptr && IsNoGcTestHookEnabled() && lohSizeKnown && totalSize == ((uint64_t)1 << 61))
    {
        s_noGcTestState = (SatoriNoGcTestState*)(uintptr_t)lohSize;
        s_noGcTestState->TargetGranules = -1;
        m_noGcLock.Leave();
        return start_no_gc_no_memory;
    }

    SatoriNoGcTestState* testState = s_noGcTestState;
    if (testState != nullptr)
    {
        testState->OutsidePrepReached = 0;
        testState->QuietPrepPauses = 0;
        testState->ColdCommitsPause1 = 0;
        testState->ColdCommitsOutsidePause = 0;
        testState->ColdCommitsPause2 = 0;
        testState->PageAddsSucceeded = 0;
        testState->PageAddsFailed = 0;
        testState->TargetGranules = 0;
        testState->CachedAtFirstCount = -1;
        testState->UsableAtPause2Start = 0;
        testState->Pause2ElapsedUs = 0;
        testState->Pause1SearchChecks = 0;
        testState->Pause1CardCommitsStarted = 0;
        testState->Pause1PayloadCommitsStarted = 0;
        testState->Pause1ExpiredAt = 0;
        testState->CanDecommitCards = SatoriUtil::CanDecommitCardSlices() ? 1 : 0;
        testState->UsableBeforeQueueResize = -1;
        testState->UsableAfterQueueResize = -1;
    }
#endif
    if (m_noGcState == NOGC_ACTIVE)
    {
        // Same as the stock GC: a nested start fails and ends the region in progress.
        TearDownNoGcRegion(NOGC_NONE, end_no_gc_success, /* callbackDue */ false);
        m_noGcLock.Leave();
        return start_no_gc_in_progress;
    }

    // A status of an early end that was not reported is discarded.
    _ASSERTE(m_noGcState == NOGC_NONE || m_noGcState == NOGC_ENDED_EARLY);

    // The allowances are independent. Omitting lohSize prepares both kinds for the total, same as in the stock GC.
    size_t requestedSmall = (size_t)(lohSizeKnown ? totalSize - lohSize : totalSize);
    size_t smallAllowance, largeAllowance;
    if (!TryScaleNoGcAllowance(requestedSmall, &smallAllowance) ||
        !TryScaleNoGcAllowance((size_t)(lohSizeKnown ? lohSize : totalSize), &largeAllowance))
    {
        m_noGcLock.Leave();
        return start_no_gc_too_large;
    }

    // With lohSize == totalSize, smallAllowance is 0 (which keeps the callback proportion all-LOH, same as in the stock GC),
    // while m_noGcSmallRemaining still gets one pacing quantum so incidental runtime allocations do not end the region.
    size_t smallInitial = smallAllowance != 0 ? smallAllowance : Satori::PACE_BUDGET;
    // What the small allowance has beyond the request: what refills may hold unused. (see TakeNoGcSmallSlack)
    // With lohSize == totalSize, half of the pacing quantum, so that incidental allocations of up to the other half never end the region.
    size_t smallSlack = smallAllowance != 0 ? smallInitial - requestedSmall : Satori::PACE_BUDGET / 2;

    size_t regions = NoGcRegionsForAllowance(smallInitial) + NoGcRegionsForAllowance(largeAllowance);
#if _DEBUG
    if (testState != nullptr)
    {
        testState->TargetGranules = (int64_t)regions;
    }
#endif
    if (regions > physicalLimit / Satori::REGION_SIZE_GRANULARITY)
    {
        m_noGcLock.Leave();
        return start_no_gc_no_memory;
    }

    SatoriAllocator* allocator = m_heap->Allocator();

    auto activateNoGc = [&]()
    {
        _ASSERTE(m_gcState == GC_STATE_NONE && m_deferredSweepCount == 0);
        _ASSERTE(!m_trimmer.IsActive());

        m_noGcSequence++;
        m_noGcSmallAllowance = (int64_t)smallAllowance;
        m_noGcLargeAllowance = (int64_t)largeAllowance;
        m_noGcSmallWithheld = m_noGcLargeWithheld = 0;
        // Any charge or refund of a previous region completed before this pause.
        m_noGcSmallRemaining = (int64_t)smallInitial;
        m_noGcLargeRemaining = (int64_t)largeAllowance;
        m_noGcSmallSlack = (int64_t)ALIGN_DOWN(smallSlack, Satori::OBJECT_ALIGNMENT);
        m_noGcCallback = nullptr;
        m_noGcEndStatus = end_no_gc_success;

        _ASSERTE(allocator->CountUsableGranules(regions) >= regions);

        Interlocked::Exchange(&m_noGcState, NOGC_ACTIVE);
    };

    bool collected = false;
    int pauses = 0;
    while (true)
    {
        // Close admission first, then drain any collection admitted earlier and verify or prepare committed headroom.
        // (see TryStartGC and SatoriAllocator::GatedThreadLocalCollectAndRetry)
        Interlocked::Exchange(&m_noGcState, NOGC_ENTERING);

        int inFlightGcPauses = 0;
        int64_t pauseStart = 0;
        while (true)
        {
            // Help any admitted collection or deferred sweep finish outside the pause, and poll so a blocking GC can suspend us.
            uint32_t idlePasses = 0;
            while (m_gcState != GC_STATE_NONE || VolatileLoadWithoutBarrier(&m_deferredSweepCount) != 0)
            {
                if (!HelpOnce(/* waitForGC */ true))
                {
                    GCToEEInterface::GcPoll();
                    YieldProcessor();
                    if ((++idlePasses & 127) == 0)
                    {
                        GCToOSInterface::YieldThread(0);
                    }
                }
            }

            // Ask the trimmer to stop before SuspendEE so its acknowledgement can overlap the rendezvous.
            m_trimmer.SetStopSuggested();

            // A thread that passed an admission check before admission closed cannot reach a safe point until its global collection has
            // started (the CAS in TryStartGC) or its thread-local collection has finished. Like other suspensions that are not GCs,
            // suspend "for GC prep". (see SatoriGC::GetTotalAllocatedBytesPrecise)
            GCToEEInterface::SuspendEE(SUSPEND_FOR_GC_PREP);
            pauseStart = SatoriUtil::GetTimeStamp();
            pauses++;

            // Acquire on m_deferredSweepCount: a native worker returns swept regions before decrementing it, and SuspendEE does not stop workers.
            if (m_gcState != GC_STATE_NONE || VolatileLoad(&m_deferredSweepCount) != 0)
            {
                GCToEEInterface::RestartEE(/* bFinishedGC */ false);
                inFlightGcPauses++;
                // A second pause finding a GC in flight would mean that something polls between an admission check and what it admits.
                _ASSERTE(inFlightGcPauses <= 1);
                continue;
            }

            break;
        }

#if _DEBUG
        if (testState != nullptr)
        {
            testState->QuietPrepPauses++;
        }
#endif

        // First confirmed quiet pause: trimmer acknowledgement and cold precommit share one soft 1 ms budget from pauseStart.
        // Reassert the stop in case a racing GC re-enabled the trimmer before finishing; with admission closed and no GC running,
        // nothing can re-enable the trimmer until this attempt activates or unwinds.
        m_trimmer.SetStopSuggested();
        int64_t deadline = pauseStart + m_timeStampTicksPerMilli;
        if (deadline == 0)
        {
            deadline = 1;
        }

        bool activated = false;
        bool trimmerStopped = false;
#if _DEBUG
        int64_t stepsLeft = testState != nullptr ? testState->Pause1StepBudget : 0;
        bool useStepBudget = stepsLeft > 0;
        bool useDeterministicPause1 = testState != nullptr &&
            (useStepBudget || testState->Pause1SearchBudget > 0 || testState->Pause1OsCommitBudget > 0);
        s_deterministicPause1Active = useDeterministicPause1;
        if (useDeterministicPause1)
        {
            m_trimmer.WaitForStop(/* cooperative */ false);
            trimmerStopped = true;
            while (useStepBudget && testState->SimulatedTrimmerAckPolls > 0)
            {
                if (stepsLeft <= 0)
                {
                    trimmerStopped = false;
                    break;
                }

                stepsLeft--;
                testState->SimulatedTrimmerAckPolls--;
            }
        }
        else
#endif
        {
            trimmerStopped = m_trimmer.WaitForStopUntil(deadline);
        }

        if (trimmerStopped)
        {
#if _DEBUG
            if (testState != nullptr)
            {
                testState->UsableBeforeQueueResize = (int64_t)allocator->CountUsableGranules(SIZE_MAX);
            }

            // Checked builds start the finalization queue small to exercise overflow, which forces a full GC and ends a region.
            // Resize before counting headroom so any warm granule consumed by queue growth is accounted for by the top-up.
            m_heap->FinalizationQueue()->EnsureDefaultSize();
            if (testState != nullptr)
            {
                testState->UsableAfterQueueResize = (int64_t)allocator->CountUsableGranules(SIZE_MAX);
            }
#endif
            size_t usable = allocator->CountUsableGranules(regions);
#if _DEBUG
            if (useStepBudget && stepsLeft > 0)
            {
                stepsLeft--;
            }
#endif
            size_t pageHint = 0;
            bool outOfMemory = false;
            auto canStartPause1Commit = [&]()
            {
#if _DEBUG
                if (useStepBudget)
                {
                    if (stepsLeft <= 0)
                    {
                        return false;
                    }

                    stepsLeft--;
                    return true;
                }

                if (useDeterministicPause1)
                {
                    return true;
                }
#endif
                return SatoriUtil::GetTimeStamp() - deadline < 0;
            };

            while (usable < regions && canStartPause1Commit())
            {
                if (!allocator->TryPrecommitColdGranule(pageHint, outOfMemory, deadline))
                {
                    break;
                }

                usable++;
#if _DEBUG
                if (testState != nullptr)
                {
                    testState->ColdCommitsPause1++;
                }
#endif
            }

#if _DEBUG
            if (testState != nullptr)
            {
                _ASSERTE(m_heap->VerifyGranules(/* report */ true) == 0);
            }
#endif

            if (usable >= regions)
            {
                activateNoGc();
                activated = true;
            }
        }
#if _DEBUG
        s_deterministicPause1Active = false;
#endif

        GCToEEInterface::RestartEE(/* bFinishedGC */ false);
        if (activated)
        {
            STRESS_LOG4(LF_GC, LL_INFO10, "Satori: no-GC region started, small %zu, large %zu, %zu warm granules, %d pauses\n",
                smallAllowance, largeAllowance, regions, pauses);
            m_noGcLock.Leave();
            return start_no_gc_success;
        }

        // While the EE runs: wait cooperatively for trimmer acknowledgement if still pending, take one usable snapshot,
        // and prepare its deficit once without holding private claims across resumes.
        m_trimmer.WaitForStop(/* cooperative */ true);
#if _DEBUG
        if (testState != nullptr)
        {
            testState->SimulatedTrimmerAckPolls = 0;
        }
#endif
        size_t snapshot = allocator->CountUsableGranules(regions);
        if (snapshot < regions)
        {
            allocator->PrepareNoGcGranules(regions - snapshot);
        }

#if _DEBUG
        if (testState != nullptr && testState->SignalAfterOutsidePrep != 0)
        {
            VolatileStore(&testState->OutsidePrepReached, (int64_t)1);
            uint32_t waitPasses = 0;
            while (VolatileLoad(&testState->ResumeToPause2) == 0)
            {
                GCToEEInterface::GcPoll();
                YieldProcessor();
                if ((++waitPasses & 127) == 0)
                {
                    GCToOSInterface::YieldThread(0);
                }
            }
        }
#endif

        // Second (final) quiet pause for this attempt: recount and commit the exact residual from existing pages with no time cap.
        GCToEEInterface::SuspendEE(SUSPEND_FOR_GC_PREP);
        pauses++;
        _ASSERTE(m_gcState == GC_STATE_NONE && m_deferredSweepCount == 0);
        _ASSERTE(!m_trimmer.IsActive());
        _ASSERTE(m_noGcState == NOGC_ENTERING);

#if _DEBUG
        int64_t pause2Start = SatoriUtil::GetTimeStamp();
        m_heap->FinalizationQueue()->EnsureDefaultSize();
        if (testState != nullptr)
        {
            testState->QuietPrepPauses++;
            testState->UsableAtPause2Start = (int64_t)allocator->CountUsableGranules(SIZE_MAX);
        }
#endif

        size_t usable = allocator->CountUsableGranules(regions);
        size_t pageHint = 0;
        bool outOfMemory = false;
        while (usable < regions)
        {
            if (!allocator->TryPrecommitColdGranule(pageHint, outOfMemory))
            {
                break;
            }

#if _DEBUG
            if (testState != nullptr)
            {
                testState->ColdCommitsPause2++;
                if (testState->Pause2CommitSpinUs > 0)
                {
                    int64_t spinTicks = testState->Pause2CommitSpinUs * max((int64_t)1, m_timeStampTicksPerMilli) / 1000;
                    int64_t spinStart = SatoriUtil::GetTimeStamp();
                    while (SatoriUtil::GetTimeStamp() - spinStart < spinTicks)
                    {
                        YieldProcessor();
                    }
                }
            }
#endif
            usable++;
        }

#if _DEBUG
        if (testState != nullptr)
        {
            testState->Pause2ElapsedUs = (SatoriUtil::GetTimeStamp() - pause2Start) * 1000 / max((int64_t)1, m_timeStampTicksPerMilli);
        }
#endif

        if (usable >= regions)
        {
            activateNoGc();
            activated = true;
        }

        GCToEEInterface::RestartEE(/* bFinishedGC */ false);
        if (activated)
        {
            STRESS_LOG4(LF_GC, LL_INFO10, "Satori: no-GC region started, small %zu, large %zu, %zu warm granules, %d pauses\n",
                smallAllowance, largeAllowance, regions, pauses);
            m_noGcLock.Leave();
            return start_no_gc_success;
        }

        m_trimmer.SetOkToRun();
        Interlocked::Exchange(&m_noGcState, NOGC_NONE);

        if (disallowFullBlockingGC || collected)
        {
            m_noGcLock.Leave();
            return start_no_gc_no_memory;
        }

        // Same as the stock GC: one full blocking collection to make room. Aggressive also returns free memory to the OS.
        // The state is NONE, so the collection does not need m_noGcLock.
        collected = true;
        Collect(2, /* force */ true, /* blocking */ true, /* compact */ true, /* aggressive */ true);
    }
}

// Ends the active region. m_noGcLock is held and the state is ACTIVE. No collection runs, and none can start until the last step.
// A registered callback runs if it is due, else it is abandoned. The order of the steps matters.
void SatoriRecycler::TearDownNoGcRegion(int finalState, int status, bool callbackDue)
{
    _ASSERTE(m_noGcLock.IsLocked());
    _ASSERTE(m_noGcState == NOGC_ACTIVE);
    // TryStartGC refuses before its CAS, and the start waited for the collections that were admitted earlier.
    _ASSERTE(m_gcState == GC_STATE_NONE);

    // charging stops, admission stays closed
    Interlocked::Exchange(&m_noGcState, NOGC_ENDING);

    if (m_noGcCallback != nullptr)
    {
        ScheduleNoGcCallback(/* abandoned */ !callbackDue);
    }

    // Before collections are allowed again: a collection that starts after that owns the handshake with the trimmer. (see BlockingCollectImpl)
    m_trimmer.SetOkToRun();

    m_noGcEndStatus = status;
    STRESS_LOG3(LF_GC, LL_INFO10, "Satori: no-GC region ended with status %d, small left %zd, large left %zd\n",
        status, (ptrdiff_t)m_noGcSmallRemaining, (ptrdiff_t)m_noGcLargeRemaining);

    // NONE or ENDED_EARLY, collections are allowed again. (see TryStartGC)
    Interlocked::Exchange(&m_noGcState, finalState);
}

int SatoriRecycler::EndNoGcRegion()
{
    // The caller is in the preemptive mode.
    SatoriLockHolder holder(&m_noGcLock);
    switch (m_noGcState)
    {
    case NOGC_ACTIVE:
    {
        // Concurrent threads can each pass CheckNoGcAllowance and overshoot before EndNoGcRegion is called.
        // A large object is charged by its size. A small balance includes refills that are not allocated yet, but those are
        // bounded by the slack of the allowance, so it goes negative only when more was allocated than requested. (see TakeNoGcSmallSlack)
        int64_t smallLeft = m_noGcSmallRemaining;
        int64_t largeLeft = m_noGcLargeRemaining;
        bool exceeded = smallLeft + m_noGcSmallWithheld < 0 || largeLeft + m_noGcLargeWithheld < 0;
        // An allocation that crossed the callback threshold concurrently with another one may have passed its check without
        // making the callback due. The threshold was crossed all the same. (see OnNoGcAllowanceExhausted)
        bool callbackDue = smallLeft < 0 || largeLeft < 0;
        int status = exceeded ? end_no_gc_alloc_exceeded : end_no_gc_success;
        TearDownNoGcRegion(NOGC_NONE, status, callbackDue);
        return status;
    }
    case NOGC_ENDED_EARLY:
    {
        // reported once, the next call finds no region
        int status = m_noGcEndStatus;
        Interlocked::Exchange(&m_noGcState, NOGC_NONE);
        return status;
    }
    default:
        _ASSERTE(m_noGcState == NOGC_NONE);
        return end_no_gc_not_in_progress;
    }
}

// An allowance ran out at the entry of an allocation slow path, which is a GC-safe point. (see CheckNoGcAllowance)
// The part of the allowances that was withheld for the callback is given back, and the callback is due.
// If that is not enough, the region ends early. The allocation proceeds either way.
NOINLINE
void SatoriRecycler::OnNoGcAllowanceExhausted(size_t size, bool isLarge)
{
    EnterNoGcLockCooperative();

    volatile int64_t* remaining = isLarge ? &m_noGcLargeRemaining : &m_noGcSmallRemaining;
    if (m_noGcState == NOGC_ACTIVE && *remaining < (int64_t)size)
    {
        if (m_noGcCallback != nullptr)
        {
            Interlocked::ExchangeAdd64(&m_noGcSmallRemaining, m_noGcSmallWithheld);
            Interlocked::ExchangeAdd64(&m_noGcLargeRemaining, m_noGcLargeWithheld);
            m_noGcSmallWithheld = m_noGcLargeWithheld = 0;
            ScheduleNoGcCallback(/* abandoned */ false);
        }

        if (*remaining < (int64_t)size)
        {
            // a callback ran above
            _ASSERTE(m_noGcCallback == nullptr);
            TearDownNoGcRegion(NOGC_ENDED_EARLY, end_no_gc_alloc_exceeded, /* callbackDue */ true);
        }
    }

    m_noGcLock.Leave();
}

// Same as the stock GC: the callback is due when the part of the allowances that is not withheld for it has been allocated.
// What is withheld is the total of the allowances, as they were scaled at the start, less the threshold, split between them in proportion.
enable_no_gc_region_callback_status SatoriRecycler::EnableNoGcRegionCallback(NoGCRegionCallbackFinalizerWorkItem* callback, uint64_t callbackThreshold)
{
    // The caller is in the preemptive mode.
    SatoriLockHolder holder(&m_noGcLock);
    if (m_noGcState != NOGC_ACTIVE)
    {
        return not_started;
    }

    if (m_noGcCallback != nullptr)
    {
        return already_registered;
    }

    size_t smallAllowance = (size_t)m_noGcSmallAllowance;
    size_t largeAllowance = (size_t)m_noGcLargeAllowance;
    size_t total = smallAllowance + largeAllowance;
    if (callbackThreshold > total)
    {
        return insufficient_budget;
    }

    size_t withheld = total - (size_t)callbackThreshold;
    // in floating point, the product could overflow
    size_t smallWithheld = (size_t)((double)withheld * ((double)smallAllowance / (double)total));
    size_t largeWithheld = withheld - smallWithheld;
    smallWithheld = ALIGN_UP(max(smallWithheld, (size_t)1), Satori::OBJECT_ALIGNMENT);
    largeWithheld = ALIGN_UP(largeWithheld, Satori::OBJECT_ALIGNMENT);

    if (m_noGcSmallRemaining <= (int64_t)smallWithheld ||
        m_noGcLargeRemaining <= (int64_t)largeWithheld)
    {
        return insufficient_budget;
    }

    // other threads charge concurrently
    Interlocked::ExchangeAdd64(&m_noGcSmallRemaining, -(int64_t)smallWithheld);
    Interlocked::ExchangeAdd64(&m_noGcLargeRemaining, -(int64_t)largeWithheld);
    m_noGcSmallWithheld = (int64_t)smallWithheld;
    m_noGcLargeWithheld = (int64_t)largeWithheld;
    m_noGcCallback = callback;
    return succeed;
}

// m_noGcLock is held. A callback is scheduled once, fired or abandoned, and the finalizer frees it either way.
void SatoriRecycler::ScheduleNoGcCallback(bool abandoned)
{
    _ASSERTE(m_noGcLock.IsLocked());
    NoGCRegionCallbackFinalizerWorkItem* callback = m_noGcCallback;
    _ASSERTE(callback != nullptr && !callback->scheduled);

    m_noGcCallback = nullptr;
    callback->abandoned = abandoned;
    callback->scheduled = true;
    ScheduleFinalizerWork(callback);
}

// Same as the stock GC. (see gc_heap::schedule_finalizer_work)
// The finalizer takes the whole list when it wakes, so only the first item needs to wake it.
void SatoriRecycler::ScheduleFinalizerWork(FinalizerWorkItem* item)
{
    FinalizerWorkItem* prev;
    do
    {
        prev = m_finalizerWork;
        item->next = prev;
    } while (Interlocked::CompareExchangePointer(&m_finalizerWork, item, prev) != prev);

    if (prev == nullptr)
    {
        GCToEEInterface::EnableFinalization(true);
    }
}

FinalizerWorkItem* SatoriRecycler::TakeFinalizerWork()
{
    return Interlocked::ExchangePointer(&m_finalizerWork, nullptr);
}
