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
// SatoriFullGCNotification.cpp
//

#include "common.h"

#include "gcenv.h"
#include "../env/gcenv.os.h"
#include "../gceventstatus.h"

#include "SatoriHeap.h"
#include "SatoriRecycler.h"
#include "SatoriRegion.h"

//#pragma optimize("", off)

// Full GC notifications (GC.RegisterForFullGCNotification and friends).
//
// Approach is signaled once per Gen2 that the allocation budget predicts, while some of the budget remains,
// so that the app could drop caches before the GC starts. Nothing waits for the app though, a GC is never delayed.
// The registered maxGenerationThreshold (P) is how much of the budget, in percent, may remain at that point.
// There are two budgets that lead to a Gen2:
//  - when the next GC is a Gen2 (see AdjustHeuristics), the Gen1 budget, which starts that GC when it is spent.
//  - huge objects, which are allocated directly in Gen2 and start a Gen2 when they add up to the trigger in MaybeTriggerGC.
// The budget is checked where MaybeTriggerGC checks it, before a GC that the check may start, and not while a GC runs.
// A Gen2 that is not induced and starts with no approach pending signals one before it marks anything. That gives the app
// no time, but every such Gen2 is announced. Induced Gen2s are not announced, same as in the stock GC, but still take
// m_fgnLock at start so an in-flight budget notification is published before marking can begin.
//
// Complete is signaled at the end of the blocking phase of a Gen2, induced or not, if an approach is pending.
// A Gen2 with no approach pending completes nothing.
//
// Registering resets the state and both events. Canceling sets both events, so that the waiters wake and report the cancellation.
// The approach event stays set until its Gen2 completes, and the completion event until the next approach.
//
// Differences from the stock GC:
//  - The stock GC announces only a Gen2 that it predicts to be blocking. Every Satori Gen2 ends with a blocking phase,
//    and its outcome does not depend on whether it marked concurrently first, so every predicted Gen2 is announced.
//  - The stock GC reports NotApplicable at the completion of a background GC. Satori always reports Succeeded.
//  - largeObjectHeapThreshold is ignored. Satori has no separately budgeted large object heap.
//
// m_fgnLock guards the state and the events. It is held only to flip the state and set or reset the events, by threads in
// the cooperative mode or by the GC in its blocking phase, so the GC never finds it held by a suspended thread.
// The waits do not take it.

bool SatoriRecycler::InitializeFullGCNotification()
{
    m_fgnPercent = 0;
    m_fgnApproachPending = false;
    m_fgnLock.Initialize();
    new (&m_fgnApproachEvent) GCEvent();
    new (&m_fgnCompleteEvent) GCEvent();

    // Created eagerly. A failure to create them at registration would surface as a misleading exception.
    return m_fgnApproachEvent.CreateManualEventNoThrow(false) &&
        m_fgnCompleteEvent.CreateManualEventNoThrow(false);
}

bool SatoriRecycler::RegisterForFullGCNotification(uint32_t gen2Percentage, uint32_t lohPercentage)
{
    _ASSERTE(gen2Percentage >= 1 && gen2Percentage <= 99);
    _ASSERTE(lohPercentage >= 1 && lohPercentage <= 99);
    UNREFERENCED_PARAMETER(lohPercentage);

    SatoriLockHolder holder(&m_fgnLock);
    m_fgnApproachPending = false;
    m_fgnApproachEvent.Reset();
    m_fgnCompleteEvent.Reset();
    VolatileStore(&m_fgnPercent, gen2Percentage);
    return true;
}

bool SatoriRecycler::CancelFullGCNotification()
{
    SatoriLockHolder holder(&m_fgnLock);
    VolatileStore(&m_fgnPercent, (uint32_t)0);
    m_fgnApproachPending = false;
    m_fgnApproachEvent.Set();
    m_fgnCompleteEvent.Set();
    return true;
}

int SatoriRecycler::WaitForFullGCApproach(int millisecondsTimeout)
{
    return WaitForFullGCEvent(&m_fgnApproachEvent, millisecondsTimeout);
}

int SatoriRecycler::WaitForFullGCComplete(int millisecondsTimeout)
{
    return WaitForFullGCEvent(&m_fgnCompleteEvent, millisecondsTimeout);
}

int SatoriRecycler::WaitForFullGCEvent(GCEvent* event, int millisecondsTimeout)
{
    _ASSERTE(millisecondsTimeout >= -1);
    if (VolatileLoad(&m_fgnPercent) == 0)
    {
        return wait_full_gc_na;
    }

    // Wait in the preemptive mode, so that GCs, the one that ends the wait included, can proceed.
    bool toggled = GCToEEInterface::EnablePreemptiveGC();
    // -1 is INFINITE
    uint32_t result = event->Wait((uint32_t)millisecondsTimeout, false);
    if (toggled)
    {
        GCToEEInterface::DisablePreemptiveGC();
    }

    if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT)
    {
        return wait_full_gc_failed;
    }

    if (VolatileLoad(&m_fgnPercent) == 0)
    {
        return wait_full_gc_cancelled;
    }

    return result == WAIT_OBJECT_0 ? wait_full_gc_success : wait_full_gc_timeout;
}

// Called by MaybeTriggerGC, when someone is registered.
// The caller is in the cooperative mode, so no blocking phase can run until it returns, and the heuristics that the check
// reads, which change only in blocking phases, are stable here. A GC can start meanwhile though, possibly an induced Gen2,
// and that GC is not what the check is about. Checking m_gcState under m_fgnLock pairs with NotifyFullGCStart: either this
// signal is published before a Gen2 can mark anything, or it sees the GC in progress and is dropped.
NOINLINE
void SatoriRecycler::CheckFullGCApproach()
{
    uint32_t percent = VolatileLoadWithoutBarrier(&m_fgnPercent);
    if (percent == 0 ||
        VolatileLoadWithoutBarrier(&m_fgnApproachPending) ||
        m_gcState != GC_STATE_NONE ||
        !IsFullGCApproaching(percent))
    {
        return;
    }

    bool signaled;
    {
        SatoriLockHolder holder(&m_fgnLock);
        signaled = m_gcState == GC_STATE_NONE &&
            m_fgnPercent != 0 &&
            !m_fgnApproachPending &&
            IsFullGCApproaching(m_fgnPercent) &&
            TrySignalFullGCApproachLocked();
    }

    if (signaled)
    {
        FIRE_EVENT(GCFullNotify_V1, (uint32_t)2, (uint32_t)true);
    }
}

// Whether at most `percent` of a budget that leads to a Gen2 remains.
bool SatoriRecycler::IsFullGCApproaching(uint32_t percent)
{
    _ASSERTE(percent >= 1 && percent <= 99);

    // The next GC is a Gen2, and it starts when the Gen1 budget is spent.
    if (m_nextGcIsFullGc)
    {
        size_t budget = Gen1BudgetAtTrigger();
        if (VolatileLoadWithoutBarrier(&m_gen1AddedSinceLastCollection) >= budget - budget / 100 * percent)
        {
            return true;
        }
    }

    // Huge objects may start a Gen2 too. Before any are allocated there is nothing to predict.
    size_t pressure = Gen2DirectAllocPressure();
    size_t limit = m_totalLimit;
    return pressure != 0 && pressure >= limit - limit / 100 * percent;
}

// Signals the approach of a Gen2, unless nobody is registered or an approach is pending already.
// The caller holds m_fgnLock.
bool SatoriRecycler::TrySignalFullGCApproachLocked()
{
    _ASSERTE(m_fgnLock.IsLocked());
    if (m_fgnPercent == 0 || m_fgnApproachPending)
    {
        return false;
    }

    m_fgnCompleteEvent.Reset();
    m_fgnApproachEvent.Set();
    VolatileStore(&m_fgnApproachPending, true);
    return true;
}

// Called by TryStartGC when a Gen2 is claimed, before helpers are enabled or a blocking Gen2 suspends the EE.
// Taking m_fgnLock waits out an approach signal that saw GC_STATE_NONE in CheckFullGCApproach, so even an
// induced concurrent Gen2 cannot start marking before that signal is published. A Gen2 that is not induced
// also signals an approach of its own if none is pending yet.
void SatoriRecycler::NotifyFullGCStart()
{
    bool signaled;
    {
        SatoriLockHolder holder(&m_fgnLock);
        signaled = !m_isInduced && TrySignalFullGCApproachLocked();
    }

    if (signaled)
    {
        FIRE_EVENT(GCFullNotify_V1, (uint32_t)2, (uint32_t)false);
    }
}

// Called in the blocking phase of a Gen2, when an approach is pending.
void SatoriRecycler::SignalFullGCComplete()
{
    _ASSERTE(m_condemnedGeneration == 2);

    SatoriLockHolder holder(&m_fgnLock);
    if (m_fgnApproachPending)
    {
        _ASSERTE(m_fgnPercent != 0);
        m_fgnApproachPending = false;
        m_fgnApproachEvent.Reset();
        m_fgnCompleteEvent.Set();
    }
}
