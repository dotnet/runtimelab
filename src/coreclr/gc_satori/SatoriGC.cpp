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
// SatoriGC.cpp
//

#include "common.h"

#include "gcenv.h"
#include "../env/gcenv.os.h"

#include "SatoriHandlePartitioner.h"
#include "SatoriObject.h"
#include "SatoriObject.inl"
#include "SatoriGC.h"
#include "SatoriAllocationContext.h"
#include "SatoriHeap.h"
#include "SatoriRegion.h"
#include "SatoriPage.h"
#include "SatoriPage.inl"
#include "SatoriRegion.inl"
#include "../gceventstatus.h"
#include "../gcscan.h"

static uint64_t g_totalPhysicalMem;
static bool g_isRestrictedPhysicalMem;

bool SatoriGC::IsValidSegmentSize(size_t size)
{
    // N/A
    return true;
}

bool SatoriGC::IsValidGen0MaxSize(size_t size)
{
    // N/A;
    return true;
}

size_t SatoriGC::GetValidSegmentSize(bool large_seg)
{
    // Satori has no concept of a segment. This may be close enough.
    return Satori::REGION_SIZE_GRANULARITY;
}

void SatoriGC::SetReservedVMLimit(size_t vmlimit)
{
    // N/A. This appears to be dead code - nothing in the runtime calls it,
    // so no implementation is needed.
}

void SatoriGC::WaitUntilConcurrentGCComplete()
{
    WaitUntilGCComplete();
}

bool SatoriGC::IsConcurrentGCInProgress()
{
    // Satori may move thread local objects asynchronously,
    // but noone should see that (that is the point).
    //
    // The only thing that may get to TL objects is object verification.
    // Return "true" for now.
    return true;
}

void SatoriGC::TemporaryEnableConcurrentGC()
{
    // N/A
}

void SatoriGC::TemporaryDisableConcurrentGC()
{
    // N/A
}

bool SatoriGC::IsConcurrentGCEnabled()
{
    // N/A
    return true;
}

HRESULT SatoriGC::WaitUntilConcurrentGCCompleteAsync(int millisecondsTimeout)
{
    WaitUntilGCComplete();
    return S_OK;
}

size_t SatoriGC::GetNumberOfFinalizable()
{
    SatoriFinalizationQueue* queue = m_heap->FinalizationQueue();
    return queue->Count();
}

Object* SatoriGC::GetNextFinalizable()
{
    SatoriFinalizationQueue* queue = m_heap->FinalizationQueue();

tryAgain:
    Object* f = queue->TryGetNextItem();
    if (f == nullptr)
    {
        // transient failure to enqueue finalizables in ephemeral GC is unobservable since objects
        // could be promoted nondeterministicaly and stay alive anyways.
        // with gen2 we need to see a clean collection before we can claim there is nothing pending.
        if (queue->OverflowedGen() == 2)
        {
            m_heap->Recycler()->Collect(2, true, true);
            goto tryAgain;
        }
    }

    return f;
}

int SatoriGC::GetGcLatencyMode()
{
    if (m_heap->Recycler()->IsNoGcRegionActive())
    {
        return 4; //pause_no_gc
    }

    return m_heap->Recycler()->GetLatencyMode();
}

int SatoriGC::SetGcLatencyMode(int newLatencyMode)
{
    // Same as the stock GC: the mode cannot change while a no-GC region is active.
    // Satori does not change the mode for a region, so the previous mode is reported again when the region ends.
    if (m_heap->Recycler()->IsNoGcRegionActive())
    {
        return 1; //set_pause_mode_no_gc
    }

    m_heap->Recycler()->SetLatencyMode(newLatencyMode);
    return 0;
}

int SatoriGC::GetLOHCompactionMode()
{
    // N/A
    return 0;
}

void SatoriGC::SetLOHCompactionMode(int newLOHCompactionMode)
{
    // N/A
}

bool SatoriGC::RegisterForFullGCNotification(uint32_t gen2Percentage, uint32_t lohPercentage)
{
    return m_heap->Recycler()->RegisterForFullGCNotification(gen2Percentage, lohPercentage);
}

bool SatoriGC::CancelFullGCNotification()
{
    return m_heap->Recycler()->CancelFullGCNotification();
}

int SatoriGC::WaitForFullGCApproach(int millisecondsTimeout)
{
    return m_heap->Recycler()->WaitForFullGCApproach(millisecondsTimeout);
}

int SatoriGC::WaitForFullGCComplete(int millisecondsTimeout)
{
    return m_heap->Recycler()->WaitForFullGCComplete(millisecondsTimeout);
}

unsigned SatoriGC::WhichGeneration(Object* obj)
{
    SatoriObject* so = (SatoriObject*)obj;
    if (so->IsExternal())
    {
        // never collected -> 3
        return 2147483647;
    }

    return (unsigned)so->ContainingRegion()->Generation();
}

int SatoriGC::CollectionCount(int generation, int get_bgc_fgc_coutn)
{
    //get_bgc_fgc_coutn N/A
    if ((unsigned)generation > (unsigned)2)
    {
        return 0;
    }

    return (int)m_heap->Recycler()->GetCollectionCount(generation);
}

int SatoriGC::StartNoGCRegion(uint64_t totalSize, bool lohSizeKnown, uint64_t lohSize, bool disallowFullBlockingGC)
{
    // the region cannot have more than the heap may commit
    uint64_t limit = g_totalPhysicalMem;
    size_t hardLimit = m_heap->HardLimit();
    if (hardLimit != 0)
    {
        limit = min(limit, (uint64_t)hardLimit);
    }

    return m_heap->Recycler()->StartNoGcRegion(totalSize, lohSizeKnown, lohSize, disallowFullBlockingGC, limit);
}

int SatoriGC::EndNoGCRegion()
{
    return m_heap->Recycler()->EndNoGcRegion();
}

size_t SatoriGC::GetTotalBytesInUse()
{
    // Returns the total number of bytes currently in use by live objects in
    // the GC heap.  This does not return the total size of the GC heap, but
    // only the live objects in the GC heap.
    return m_heap->Recycler()->GetTotalOccupancy();
}

size_t SatoriGC::GetCurrentObjSize()
{
    // Used only by mem pressure heuristic
    // It seems some rough estimate of "managed heap size"
    return GetTotalBytesInUse();
}

uint64_t SatoriGC::GetTotalAllocatedBytes()
{
    // monotonically increasing number produced by allocator when allocating objects.
    // threads count their allocations and publish the counts to shared counters as they allocate.
    // this is the sum of those counters, or the last precise total, whichever is greater.
    // it can lag behind live allocations by up to PACE_BUDGET or so per thread and kind of allocations.
    // (see SatoriAllocator::PublishAllocatedBytes)
    return m_heap->Allocator()->GetTotalAllocatedBytes();
}

uint64_t SatoriGC::GetTotalAllocatedBytesPrecise()
{
    // allocation contexts have precise counts of what their threads have allocated,
    // but the counts change as threads allocate. with EE suspended they cannot change.
    // NB: this is not a GC, but like other suspensions that are not GCs, we suspend "for GC prep".
    GCToEEInterface::SuspendEE(SUSPEND_FOR_GC_PREP);
    uint64_t allocated = m_heap->Allocator()->GetTotalAllocatedBytesPrecise();
    GCToEEInterface::RestartEE(false);
    return allocated;
}

HRESULT SatoriGC::GarbageCollect(int generation, bool low_memory_p, int mode)
{
    // we do either Gen1 or Gen2 for now.
    generation = (generation < 0) ? 2 : min(generation, 2);
    generation = max(1, generation);

    // collection_aggressive implies compaction, same as in the stock GC.
    // A low-memory notification from the OS does not end a no-GC region: the region has committed its reserve already.
    m_heap->Recycler()->Collect(
        generation,
        !(mode & collection_mode::collection_optimized),
        mode & collection_mode::collection_blocking,
        mode & collection_mode::collection_compacting,
        mode & collection_mode::collection_aggressive,
        /* endsNoGcRegion */ !low_memory_p
    );

    return S_OK;
}

unsigned SatoriGC::GetMaxGeneration()
{
    return 2;
}

void SatoriGC::SetFinalizationRun(Object* obj)
{
    ((SatoriObject*)obj)->SuppressFinalization();
}

bool SatoriGC::RegisterForFinalization(int gen, Object* obj)
{
    SatoriObject* so = (SatoriObject*)obj;
    _ASSERTE(so->RawGetMethodTable()->HasFinalizer());

    if (so->IsExternal())
    {
        // noop
        return true;
    }

    if (so->IsFinalizationSuppressed())
    {
        so->UnSuppressFinalization();
        return true;
    }
    else
    {
        SatoriRegion* region = so->ContainingRegion();
        if (region->Generation() == 3)
        {
            // no need to register immortal objects
            return true;
        }

        return region->RegisterForFinalization(so);
    }
}

int SatoriGC::GetLastGCPercentTimeInGC()
{
    return m_heap->Recycler()->GetPercentTimeInGcSinceLastGc();
}

size_t SatoriGC::GetLastGCGenerationSize(int gen)
{
    return m_heap->Recycler()->GetOccupancy(gen);
}

// FastGCFunctions::is_in_gc_heap. The VM calls this with words that need not be object references:
// tagged references (see Thread::IsObjRefValid), interior pointers, and with conservative stack
// scanning every word on every stack (see GCToEEInterface::GcScanRoots). The page map covers only the
// address space in SATORI_ADDRESS_SPACE_BITS, so anything above it is not in the heap and must not be
// looked up, and the low bits, which may hold a tag, are ignored.
bool IsInHeap(void* context, void* object)
{
    size_t address = (size_t)object;
    if (address >= ((size_t)1 << SATORI_ADDRESS_SPACE_BITS))
    {
        return false;
    }

    return SatoriHeap::IsInHeap(address & ~(size_t)(sizeof(size_t) - 1));
}

void CheckEscapeSatori(Object** dst, Object* ref)
{
    SatoriObject* obj = (SatoriObject*)ref;
    if (!obj || obj->IsExternal())
        return;

    // we should be the owner of the region to care about escapes
    SatoriRegion* region = obj->ContainingRegion();
    if (region->IsEscapeTrackedByCurrentThread())
    {
        if ((((size_t)dst ^ (size_t)ref) < Satori::REGION_SIZE_GRANULARITY) &&
            !(region->IsExposed((SatoriObject**)dst)))
        {
            // if assigning to the same region and location is not marked then
            // this is a trivial local assignment and nothing needs escaping.
            return;
        }

        region->EscapeRecursively(obj);
    }
}

void ErectWriteBarrier(void* context, Object **dst, Object* ref)
{
    SatoriObject* obj = (SatoriObject*)ref;
    if (!obj || obj->IsExternal())
        return;

    SatoriHeap *pHeap = ((SatoriGC*)context)->GetHeap();
    SatoriRecycler *pRecycler = pHeap->Recycler();

    // if the barrier does not ask for cards, we are done.
    if (!pRecycler->CardsAreNeeded())
        return;

    // check for obj in the same region or in gen2
    if ((((size_t)dst ^ (size_t)obj) < Satori::REGION_SIZE_GRANULARITY) ||
        (obj->ContainingRegion()->Generation() == 2))
    {
        // such reference needs no card, unless the concurrent marker must see the write.
        // NB: the asm barriers are already published as concurrent while the barrier is still
        //     being switched, so the switching state must count as concurrent here too.
        if (!pRecycler->IsBarrierConcurrent(/* includeSwitching */ true))
            return;
    }

    SatoriPage* page = pHeap->PageForAddressChecked((size_t)dst);
    if (!page)
        return;

    if (!pRecycler->IsBarrierConcurrent(/* includeSwitching */ true))
    {
        page->SetCardForAddressConcurrent((size_t)dst);
        // recheck - the barrier could turn concurrent while we were setting the card.
        if (!pRecycler->IsBarrierConcurrent(/* includeSwitching */ true))
            return;
    }

    page->DirtyCardForAddressConcurrent((size_t)dst);
}

void BulkMoveWithWriteBarrier(void* context, void* dst, const void* src, size_t byteCount)
{
    ((SatoriGC*)context)->BulkMoveWithWriteBarrier(dst, src, byteCount);
}

void SatoriGC::GetFastGCFunctions(FastGCFunctions* functions)
{
    functions->context = this;
    functions->write_barrier = &ErectWriteBarrier;
    functions->is_in_gc_heap = &IsInHeap;
    functions->pre_store = &CheckEscapeSatori;
    functions->bulk_move_with_write_barrier = &::BulkMoveWithWriteBarrier;
}

extern "C" void RhpAssignRef(Object **dst, Object *ref);
extern "C" void RhpCheckedAssignRef(Object **dst, Object *ref);
extern "C" uint8_t RhpAssignRef_End;
extern "C" uint8_t RhpCheckedAssignRef_End;
extern "C" uint8_t RhpCheckedAssignRefAVLocation;
extern "C" uint8_t RhpAssignRefAVLocation;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap;

#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
// The variants of RhpAssignRef, which the EE runs in its place when the GC asks for them (see GCWriteBarrierVariant,
// GetAssignRefVariant and writebarrier.asm). RhpAssignRef itself is the SATORI_DYNAMIC variant.
extern "C" uint8_t RhpCheckedEntry;
extern "C" uint8_t RhpAssignRef_SATORI_DYNAMIC2;
extern "C" uint8_t RhpAssignRef_SATORI_DYNAMIC2_End;
extern "C" uint8_t RhpCheckedEntry_SATORI_DYNAMIC2;
extern "C" uint8_t RhpAssignRefAVLocation_SATORI_DYNAMIC2;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap_SATORI_DYNAMIC2;
extern "C" uint8_t RhpAssignRef_SATORI;
extern "C" uint8_t RhpAssignRef_SATORI_End;
extern "C" uint8_t RhpCheckedEntry_SATORI;
extern "C" uint8_t RhpAssignRefAVLocation_SATORI;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap_SATORI;
extern "C" uint8_t RhpAssignRef_SATORI2;
extern "C" uint8_t RhpAssignRef_SATORI2_End;
extern "C" uint8_t RhpCheckedEntry_SATORI2;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap_SATORI2;
extern "C" uint8_t RhpAssignRef_SATORI_CONCURRENT;
extern "C" uint8_t RhpAssignRef_SATORI_CONCURRENT_End;
extern "C" uint8_t RhpCheckedEntry_SATORI_CONCURRENT;
extern "C" uint8_t RhpAssignRefAVLocation_SATORI_CONCURRENT;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap_SATORI_CONCURRENT;
extern "C" uint8_t RhpAssignRef_SATORI_CONCURRENT2;
extern "C" uint8_t RhpAssignRef_SATORI_CONCURRENT2_End;
extern "C" uint8_t RhpCheckedEntry_SATORI_CONCURRENT2;
extern "C" uint8_t RhpAssignRefAVLocation_SATORI_CONCURRENT2;
extern "C" uint8_t RhpAssignRefAVLocationNotHeap_SATORI_CONCURRENT2;
#endif // defined(TARGET_AMD64) || defined(TARGET_ARM64)

static uintptr_t avLocations[] = 
{ 
    (uintptr_t)&RhpCheckedAssignRefAVLocation,
    (uintptr_t)&RhpAssignRefAVLocation,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap,
#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
    // The variants run in place of RhpAssignRef.
    (uintptr_t)&RhpAssignRefAVLocation_SATORI_DYNAMIC2,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap_SATORI_DYNAMIC2,
    (uintptr_t)&RhpAssignRefAVLocation_SATORI,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap_SATORI,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap_SATORI2,
    (uintptr_t)&RhpAssignRefAVLocation_SATORI_CONCURRENT,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap_SATORI_CONCURRENT,
    (uintptr_t)&RhpAssignRefAVLocation_SATORI_CONCURRENT2,
    (uintptr_t)&RhpAssignRefAVLocationNotHeap_SATORI_CONCURRENT2,
#endif
    0
};

// The assembly write barriers cache the values of these globals (card table, card bundle table,
// address of the write barrier state) directly in patchable slots embedded in their own code, instead of
// referencing the globals by address -- on amd64 this is the immediate operand of a MOV
// instruction, on arm64 it is a co-located literal-pool entry -- so the cached values remain
// correct no matter where the barrier code is copied to (a PC-relative reference to the actual
// global could otherwise end up out of range once the code is copied to a dynamically allocated
// buffer). The labels below mark those slots; see GCWriteBarrierPatchableValue in gcinterface.h
// and UpdateCustomWriteBarrierGlobals in writebarriermanager.cpp, which keeps them in sync with
// the globals' current values.
#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
extern "C" uint8_t PatchableValue_CheckedAssignRef_CardBundleTable;
#if FEATURE_SATORI_EXTERNAL_OBJECTS
extern "C" uint8_t PatchableValue_AssignRef_CardBundleTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_DYNAMIC2_CardBundleTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CardBundleTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI2_CardBundleTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CONCURRENT_CardBundleTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CONCURRENT2_CardBundleTable;
#endif
#if defined(TARGET_ARM64)
extern "C" uint8_t PatchableValue_AssignRef_BarrierState;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_DYNAMIC2_BarrierState;
#else
extern "C" uint8_t PatchableValue_AssignRef_BarrierStateAddress;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_DYNAMIC2_BarrierStateAddress;
#endif
extern "C" uint8_t PatchableValue_AssignRef_CardTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_DYNAMIC2_CardTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CardTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CONCURRENT_CardTable;
extern "C" uint8_t PatchableValue_AssignRef_SATORI_CONCURRENT2_CardTable;

extern "C" uint32_t* g_gc_card_table;
extern "C" uint32_t* g_gc_card_bundle_table;
extern "C" uint8_t* g_write_barrier_state;

#if defined(TARGET_ARM64)
// The barriers that read the barrier state have the state itself in their literal pool. The EE patches it in
// StompWriteBarrier, before ToggleWriteBarrier makes a change of the state while EE runs visible to all threads,
// and the barriers read it with a single load.
#define PATCHABLE_BARRIER_STATE(prefix) { &prefix##BarrierState, &g_write_barrier_state }
#else
// The barriers that read the barrier state find it at this address. On AMD64 it is the immediate of an instruction,
// which is patched only once, since EE may run the barrier when the state changes.
static uint8_t** s_writeBarrierStateAddress = &g_write_barrier_state;
#define PATCHABLE_BARRIER_STATE(prefix) { &prefix##BarrierStateAddress, &s_writeBarrierStateAddress }
#endif

static GCWriteBarrierPatchableValue assignRefPatchableValues[] =
{
    { &PatchableValue_CheckedAssignRef_CardBundleTable, &g_gc_card_bundle_table },
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_CardBundleTable, &g_gc_card_bundle_table },
#endif
    PATCHABLE_BARRIER_STATE(PatchableValue_AssignRef_),
    { &PatchableValue_AssignRef_CardTable, &g_gc_card_table },
    { nullptr, nullptr }
};

static GCWriteBarrierPatchableValue assignRefDynamic2PatchableValues[] =
{
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_SATORI_DYNAMIC2_CardBundleTable, &g_gc_card_bundle_table },
#endif
    PATCHABLE_BARRIER_STATE(PatchableValue_AssignRef_SATORI_DYNAMIC2_),
    { &PatchableValue_AssignRef_SATORI_DYNAMIC2_CardTable, &g_gc_card_table },
    { nullptr, nullptr }
};

static GCWriteBarrierPatchableValue assignRefSatoriPatchableValues[] =
{
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_SATORI_CardBundleTable, &g_gc_card_bundle_table },
#endif
    { &PatchableValue_AssignRef_SATORI_CardTable, &g_gc_card_table },
    { nullptr, nullptr }
};

static GCWriteBarrierPatchableValue assignRefSatori2PatchableValues[] =
{
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_SATORI2_CardBundleTable, &g_gc_card_bundle_table },
#endif
    { nullptr, nullptr }
};

static GCWriteBarrierPatchableValue assignRefConcurrentPatchableValues[] =
{
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_SATORI_CONCURRENT_CardBundleTable, &g_gc_card_bundle_table },
#endif
    { &PatchableValue_AssignRef_SATORI_CONCURRENT_CardTable, &g_gc_card_table },
    { nullptr, nullptr }
};

static GCWriteBarrierPatchableValue assignRefConcurrent2PatchableValues[] =
{
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    { &PatchableValue_AssignRef_SATORI_CONCURRENT2_CardBundleTable, &g_gc_card_bundle_table },
#endif
    { &PatchableValue_AssignRef_SATORI_CONCURRENT2_CardTable, &g_gc_card_table },
    { nullptr, nullptr }
};

enum AssignRefVariant
{
    ASSIGN_REF_SATORI_DYNAMIC2,
    ASSIGN_REF_SATORI,
    ASSIGN_REF_SATORI2,
    ASSIGN_REF_SATORI_CONCURRENT,
    ASSIGN_REF_SATORI_CONCURRENT2,
    ASSIGN_REF_VARIANT_COUNT
};

// The sizes are set by InitializeAssignRefVariants.
static GCWriteBarrierVariant s_assignRefVariants[ASSIGN_REF_VARIANT_COUNT] =
{
    { &RhpAssignRef_SATORI_DYNAMIC2, 0, assignRefDynamic2PatchableValues },
    { &RhpAssignRef_SATORI, 0, assignRefSatoriPatchableValues },
    { &RhpAssignRef_SATORI2, 0, assignRefSatori2PatchableValues },
    { &RhpAssignRef_SATORI_CONCURRENT, 0, assignRefConcurrentPatchableValues },
    { &RhpAssignRef_SATORI_CONCURRENT2, 0, assignRefConcurrent2PatchableValues },
};

static void InitializeAssignRefVariants()
{
    uint8_t* const ends[ASSIGN_REF_VARIANT_COUNT] =
    {
        &RhpAssignRef_SATORI_DYNAMIC2_End,
        &RhpAssignRef_SATORI_End,
        &RhpAssignRef_SATORI2_End,
        &RhpAssignRef_SATORI_CONCURRENT_End,
        &RhpAssignRef_SATORI_CONCURRENT2_End,
    };

#ifdef _DEBUG
    uint8_t* const checkedEntries[ASSIGN_REF_VARIANT_COUNT] =
    {
        &RhpCheckedEntry_SATORI_DYNAMIC2,
        &RhpCheckedEntry_SATORI,
        &RhpCheckedEntry_SATORI2,
        &RhpCheckedEntry_SATORI_CONCURRENT,
        &RhpCheckedEntry_SATORI_CONCURRENT2,
    };

    // The EE copies the helpers with their alignment within a cache line, the variants rely on that.
    _ASSERTE((uintptr_t)&RhpCheckedAssignRef % 64 == 0);
    _ASSERTE((uintptr_t)&RhpAssignRef % 64 == 0);
#endif

    for (int i = 0; i < ASSIGN_REF_VARIANT_COUNT; i++)
    {
        GCWriteBarrierVariant* variant = &s_assignRefVariants[i];
        variant->AssignRefSize = (uintptr_t)ends[i] - (uintptr_t)variant->AssignRef;

        // A variant replaces RhpAssignRef, and RhpCheckedAssignRef jumps to RhpCheckedEntry in whichever one runs.
        _ASSERTE(variant->AssignRefSize <= (uintptr_t)&RhpAssignRef_End - (uintptr_t)&RhpAssignRef);
        _ASSERTE((uintptr_t)checkedEntries[i] - (uintptr_t)variant->AssignRef == (uintptr_t)&RhpCheckedEntry - (uintptr_t)&RhpAssignRef);
    }
}
#endif // defined(TARGET_AMD64) || defined(TARGET_ARM64)

// The variant of RhpAssignRef for the barrier state (see GCWriteBarrierVariant), which the EE runs until the GC
// changes the state with EE suspended again, or null for RhpAssignRef itself, which reads the state.
// isFullGc tells whether the GC that marks concurrently is a full GC, for BARRIER_STATE_CONCURRENT.
const GCWriteBarrierVariant* SatoriGC::GetAssignRefVariant(int barrierState, bool isFullGc)
{
#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
    // Without concurrent GC the barrier state changes only while EE is suspended, when the GC switches the variant
    // too, thus the variant does not need to check the state. Otherwise the state may become concurrent while EE runs,
    // and the variant must read it.
    bool isStateStable = !SatoriUtil::IsConcurrentEnabled();
    switch (barrierState)
    {
    case SatoriRecycler::BARRIER_STATE_CONCURRENT:
        // A full GC marks through objects of any generation, while a gen1 GC does not need cards for tenured ones.
        return &s_assignRefVariants[isFullGc ? ASSIGN_REF_SATORI_CONCURRENT2 : ASSIGN_REF_SATORI_CONCURRENT];
    case SatoriRecycler::BARRIER_STATE_SKIPPING_CARDS:
        // The next GC is a full GC, thus cards are not needed until the GC marks concurrently.
        return &s_assignRefVariants[isStateStable ? ASSIGN_REF_SATORI2 : ASSIGN_REF_SATORI_DYNAMIC2];
    default:
        _ASSERTE(barrierState == SatoriRecycler::BARRIER_STATE_NOT_CONCURRENT);
        return isStateStable ? &s_assignRefVariants[ASSIGN_REF_SATORI] : nullptr;
    }
#else
    return nullptr;
#endif
}

void SatoriGC::GetAssignRefFunctions(void** assignRef, size_t* assignRefSize, void** assignRefChecked, size_t* assignRefCheckedSize, uintptr_t** avLocationsList, GCWriteBarrierPatchableValue** patchableValues)
{
    *assignRef = (void*)&RhpAssignRef;
    // RhpAssignRef has room for its variants.
    *assignRefSize = (uintptr_t)&RhpAssignRef_End - (uintptr_t)&RhpAssignRef;
    *assignRefChecked = (void*)&RhpCheckedAssignRef;
    *assignRefCheckedSize = (uintptr_t)&RhpCheckedAssignRef_End - (uintptr_t)&RhpCheckedAssignRef;
    *avLocationsList = avLocations;
#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
    *patchableValues = assignRefPatchableValues;
#else
    *patchableValues = nullptr;
#endif
}

GCHeapType SatoriGC::GetGCHeapType()
{
    return GC_HEAP_CUSTOM;
}

// The most that the heap may commit, from the settings, computed the same way as in the stock GC, or 0 for no limit.
// (see gc_heap::compute_hard_limit and gc_heap::compute_memory_settings)
// Satori has one heap for the objects of all kinds, so the limits for the SOH, LOH and POH limit their sum.
// Returns false for the settings that the stock GC rejects.
static bool ComputeHardLimit(uint64_t totalPhysicalMem, bool isRestricted, size_t* hardLimit)
{
    uint64_t limit = (uint64_t)GCConfig::GetGCHeapHardLimit();
    uint64_t limitSoh = (uint64_t)GCConfig::GetGCHeapHardLimitSOH();
    uint64_t limitLoh = (uint64_t)GCConfig::GetGCHeapHardLimitLOH();
    uint64_t limitPoh = (uint64_t)GCConfig::GetGCHeapHardLimitPOH();

    if (limitSoh || limitLoh || limitPoh)
    {
        if (!limitSoh || !limitLoh)
        {
            return false;
        }
    }
    else
    {
        uint32_t percentSoh = (uint32_t)GCConfig::GetGCHeapHardLimitSOHPercent();
        uint32_t percentLoh = (uint32_t)GCConfig::GetGCHeapHardLimitLOHPercent();
        uint32_t percentPoh = (uint32_t)GCConfig::GetGCHeapHardLimitPOHPercent();
        if (percentSoh || percentLoh || percentPoh)
        {
            if (percentSoh == 0 || percentSoh >= 100 ||
                percentLoh == 0 || percentLoh >= 100 ||
                percentPoh >= 100 ||
                percentSoh + percentLoh + percentPoh >= 100)
            {
                return false;
            }

            limitSoh = totalPhysicalMem * percentSoh / 100;
            limitLoh = totalPhysicalMem * percentLoh / 100;
            limitPoh = totalPhysicalMem * percentPoh / 100;
        }
    }

    if (limitSoh)
    {
        // The stock GC allows no POH limit only with large pages, which Satori does not use.
        if (!limitPoh)
        {
            return false;
        }

        limit = limitSoh + limitLoh + limitPoh;
    }

    if (!limit)
    {
        uint32_t percent = (uint32_t)GCConfig::GetGCHeapHardLimitPercent();
        if (percent > 0 && percent < 100)
        {
            limit = totalPhysicalMem * percent / 100;
        }
    }

#ifdef HOST_64BIT
    // In a container, with no limit configured, the heap may commit 75% of the container's memory.
    if (!limit && isRestricted)
    {
        limit = max((uint64_t)20 * 1024 * 1024, totalPhysicalMem * 75 / 100);
    }
#else
    (void)isRestricted;
    if (limit > SIZE_MAX)
    {
        return false;
    }
#endif // HOST_64BIT

    *hardLimit = (size_t)limit;
    return true;
}

HRESULT SatoriGC::Initialize()
{
    g_totalPhysicalMem = SatoriUtil::PhysicalMemoryLimit(&g_isRestrictedPhysicalMem);
    GCConfig::SetGCHighMemPercent(SatoriUtil::HighMemoryPercent());
    GCConfig::SetLOHThreshold(GetLOHThreshold());

    size_t hardLimit;
    if (!ComputeHardLimit(g_totalPhysicalMem, g_isRestrictedPhysicalMem, &hardLimit))
    {
        GCToEEInterface::LogErrorToHost("The GC heap hard limit settings are not valid, check the GCHeapHardLimit settings.");
        return CLR_E_GC_BAD_HARD_LIMIT;
    }

    // what GC.GetConfigurationVariables reports, same as in the stock GC
    GCConfig::SetGCHeapHardLimit((int64_t)hardLimit);

#if defined(TARGET_AMD64) || defined(TARGET_ARM64)
    // ahead of the heap, the recycler asks for a variant of RhpAssignRef when it initializes
    InitializeAssignRefVariants();
#endif

    SatoriUtil::Initialize();
    SatoriObject::Initialize();
#ifdef _DEBUG
    SatoriRegion::InitializeEscapeStub();
#endif
    m_heap = SatoriHeap::Create(hardLimit);
    if (m_heap == nullptr || !SatoriHandlePartitioner::Initialize(m_heap->Allocator()))
    {
        return E_OUTOFMEMORY;
    }

    m_waitForGCEvent = new (nothrow) GCEvent;
    if (!m_waitForGCEvent)
    {
        return E_OUTOFMEMORY;
    }

    if (!m_waitForGCEvent->CreateManualEventNoThrow(TRUE))
    {
        return E_FAIL;
    }

    // After everything that can fail, so that a failed initialization does not leave the thread behind.
    m_heap->Recycler()->StartTrimmer();
    return S_OK;
}

// actually checks if object is considered reachable as a result of a marking phase.
bool SatoriGC::IsPromoted(Object* object)
{
    SatoriObject* o = (SatoriObject*)object;

    // objects outside of the collected generation (including null) are considered marked.
    // (existing behavior)
    return o == nullptr ||
        o->IsExternal() ||
        o->IsMarkedOrOlderThan(m_heap->Recycler()->GetCondemnedGeneration());
}

bool SatoriGC::IsPromoted2(Object* object, bool bVerifyNextHeader)
{
    return IsPromoted(object);
}

bool SatoriGC::IsHeapPointer(void* object, bool small_heap_only)
{
    //small_heap_only is unused - there is no special heap for large objects.
    return SatoriHeap::IsInHeap((size_t)object);
}

unsigned SatoriGC::GetCondemnedGeneration()
{
    return m_heap->Recycler()->GetCondemnedGeneration();
}

bool SatoriGC::IsGCInProgressHelper(bool bConsiderGCStart)
{
    return m_gcInProgress;
}

unsigned SatoriGC::GetGcCount()
{
    if (!m_heap)
    {
        return 0;
    }

    return (unsigned)(int)m_heap->Recycler()->GetCollectionCount(/*gen*/ 1);
}

bool SatoriGC::IsThreadUsingAllocationContextHeap(gc_alloc_context* acontext, int thread_number)
{
    // we just return true if given context has not been scanned for the current scan ticket. 
    int currentScanTicket = m_heap->Recycler()->GetRootScanTicket();
    int threadScanTicket = VolatileLoadWithoutBarrier(&acontext->alloc_count);
    if (threadScanTicket != currentScanTicket)
    {
        if (Interlocked::CompareExchange(&acontext->alloc_count, currentScanTicket, threadScanTicket) == threadScanTicket)
        {
            m_heap->Recycler()->MaybeAskForHelp();
            return true;
        }
    }

    return false;
}

bool SatoriGC::IsEphemeral(Object* object)
{
    return WhichGeneration(object) != GetMaxGeneration();
}

uint32_t SatoriGC::WaitUntilGCComplete(bool bConsiderGCStart)
{
    //bConsiderGCStart does not apply for Satori
    if (m_gcInProgress)
    {
        _ASSERTE(m_waitForGCEvent->IsValid());
        return m_waitForGCEvent->Wait(INFINITE, FALSE);
    }

    return NOERROR;
}

void SatoriGC::FixAllocContext(gc_alloc_context* acontext, void* arg, void* heap)
{
    // this is only called when thread is terminating and about to clear its context.
    // NB: it is called on the terminating thread itself.
    SatoriAllocationContext* context = (SatoriAllocationContext*)acontext;
    m_heap->Allocator()->CloseNoGcSmallContextOnThreadExit(context);
    context->Deactivate(m_heap->Recycler(), /*detach*/ true);
    m_heap->Allocator()->PublishAllocatedBytesOnThreadExit(context);
}

void SatoriGC::SetGCInProgress(bool fInProgress)
{
    m_gcInProgress = fInProgress;
}

bool SatoriGC::RuntimeStructuresValid()
{
    // N/A
    return true;
}

void SatoriGC::SetSuspensionPending(bool fSuspensionPending)
{
    // N/A
    // noop, it makes no difference.
}

void SatoriGC::SetYieldProcessorScalingFactor(float yieldProcessorScalingFactor)
{
    // N/A
}

void SatoriGC::Shutdown()
{
    m_shuttingDown = true;
    m_heap->Recycler()->ShutDown();
}

size_t SatoriGC::GetLastGCStartTime(int generation)
{
    return m_heap->Recycler()->GetGcStartMillis(generation);
}

// This is used internally in some strange AddMemoryPressure heuristics.
// I am not completely sure what we need to return here.
// We will return the last pause time in msec. Although it may often be 0 in Satori.
size_t SatoriGC::GetLastGCDuration(int generation)
{
    return m_heap->Recycler()->GetGcDurationMillis(generation);
}

size_t SatoriGC::GetNow()
{
    return m_heap->Recycler()->GetNowMillis();
}

Object* SatoriGC::Alloc(gc_alloc_context* acontext, size_t size, uint32_t flags)
{
    SatoriRecycler* recycler = m_heap->Recycler();
    size_t trimCount = recycler->GetTrimCount();
    Object* result = m_heap->Allocator()->Alloc((SatoriAllocationContext*)acontext, size, flags);
    if (result == nullptr && !(flags & GC_ALLOC_IMMORTAL))
    {
        // Out of memory. Same as in the stock GC, compact and release all free memory, and try once more before giving up.
        // The allocation may have done that already, (see CheckMemoryBeforeAlloc) and inside a no-GC region nothing is collected.
        // (see CollectBeforeOutOfMemory)
        // Not for an object larger than the limit, nothing that a GC frees can make room for that.
        size_t hardLimit = m_heap->HardLimit();
        if (size < (hardLimit != 0 ? hardLimit : g_totalPhysicalMem))
        {
            recycler->CollectBeforeOutOfMemory(trimCount);
            result = m_heap->Allocator()->Alloc((SatoriAllocationContext*)acontext, size, flags);
        }
    }

    return result;
}

void SatoriGC::PublishObject(uint8_t* obj)
{
    SatoriObject* so = (SatoriObject*)obj;
    SatoriRegion* region = so->ContainingRegion();

    // we do not attach huge regions to thread contexts,
    // but the region is not parseable until the object has a MethodTable,
    // so we delay taking the region out of generation -1 and passing to recycler
    // until we get here.
    if (region->Size() > Satori::REGION_SIZE_GRANULARITY)
    {
        _ASSERTE(!region->IsAttachedToAllocatingOwner() && region->Generation() == -1);
        so->UnsetUnfinished();

        // promote to gen2 and take out of -1, since now the region is parseable
        region->SetGenerationRelease(2);
        region->SetOccupancy(so->Size(), 1);
        m_heap->Recycler()->AddTenuredRegion(region);

        // the region has seen no writes, so no need to worry about cards.
        // unless the obj has a collectible type.
        // in such case we simulate retroactive write by dirtying the card for the MT location.
        if (so->RawGetMethodTable()->Collectible())
        {
            region->ContainingPage()->DirtyCardForAddressConcurrent(so->Start());
        }
    }
    else if (so->IsUnfinished())
    {
        region->DecrementUnfinishedAlloc();
        so->UnsetUnfinished();
    }

    _ASSERTE(!so->IsUnfinished());
}

void SatoriGC::SetWaitForGCEvent()
{
    m_waitForGCEvent->Set();
}

void SatoriGC::ResetWaitForGCEvent()
{
    m_waitForGCEvent->Reset();
}

bool SatoriGC::IsLargeObject(Object* pObj)
{
    // N/A
    return false;
}

void SatoriGC::ValidateObjectMember(Object* obj)
{
    // NYI
}

Object* SatoriGC::NextObj(Object* object)
{
    // N/A
    return nullptr;
}

Object* SatoriGC::GetContainingObject(void* pInteriorPtr, bool fCollectedGenOnly)
{
    SatoriRegion* region = m_heap->RegionForAddressChecked((size_t)pInteriorPtr);
    if (!region)
    {
        return nullptr;
    }

    // With conservative stack reporting the pointer may be stale, and point into a region that is not in use (in the cache, for one).
    // It has no objects to look for, as in SatoriRecycler::MarkFn<true>.
    if (SatoriUtil::IsConservativeMode() && region->Generation() < 0)
    {
        return nullptr;
    }

    if (fCollectedGenOnly &&
        region->Generation() > m_heap->Recycler()->GetCondemnedGeneration())
    {
        return nullptr;
    }

    return region->FindObject((size_t)pInteriorPtr);
}

void SatoriGC::DiagWalkObject(Object* obj, walk_fn fn, void* context)
{
    if (obj == nullptr)
    {
        return;
    }

    bool keepWalking = true;
    ((SatoriObject*)obj)->ForEachObjectRef(
        [&](SatoriObject** ref)
        {
            if (keepWalking && *ref != nullptr)
            {
                keepWalking = fn(*ref, context);
            }
        },
        /* includeCollectibleAllocator */ true
    );
}

void SatoriGC::DiagWalkObject2(Object* obj, walk_fn2 fn, void* context)
{
    if (obj == nullptr)
    {
        return;
    }

    bool keepWalking = true;
    ((SatoriObject*)obj)->ForEachObjectRef(
        [&](SatoriObject** ref)
        {
            if (keepWalking && *ref != nullptr)
            {
                keepWalking = fn(obj, (uint8_t**)ref, context);
            }
        },
        /* includeCollectibleAllocator */ true
    );
}

void SatoriGC::DiagWalkHeap(walk_fn fn, void* context, int gen_number, bool walk_large_object_heap_p)
{
    SatoriRecycler* recycler = m_heap->Recycler();
    if (!recycler->IsBlockingPhase())
    {
        STRESS_LOG0(LF_GC, LL_WARNING, "DiagWalkHeap requires a blocking collection.\n");
        _ASSERTE(!"DiagWalkHeap requires a blocking collection.");
        return;
    }
    recycler->WaitForTrimmerToStop();
    _ASSERTE(gen_number >= 0 && gen_number <= max_generation);

    // Satori has no separate large-object heap to select.
    UNREFERENCED_PARAMETER(walk_large_object_heap_p);

    bool keepWalking = true;
    m_heap->ForEachPageUntil(
        [&](SatoriPage* page)
        {
            page->ForEachRegion(
                [&](SatoriRegion* region)
                {
                    int generation = region->Generation();
                    if (!keepWalking || generation < 0 ||
                        (gen_number < max_generation && generation > gen_number))
                    {
                        return;
                    }

                    _ASSERTE(!region->IsAllocating());
                    // Objects start only in the first granule; a huge object's tail may be uncommitted.
                    size_t limit = region->Start() + Satori::REGION_SIZE_GRANULARITY;
                    for (SatoriObject* object = region->FirstObject(); object->Start() < limit; object = object->Next())
                    {
                        if (!object->IsFree() && !fn(object, context))
                        {
                            keepWalking = false;
                            break;
                        }
                    }
                }
            );
            return !keepWalking;
        }
    );
}

void SatoriGC::DiagWalkSurvivorsWithType(void* gc_context, record_surv_fn fn, void* diag_context, walk_surv_type type, int gen_number)
{
    // NYI
}

void SatoriGC::DiagWalkFinalizeQueue(void* gc_context, fq_walk_fn fn)
{
    // NYI
}

void SatoriGC::DiagScanFinalizeQueue(fq_scan_fn fn, ScanContext* context)
{
    ScanContext localContext;
    if (context == nullptr)
    {
        context = &localContext;
    }

    context->thread_number = 0;
    m_heap->FinalizationQueue()->ForEachObjectRef(
        [&](SatoriObject** ref)
        {
            fn((Object**)ref, context, 0);
        }
    );
}

void SatoriGC::DiagScanHandles(handle_scan_fn fn, int gen_number, ScanContext* context)
{
    GCScan::GcScanHandlesForProfilerAndETW(gen_number, context, fn);
}

void SatoriGC::DiagScanDependentHandles(handle_scan_fn fn, int gen_number, ScanContext* context)
{
    GCScan::GcScanDependentHandlesForProfilerAndETW(gen_number, context, fn);
}

void SatoriGC::DiagDescrGenerations(gen_walk_fn fn, void* context)
{
    // NYI
}

void SatoriGC::DiagTraceGCSegments()
{
    // NYI
}

bool SatoriGC::StressHeap(gc_alloc_context* acontext)
{
    // N/A
    return false;
}

segment_handle SatoriGC::RegisterFrozenSegment(segment_info* pseginfo)
{
    // N/A
    // non-null means success;
#if FEATURE_SATORI_EXTERNAL_OBJECTS
    return (segment_handle)1;
#else
    return NULL;
#endif
}

void SatoriGC::UnregisterFrozenSegment(segment_handle seg)
{
    // N/A
}

void SatoriGC::UpdateFrozenSegment(segment_handle seg, uint8_t* allocated, uint8_t* committed)
{
    // N/A
}

bool SatoriGC::IsInFrozenSegment(Object* object)
{
    // is never collected (immortal)
    SatoriObject* so = (SatoriObject*)object;
    if (so->IsExternal())
    {
        return true;
    }

    return (unsigned)so->ContainingRegion()->Generation() == 3;
}

void SatoriGC::ControlEvents(GCEventKeyword keyword, GCEventLevel level)
{
    GCEventStatus::Set(GCEventProvider_Default, keyword, level);
}

void SatoriGC::ControlPrivateEvents(GCEventKeyword keyword, GCEventLevel level)
{
    GCEventStatus::Set(GCEventProvider_Private, keyword, level);
}

int SatoriGC::GetNumberOfHeaps()
{
    return SatoriHandlePartitioner::PartitionCount();
}

int SatoriGC::GetHomeHeapNumber()
{
    // only used to pick the handle table for a new handle
    return SatoriHandlePartitioner::NewHandlePartition();
}

size_t SatoriGC::GetPromotedBytes(int heap_index)
{
    // NYI
    return 0;
}

void SatoriGC::GetMemoryInfo(uint64_t* highMemLoadThresholdBytes, uint64_t* totalAvailableMemoryBytes, uint64_t* lastRecordedMemLoadBytes, uint64_t* lastRecordedHeapSizeBytes, uint64_t* lastRecordedFragmentationBytes, uint64_t* totalCommittedBytes, uint64_t* promotedBytes, uint64_t* pinnedObjectCount, uint64_t* finalizationPendingCount, uint64_t* index, uint32_t* generation, uint32_t* pauseTimePct, bool* isCompaction, bool* isConcurrent, uint64_t* genInfoRaw, uint64_t* pauseInfoRaw, int kind)
{
    LastRecordedGcInfo* lastGcInfo = m_heap->Recycler()->GetLastGcInfo((gc_kind)kind);

    uint64_t totalLimit = g_totalPhysicalMem;
    *highMemLoadThresholdBytes = totalLimit * SatoriUtil::HighMemoryPercent() / 100;
    size_t hardLimit = m_heap->HardLimit();
    *totalAvailableMemoryBytes = hardLimit != 0 ? hardLimit : totalLimit;

    uint32_t memLoad = GetMemoryLoad();
    *lastRecordedMemLoadBytes = memLoad * totalLimit / 100;

    *lastRecordedHeapSizeBytes = GetTotalBytesInUse();
    *finalizationPendingCount = GetNumberOfFinalizable();

    *lastRecordedFragmentationBytes = 0;
    *totalCommittedBytes = m_heap->GetBytesCommitted();
    *promotedBytes = 0;
    *pinnedObjectCount = 0;
    *index = lastGcInfo->m_index;
    *generation = lastGcInfo->m_condemnedGeneration;
    // this is %% spent in STW from the moment of GC initialization, in wall-clock terms.
    *pauseTimePct = lastGcInfo->m_pausePercentage;
    *isCompaction = lastGcInfo->m_compaction;
    *isConcurrent = lastGcInfo->m_concurrent;
    *genInfoRaw = 0;
    for (int i = 0; i < 2; i++)
    {
        // convert it to 100-ns units that TimeSpan needs.
        pauseInfoRaw[i] = (uint64_t)(lastGcInfo->m_pauseDurations[i]) * 10;
    }
}

static uint32_t g_memLoad;
static size_t g_memLoadMsec;

uint32_t SatoriGC::GetMemoryLoad()
{
    size_t time = GetNow();

    // limit querying frequency to once per 16 msec.
    if ((time >> 4) != (g_memLoadMsec >> 4))
    {
        uint64_t availPhysical, availPage;
        GCToOSInterface::GetMemoryStatus(g_isRestrictedPhysicalMem ? g_totalPhysicalMem : 0, &g_memLoad, &availPhysical, &availPage);
        g_memLoadMsec = time;
    }

    return g_memLoad;
}

void SatoriGC::DiagGetGCSettings(EtwGCSettingsInfo* etw_settings)
{
    // NYI
}

unsigned int SatoriGC::GetGenerationWithRange(Object* object, uint8_t** ppStart, uint8_t** ppAllocated, uint8_t** ppReserved)
{
    // NYI
    return WhichGeneration(object);
}

int64_t SatoriGC::GetTotalPauseDuration()
{
    return (m_heap->Recycler()->GetGcAccumulatingDurationMillis(0)
        + m_heap->Recycler()->GetGcAccumulatingDurationMillis(1)
        + m_heap->Recycler()->GetGcAccumulatingDurationMillis(2)) * 10;
}

void SatoriGC::EnumerateConfigurationValues(void* context, ConfigurationValueFunc configurationValueFunc)
{
    GCConfig::EnumerateConfigurationValues(context, configurationValueFunc);
    configurationValueFunc(context, "SatoriGC", "SatoriGC", GCConfigurationType::Boolean, true);
}

bool SatoriGC::CheckEscapeSatoriRange(size_t dst, size_t src, size_t len)
{
    // Assigning outside of the heap (most likely to stack) is handled by the callers.
    // Nothing can be formally shared that way, so there is nothing to escape
    // and no ordering contract to worry about.
    _ASSERTE(SatoriHeap::IsInHeap(dst));

    SatoriRegion* curRegion = (SatoriRegion*)GCToEEInterface::GetAllocContext()->gc_reserved_1;
    if (!curRegion || !curRegion->IsEscapeTracking())
    {
        // not tracking escapes, not a local assignment.
        return false;
    }

    return curRegion->CheckEscapeRange(dst, src, len);
}

void SatoriGC::SetCardsAfterBulkCopy(size_t dst, size_t src, size_t len)
{
    SatoriPage* page = m_heap->PageForAddressChecked(dst);
    if (page)
    {
        SatoriRecycler* recycler = m_heap->Recycler();
        if (!recycler->IsBarrierConcurrent(/* includeSwitching */ true))
        {
            page->SetCardsForRangeConcurrent(dst, dst + len);
        }

        if (recycler->IsBarrierConcurrent(/* includeSwitching */ true))
        {
            page->DirtyCardsForRangeConcurrent(dst, dst + len);
        }
    }
}

void SatoriGC::BulkMoveWithWriteBarrier(void* dst, const void* src, size_t byteCount)
{
    // callers filter out empty and trivial moves
    _ASSERTE(dst != src);
    _ASSERTE(byteCount != 0);

    // callers handle the case when the destination is not in the heap
    _ASSERTE(SatoriHeap::IsInHeap((size_t)dst));

    // Make sure everything is pointer aligned
    _ASSERTE(((size_t)dst & (sizeof(size_t) - 1)) == 0);
    _ASSERTE(((size_t)src & (sizeof(size_t) - 1)) == 0);
    _ASSERTE(((size_t)byteCount & (sizeof(size_t) - 1)) == 0);

    // nonzero and pointer-aligned, thus at least one pointer in size
    _ASSERTE(byteCount >= sizeof(size_t));

    bool localAssignment = CheckEscapeSatoriRange((size_t)dst, (size_t)src, byteCount);
    if (!localAssignment)
    {
#if !defined(TARGET_X86) && !defined(TARGET_AMD64)
        MemoryBarrier();
#endif
    }

    // Copy with size_t granularity, so that references are never torn.
    // The ranges may overlap, so the direction matters - when moving to a lower
    // address we must copy forward, otherwise backward.
    // NB: the comparison is unsigned, so nonoverlapping cases pass either check.
    if ((size_t)dst - (size_t)src >= byteCount)
    {
        SatoriUtil::ForwardGCSafeCopy(dst, src, byteCount);
    }
    else
    {
        SatoriUtil::BackwardGCSafeCopy(dst, src, byteCount);
    }

    // A thread-local assignment needs no cards.
    if (localAssignment || !m_heap->Recycler()->CardsAreNeeded())
    {
        return;
    }

    SetCardsAfterBulkCopy((size_t)dst, (size_t)src, byteCount);
}

int SatoriGC::RefreshMemoryLimit()
{
    // The physical memory that DOTNET_GCTotalPhysicalMemory sets does not change, and as in the stock GC, neither does the limit.
    if (GCConfig::GetGCTotalPhysicalMemory() != 0)
    {
        return refresh_success;
    }

    bool isRestricted;
    uint64_t totalPhysicalMem = SatoriUtil::PhysicalMemoryLimit(&isRestricted);

    GCConfig::RefreshHeapHardLimitSettings();
    refresh_memory_limit_status status = refresh_success;
    size_t hardLimit;
    if (!ComputeHardLimit(totalPhysicalMem, isRestricted, &hardLimit))
    {
        status = refresh_hard_limit_invalid;
    }
    else if (!m_heap->TrySetHardLimit(hardLimit))
    {
        status = refresh_hard_limit_too_low;
    }
    else
    {
        g_totalPhysicalMem = totalPhysicalMem;
        g_isRestrictedPhysicalMem = isRestricted;
        // after the new limit is set (see InvalidateMemoryCheck)
        m_heap->Recycler()->InvalidateMemoryCheck();
    }

    // what GC.GetConfigurationVariables reports: the limit in force, also when the new settings are rejected. (see Initialize)
    GCConfig::SetGCHeapHardLimit((int64_t)m_heap->HardLimit());
    return (int)status;
}

enable_no_gc_region_callback_status SatoriGC::EnableNoGCRegionCallback(NoGCRegionCallbackFinalizerWorkItem* callback, uint64_t callback_threshold)
{
    return m_heap->Recycler()->EnableNoGcRegionCallback(callback, callback_threshold);
}

FinalizerWorkItem* SatoriGC::GetExtraWorkForFinalization()
{
    return m_heap->Recycler()->TakeFinalizerWork();
}

uint64_t SatoriGC::GetGenerationBudget(int generation)
{
    // same as Mono impl
    // avoid IDE0060: Remove unused parameter 'generation'
    return -1 + 0 * generation;
}

size_t SatoriGC::GetLOHThreshold()
{
    return max((size_t)GCConfig::GetLOHThreshold(), LARGE_OBJECT_SIZE);
}

void SatoriGC::DiagWalkHeapWithACHandling(walk_fn fn, void *context, int gen_number, bool walk_large_object_heap_p)
{
}

void SatoriGC::NullBridgeObjectsWeakRefs(size_t length, void* unreachableObjectHandles)
{
#ifdef FEATURE_JAVAMARSHAL
    Ref_NullBridgeObjectsWeakRefs(length, unreachableObjectHandles);
#else
    assert(false);
#endif
}
