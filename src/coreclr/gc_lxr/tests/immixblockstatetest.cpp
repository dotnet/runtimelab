// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "gcenv.h"
#include "immix_block.h"
#include "lxr_completion_counter.h"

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

    bool HasState(ImmixBlockManager& blocks, uintptr_t block, ImmixBlockState expectedState)
    {
        ImmixBlockState state;
        uint8_t unavailableLines;
        return (blocks.GetState(block, &state, &unavailableLines) == SideMetadataResult::Success) &&
            (state == expectedState);
    }

    // A lazy sweep may only change blocks while the mature sweep of its generation holds a release guard.
    LxrCompletionCallbackResult RegisterSweep(LxrMatureSweepContinuation* continuation, void* context)
    {
        return continuation->RegisterSweep(static_cast<LxrLazyCompletionRegistration*>(context)) ==
            LxrCompletionResult::Success
            ? LxrCompletionCallbackResult::Success
            : LxrCompletionCallbackResult::Failure;
    }

    LxrCompletionCallbackResult IgnoreOverallDrained(uint64_t, void*)
    {
        return LxrCompletionCallbackResult::Success;
    }
}

extern "C" DLLEXPORT int32_t GC_ImmixBlockStateTest_Run()
{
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

    // A mutator that fills every hole of a Reusable block leaves no free line. The lazy sweep after the next pause
    // must then make the block Unmarked so its old holes stop counting as reusable.
    constexpr uintptr_t FilledBlock = TestDataStart + ImmixBlockGeometry::BlockBytes;
    constexpr uint8_t FilledUnavailableLines = 28;
    result = blocks.TryAcquire(FilledBlock, Owner, ImmixBlockAcquireKind::MutatorFresh, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 23;
    }
    result = blocks.TryReturn(FilledBlock, Owner, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 24;
    }
    size_t reusableFreeLines = blocks.GetReusableFreeLines();
    result = blocks.StartGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 25;
    }
    result = blocks.TryPromoteInPlace(FilledBlock, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 26;
    }
    result = blocks.Mark(FilledBlock, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 27;
    }
    result = blocks.SetReusable(FilledBlock, FilledUnavailableLines, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 28;
    }
    result = blocks.ReleaseGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 29;
    }
    if (blocks.GetReusableFreeLines() !=
        reusableFreeLines + ImmixBlockGeometry::LinesPerBlock - FilledUnavailableLines)
    {
        return 30;
    }

    LxrLazyCompletionGenerationState completion;
    LxrLazyCompletionRegistration decrements;
    LxrLazyCompletionRegistration sweep;
    LxrBlockReleaseGuard guard;
    if ((completion.Initialize(1, RegisterSweep, IgnoreOverallDrained, &sweep, &decrements) !=
            LxrCompletionResult::Success) ||
        (completion.Seal(1) != LxrCompletionResult::Success) ||
        (decrements.Complete() != LxrCompletionResult::Success) ||
        (sweep.CreateReleaseGuard(&guard) != LxrCompletionResult::Success) ||
        !guard.IsValid())
    {
        return 31;
    }

    LxrBlockReleaseGuard invalidGuard;
    if (blocks.TryClearReusableLazily(FilledBlock, &invalidGuard, &status) != SideMetadataResult::InvalidArgument)
    {
        return 32;
    }
    result = blocks.TryAcquire(FilledBlock, Owner, ImmixBlockAcquireKind::MutatorReusable, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 33;
    }
    result = blocks.TryClearReusableLazily(FilledBlock, &guard, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Contended) ||
        !HasState(blocks, FilledBlock, ImmixBlockState::Reusable))
    {
        return 34;
    }
    result = blocks.TryReturn(FilledBlock, Owner, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 35;
    }
    result = blocks.TryClearReusableLazily(FilledBlock, &guard, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Stale) ||
        !HasState(blocks, FilledBlock, ImmixBlockState::Reusable))
    {
        return 36;
    }
    result = blocks.StartGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 37;
    }
    result = blocks.ReleaseGcPause(&status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated))
    {
        return 38;
    }
    result = blocks.TryClearReusableLazily(FilledBlock, &guard, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated) ||
        !HasState(blocks, FilledBlock, ImmixBlockState::Unmarked) ||
        (blocks.GetReusableFreeLines() != reusableFreeLines))
    {
        return 39;
    }
    result = blocks.TryClearReusableLazily(FilledBlock, &guard, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Unchanged))
    {
        return 40;
    }
    result = blocks.TryClearReusableLazily(TestDataStart, &guard, &status);
    if (!IsSuccess(result, status, ImmixBlockOperationStatus::Updated) ||
        !HasState(blocks, TestDataStart, ImmixBlockState::Unmarked) ||
        (blocks.GetReusableFreeLines() != 0))
    {
        return 41;
    }
    if (sweep.Complete() != LxrCompletionResult::Success)
    {
        return 42;
    }

    blocks.Shutdown();
    metadata.Shutdown();
    return 0;
#endif
}
