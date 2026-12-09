// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "../lxr_collection_policy.h"

#ifndef DLLEXPORT
#ifdef _MSC_VER
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT __attribute__((visibility("default")))
#endif
#endif

namespace
{
    // A heap whose occupied pages match the live prediction: reference counting has freed every dead object and there
    // are no dead cycles, so only the evacuable free lines of Reusable blocks can start a trace. The default trace
    // threshold is 20% of the admitted pages.
    constexpr size_t TotalPages = 100000;
    constexpr size_t LivePages = 30000;
    constexpr size_t ThresholdPages = TotalPages / 5;

    struct Policy
    {
        LxrCollectionPolicy policy;
        bool ok = true;

        Policy()
        {
            LxrPolicyConfiguration configuration;
            policy.Configure(configuration);
            // From a zero prediction, a Full pause at 40,000 mature pages predicts (3 * 40,000 + 0) / 4 = 30,000 live
            // pages, so a later sweep at 30,000 mature pages has no dead cycles.
            Sweep(LxrPauseKind::Full, 40000, 0, true);
        }

        bool Sweep(LxrPauseKind pause, size_t maturePages, size_t evacuableFreePages, bool evacuatedBlocks = true)
        {
            ok &= policy.FinishLazySweep(
                pause, TotalPages, maturePages, false, true, true, SIZE_MAX, evacuableFreePages, evacuatedBlocks);
            return policy.CycleHint();
        }

        bool RefCount(size_t evacuableFreePages)
        {
            return Sweep(LxrPauseKind::RefCount, LivePages, evacuableFreePages);
        }

        bool FinalMark(size_t evacuableFreePages, bool evacuatedBlocks)
        {
            return Sweep(LxrPauseKind::FinalMark, LivePages, evacuableFreePages, evacuatedBlocks);
        }
    };
}

extern "C" DLLEXPORT int32_t GC_LxrCollectionPolicyTest_Run()
{
    {
        Policy p;
        // No dead cycles and no evacuable free lines: no trace.
        if (p.RefCount(0)) { return 1; }
        // Evacuable free lines alone start a trace at the threshold, and not below it.
        if (p.RefCount(ThresholdPages - 1)) { return 2; }
        if (!p.RefCount(ThresholdPages)) { return 3; }
        if (!p.ok) { return 4; }
    }
    {
        Policy p;
        // A trace that released no evacuated block does not start another trace for the free lines that it left.
        if (p.FinalMark(ThresholdPages, false)) { return 5; }
        if (p.RefCount(ThresholdPages)) { return 6; }
        // New evacuable free lines start one once they reach the threshold on their own.
        if (p.RefCount(2 * ThresholdPages - 1)) { return 7; }
        if (!p.RefCount(2 * ThresholdPages)) { return 8; }
        // A trace that released an evacuated block clears the suppression.
        if (!p.FinalMark(ThresholdPages, true)) { return 9; }
        if (!p.RefCount(ThresholdPages)) { return 10; }
        if (!p.ok) { return 11; }
    }
    return 0;
}
#ifdef LXR_POLICY_TEST_MAIN
#include <cstdio>
int main()
{
    int32_t result = GC_LxrCollectionPolicyTest_Run();
    std::printf("GC_LxrCollectionPolicyTest_Run=%d\n", result);
    return result;
}
#endif
