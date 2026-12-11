// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "gcenv.h"
#include "gcref.h"
#include "lxr_reference_counting.h"
#include "lxr_collection_policy.h"

#ifndef DLLEXPORT
#ifdef _MSC_VER
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT __attribute__((visibility("default")))
#endif
#endif

namespace
{
    struct BorrowContext
    {
        static constexpr size_t Blocks = 16;
        static constexpr uint32_t Timeout = 30000;
        LxrReferenceCounting engine;
        LxrCollectionPolicy policy;
        Object* roots[Blocks]{};
        LxrPauseKind kind = LxrPauseKind::RefCount;
        bool evacuateNursery = false;
        bool pin = true;
        size_t requestedPages = 0;
        LxrRcResult result = LxrRcResult::Success;

        static void Suspend(void* context)
        {
            BorrowContext* test = static_cast<BorrowContext*>(context);
            size_t headroom = 0;
            test->result = test->engine.GetDefragHeadroomBytes(&headroom);
            test->requestedPages = test->policy.PauseReservedPages(
                test->kind, test->evacuateNursery, true,
                test->engine.GetCleanNurseryBlocks() * ImmixBlockGeometry::BlockBytes,
                headroom, LxrLargeObjectSpace::PageBytes);
            test->engine.RequestBorrow(test->requestedPages);
        }

        static void Resume(bool, void*) {}

        static LxrRcResult Capture(LxrReferenceCounting* engine, void* context)
        {
            BorrowContext* test = static_cast<BorrowContext*>(context);
            for (Object* root : test->roots)
            {
                LxrRcResult result = test->pin ? engine->AddPinnedRoot(root) : LxrRcResult::Success;
                if (result == LxrRcResult::Success)
                {
                    result = engine->AddRoot(root);
                }
                if (result != LxrRcResult::Success)
                {
                    return result;
                }
            }
            return test->result;
        }

        static LxrRcResult Relocate(LxrReferenceCounting* engine, void* context)
        {
            BorrowContext* test = static_cast<BorrowContext*>(context);
            for (Object*& root : test->roots)
            {
                LxrRcResult result = engine->RelocateRoot(&root, false, test->pin);
                if (result != LxrRcResult::Success)
                {
                    return result;
                }
            }
            return LxrRcResult::Success;
        }
    };

    bool FillBorrowBlocks(BorrowContext* test, LxrRcMutator* mutator, Object* prototype)
    {
        constexpr size_t Block = ImmixBlockGeometry::BlockBytes;
        constexpr size_t ObjectBytes = 1024;
        for (size_t index = 0; index < BorrowContext::Blocks * Block / ObjectBytes; index++)
        {
            Object* object = nullptr;
            if (test->engine.Allocate(mutator, ObjectBytes, &object) != LxrRcResult::Success)
            {
                return false;
            }
            // Use a real pointer-free managed type rather than fabricating a MethodTable.
            memcpy(object, prototype, ObjectBytes - sizeof(uintptr_t));
            if (index % (Block / ObjectBytes) == 0)
            {
                test->roots[index / (Block / ObjectBytes)] = object;
            }
        }
        return true;
    }

    int32_t CheckTraceBorrowing(Object* prototype, bool evacuateNursery, bool grow, bool full)
    {
        constexpr size_t Block = ImmixBlockGeometry::BlockBytes;
        constexpr size_t ObjectBytes = 1024;
        if (prototype->GetSize() != ObjectBytes || prototype->GetGCSafeMethodTable()->ContainsGCPointers())
        {
            return 1;
        }
        BorrowContext test;
        test.evacuateNursery = evacuateNursery;
        LxrRcConfiguration configuration{
            BorrowContext::Blocks * Block, Block, 1, BorrowContext::Blocks, 1, 8};
        configuration.immixReservationBytes = 4 * configuration.immixBytes;
        configuration.overshootToSpace = true;
        configuration.evacuateNursery = evacuateNursery;
        configuration.evacuateMature = true;
        configuration.defragHeadroomPercent = 20;
        configuration.lazyDecrements = false;
        configuration.parallelPauseTrace = false;
        LxrPauseRuntimeAdapter runtime{BorrowContext::Suspend, BorrowContext::Resume, &test, true};
        LxrRcObjectModel model{};
        model.context = &test;
        model.finishRelocation = BorrowContext::Relocate;
        if (test.engine.Initialize(configuration, runtime, &model) != LxrRcResult::Success ||
            !test.engine.IsOvershootEnabled())
        {
            return 2;
        }
        // Model a fragmented heap that has already reached its sizing-policy ceiling.
        test.engine.SetBorrowCeiling(configuration.immixBytes);
        LxrRcMutator* mutator = nullptr;
        if (test.engine.AttachMutator(&test, &mutator) != LxrRcResult::Success)
        {
            return 3;
        }
        if (!FillBorrowBlocks(&test, mutator, prototype))
        {
            return 4;
        }
        // Pin only during promotion so that each original block becomes a sparse mature block.
        if (test.engine.Collect(BorrowContext::Capture, &test, BorrowContext::Timeout) != LxrRcResult::Success ||
            test.engine.Drain(BorrowContext::Timeout) != LxrRcResult::Success ||
            test.engine.GetImmixFreePages() != 0 || test.engine.GetCleanNurseryBlocks() != 0 ||
            test.engine.GetImmixCapacityBytes() != configuration.immixBytes)
        {
            return 5;
        }
        test.pin = false;
        if (test.engine.Collect(BorrowContext::Capture, &test, BorrowContext::Timeout) != LxrRcResult::Success ||
            test.engine.Drain(BorrowContext::Timeout) != LxrRcResult::Success ||
            test.requestedPages != 0 ||
            test.engine.GetOvershootMetric(LxrReferenceCounting::BorrowBytesLast) != 0)
        {
            return 6;
        }
        if (grow && test.engine.RequestImmixCapacity(configuration.immixBytes + Block) != LxrRcResult::Success)
        {
            return 7;
        }
        if (!full)
        {
            test.kind = LxrPauseKind::InitialMark;
            if (test.engine.HoldTrace(true) != LxrRcResult::Success ||
                test.engine.BeginTrace(BorrowContext::Capture, &test, BorrowContext::Timeout) != LxrRcResult::Success ||
                test.engine.DrainLazySweep(BorrowContext::Timeout) != LxrRcResult::Success ||
                test.requestedPages != 25 ||
                test.engine.GetOvershootMetric(LxrReferenceCounting::BorrowBytesLast) != (grow ? 3 : 4) * Block ||
                test.engine.GetOvershootMetric(LxrReferenceCounting::GiveBackBytesLast) != (grow ? 3 : 4) * Block ||
                test.engine.GetBorrowedBytes() != 0 ||
                test.engine.GetMatureMetrics().selectedBlocks != BorrowContext::Blocks)
            {
                return 8;
            }
            if (test.engine.HoldTrace(false) != LxrRcResult::Success)
            {
                return 9;
            }
        }
        Object* sources[BorrowContext::Blocks];
        memcpy(sources, test.roots, sizeof(sources));
        test.kind = full ? LxrPauseKind::Full : LxrPauseKind::FinalMark;
        LxrRcResult result = full
            ? test.engine.CollectFull(BorrowContext::Capture, &test, BorrowContext::Timeout)
            : test.engine.FinishTrace(BorrowContext::Capture, &test, BorrowContext::Timeout);
        if (result != LxrRcResult::Success || test.engine.Drain(BorrowContext::Timeout) != LxrRcResult::Success)
        {
            return 10;
        }
        LxrMatureMetrics mature = test.engine.GetMatureMetrics();
        if (test.requestedPages != 25 ||
            test.engine.GetOvershootMetric(LxrReferenceCounting::BorrowBytesLast) != (grow ? 3 : 4) * Block ||
            test.engine.GetImmixFloorBytes() != configuration.immixBytes + (grow ? Block : 0) ||
            mature.copiedObjects != BorrowContext::Blocks || mature.copiedBytes != BorrowContext::Blocks * ObjectBytes ||
            mature.copyFailures != 0 || mature.releasedBlocks != BorrowContext::Blocks ||
            test.engine.GetImmixFreePages() < BorrowContext::Blocks * Block / LxrLargeObjectSpace::PageBytes)
        {
            return 11;
        }
        for (size_t index = 0; index < BorrowContext::Blocks; index++)
        {
            if (test.roots[index] == sources[index] || test.engine.GetLiveObjectSize(test.roots[index]) != ObjectBytes)
            {
                return 12;
            }
        }
        return 0;
    }

    int32_t CheckNurseryBorrowing(Object* prototype)
    {
        constexpr size_t Block = ImmixBlockGeometry::BlockBytes;
        BorrowContext test;
        test.evacuateNursery = true;
        test.pin = false;
        LxrRcConfiguration configuration{
            BorrowContext::Blocks * Block, Block, 1, BorrowContext::Blocks, 1, 8};
        configuration.immixReservationBytes = 4 * configuration.immixBytes;
        configuration.overshootToSpace = true;
        configuration.evacuateNursery = true;
        configuration.evacuateMature = true;
        configuration.defragHeadroomPercent = 20;
        configuration.lazyDecrements = false;
        configuration.parallelPauseTrace = false;
        LxrPauseRuntimeAdapter runtime{BorrowContext::Suspend, BorrowContext::Resume, &test, true};
        LxrRcObjectModel model{};
        model.context = &test;
        model.finishRelocation = BorrowContext::Relocate;
        if (test.engine.Initialize(configuration, runtime, &model) != LxrRcResult::Success)
        {
            return 1;
        }
        test.engine.SetBorrowCeiling(configuration.immixBytes);
        LxrRcMutator* mutator = nullptr;
        if (test.engine.AttachMutator(&test, &mutator) != LxrRcResult::Success)
        {
            return 2;
        }
        if (!FillBorrowBlocks(&test, mutator, prototype))
        {
            return 3;
        }
        // Keep copied survivors above the floor, then fill every nursery block below it again.
        if (test.engine.Collect(BorrowContext::Capture, &test, BorrowContext::Timeout) != LxrRcResult::Success ||
            test.engine.Drain(BorrowContext::Timeout) != LxrRcResult::Success)
        {
            return 4;
        }
        if (test.engine.GetBorrowedBytes() == 0 || test.engine.GetCleanNurseryBlocks() != 0 ||
            test.engine.GetNonFreeBlocks() >= BorrowContext::Blocks)
        {
            return 5;
        }
        if (!FillBorrowBlocks(&test, mutator, prototype))
        {
            return 6;
        }
        if (test.engine.GetImmixFreePages() != 0 ||
            test.engine.GetCleanNurseryBlocks() != BorrowContext::Blocks)
        {
            return 7;
        }
        if (test.engine.Collect(BorrowContext::Capture, &test, BorrowContext::Timeout) != LxrRcResult::Success ||
            test.engine.Drain(BorrowContext::Timeout) != LxrRcResult::Success)
        {
            return 8;
        }
        if (test.requestedPages == 0 ||
            test.engine.GetOvershootMetric(LxrReferenceCounting::BorrowBytesLast) !=
                test.requestedPages * LxrLargeObjectSpace::PageBytes)
        {
            return 9;
        }
        return 0;
    }
}

extern "C" DLLEXPORT int32_t GC_LxrBorrowTest_Run(OBJECTHANDLE prototype)
{
    if (prototype == nullptr || *reinterpret_cast<Object**>(prototype) == nullptr)
    {
        return 1;
    }
    for (bool nursery : {false, true})
    {
        for (bool grow : {false, true})
        {
            for (bool full : {false, true})
            {
                int32_t result = CheckTraceBorrowing(*reinterpret_cast<Object**>(prototype), nursery, grow, full);
                if (result != 0)
                {
                    return 1000 * (nursery ? 2 : 1) + 100 * (grow ? 2 : 1) + 20 * (full ? 2 : 1) + result;
                }
            }
        }
    }
    int32_t result = CheckNurseryBorrowing(*reinterpret_cast<Object**>(prototype));
    return result == 0 ? 0 : 3000 + result;
}
