// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "gcenv.h"
#include "immix_block.h"
#include "lxr_collection_policy.h"
#include "lxr_heap_sizing.h"

#ifndef DLLEXPORT
#ifdef _MSC_VER
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT __attribute__((visibility("default")))
#endif
#endif

namespace
{
#ifdef HOST_64BIT
    constexpr uintptr_t TestDataStart = UINT64_C(0x0000000200000000);
    constexpr size_t TestDataSize = 2 * ImmixBlockGeometry::BlockBytes;
#endif

    bool IsSuccess(
        SideMetadataResult result,
        ImmixBlockOperationStatus status,
        ImmixBlockOperationStatus expectedStatus)
    {
        return (result == SideMetadataResult::Success) && (status == expectedStatus);
    }

    int32_t CheckPauseBorrowing()
    {
        LxrCollectionPolicy policy;
        for (LxrPauseKind kind : {LxrPauseKind::RefCount, LxrPauseKind::InitialMark,
                LxrPauseKind::FinalMark, LxrPauseKind::Full})
        {
            for (bool young : {false, true})
            {
                for (bool mature : {false, true})
                {
                    size_t expected = (young ? 16 : 0) +
                        (mature && kind != LxrPauseKind::RefCount ? 2 : 0);
                    if (policy.PauseReservedPages(kind, young, mature, 32768, 4097, 4096) != expected ||
                        policy.PauseReservedPages(kind, young, mature, 0, 4097, 4096) !=
                            (mature && kind != LxrPauseKind::RefCount ? 2 : 0))
                    {
                        return 101;
                    }
                }
            }
        }
        if (policy.PauseReservedPages(LxrPauseKind::Full, true, true, SIZE_MAX, SIZE_MAX, 1) != SIZE_MAX)
        {
            return 102;
        }

        constexpr size_t MiB = size_t{1} << 20;
        struct CeilingCase
        {
            size_t reservation;
            size_t policy;
            size_t floor;
            size_t nonFree;
            size_t reserve;
            size_t expected;
        };
        const CeilingCase cases[] = {
            {1024 * MiB, 192 * MiB, 64 * MiB, 64 * MiB, 16 * MiB, 192 * MiB},
            {1024 * MiB, 192 * MiB, 192 * MiB, 192 * MiB, 16 * MiB, 208 * MiB},
            {1024 * MiB, 192 * MiB, 256 * MiB, 256 * MiB, 16 * MiB, 272 * MiB},
            {1024 * MiB, 192 * MiB, 144 * MiB, 192 * MiB, 16 * MiB, 208 * MiB},
            {1024 * MiB, 192 * MiB, 144 * MiB, 256 * MiB, 16 * MiB, 272 * MiB},
            {1024 * MiB, 192 * MiB, 144 * MiB, 128 * MiB, 16 * MiB, 192 * MiB},
            {1024 * MiB, 128 * MiB, 128 * MiB, 128 * MiB, 16 * MiB, 144 * MiB},
            {512 * MiB, 192 * MiB, 500 * MiB, 500 * MiB, 32 * MiB, 512 * MiB},
            {512 * MiB, 512 * MiB, 256 * MiB, 256 * MiB, 16 * MiB, 512 * MiB},
            {SIZE_MAX, 128 * MiB, SIZE_MAX - 7, 0, 16, SIZE_MAX},
            {SIZE_MAX, 128 * MiB, 0, SIZE_MAX - 7, 16, SIZE_MAX},
            {512 * MiB, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, 512 * MiB},
        };
        for (const CeilingCase& entry : cases)
        {
            if (LxrHeapSizer::BorrowCeilingBytes(
                    entry.reservation, entry.policy, entry.floor, entry.nonFree, entry.reserve) != entry.expected)
            {
                return 103;
            }
        }

        LxrHeapSizingConfiguration configuration;
        configuration.nurseryCapBytes = 16 * MiB;
        LxrHeapSizer sizer;
        sizer.Configure(configuration, 16 * MiB);
        size_t reserve = LxrHeapSizer::PolicyReserveBytes(1024 * MiB, 96 * MiB);
        if (reserve != 192 * MiB ||
            sizer.TargetCapacity(64 * MiB, 96 * MiB, reserve) != 112 * MiB ||
            sizer.TargetCapacity(256 * MiB, 96 * MiB, reserve) != 256 * MiB)
        {
            return 104;
        }
        return 0;
    }
}

extern "C" DLLEXPORT int32_t GC_ImmixBlockStateTest_Run()
{
    int32_t borrowing = CheckPauseBorrowing();
    if (borrowing != 0)
    {
        return borrowing;
    }
#ifndef HOST_64BIT
    LxrSideMetadataLayout unsupportedLayout;
    return LxrSideMetadataLayout::Create(1, &unsupportedLayout) ==
        SideMetadataResult::UnsupportedAddressSpace ? 0 : 1;
#else
    LxrSideMetadataLayout layout;
    if (LxrSideMetadataLayout::Create(1, &layout) != SideMetadataResult::Success)
    {
        return 2;
    }

    SideMetadataManager metadata;
    if (metadata.Initialize(&layout) != SideMetadataResult::Success)
    {
        return 3;
    }

    ImmixBlockManager blocks;
    if (blocks.Initialize(&metadata) != SideMetadataResult::Success)
    {
        return 4;
    }
    if (blocks.RegisterBlockRange(TestDataStart, TestDataSize) != SideMetadataResult::Success)
    {
        return 5;
    }

    constexpr uintptr_t Owner = 0x1234;
    ImmixBlockOperationStatus status;
    SideMetadataResult result = blocks.TryAcquire(
        TestDataStart,
        Owner,
        ImmixBlockAcquireKind::MutatorFresh,
        &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 6;
    }

    bool predicate;
    if ((blocks.IsNursery(TestDataStart, &predicate) != SideMetadataResult::Success) ||
        !predicate)
    {
        return 7;
    }
    result = blocks.TryReturn(TestDataStart, Owner, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 8;
    }
    result = blocks.StartGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 9;
    }
    result = blocks.TryPromoteInPlace(TestDataStart, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 10;
    }
    if ((blocks.IsGcReusing(TestDataStart, &predicate) != SideMetadataResult::Success) ||
        !predicate)
    {
        return 11;
    }
    result = blocks.Mark(TestDataStart, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 12;
    }
    result = blocks.SetReusable(TestDataStart, 1, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 13;
    }
    result = blocks.ReleaseGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 14;
    }

    bool logged;
    if ((blocks.TryLog(TestDataStart, &logged) != SideMetadataResult::Success) ||
        !logged)
    {
        return 15;
    }
    if ((blocks.TryLog(TestDataStart, &logged) != SideMetadataResult::Success) ||
        logged)
    {
        return 16;
    }
    if (blocks.Unlog(TestDataStart) != SideMetadataResult::Success)
    {
        return 17;
    }

    for (size_t cycle = 0; cycle < 125; cycle++)
    {
        result = blocks.StartGcPause(&status);
        if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
        {
            return 18;
        }
        result = blocks.ReleaseGcPause(&status);
        if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
        {
            return 18;
        }
    }
    if (blocks.GetGlobalPhaseEpoch() != 253)
    {
        return 19;
    }
    result = blocks.StartGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 20;
    }
    result = blocks.ReleaseGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 20;
    }
    if (blocks.GetGlobalPhaseEpoch() != ImmixBlockManager::InitialPhaseEpoch)
    {
        return 21;
    }

    uint8_t blockEpoch;
    if ((blocks.GetBlockPhaseEpoch(TestDataStart, &blockEpoch) != SideMetadataResult::Success) ||
        (blockEpoch != 0))
    {
        return 22;
    }

    blocks.Shutdown();
    metadata.Shutdown();
    return 0;
#endif
}
