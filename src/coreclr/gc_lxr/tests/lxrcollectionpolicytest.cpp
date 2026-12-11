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
            Sweep(LxrPauseKind::Full, 40000, 0);
        }

        bool Sweep(LxrPauseKind pause, size_t occupiedPages, size_t evacuableFreePages)
        {
            ok &= policy.FinishLazySweep(
                pause, TotalPages, occupiedPages, false, true, true, SIZE_MAX, evacuableFreePages);
            return policy.CycleHint();
        }

        bool RefCount(size_t evacuableFreePages)
        {
            return Sweep(LxrPauseKind::RefCount, LivePages, evacuableFreePages);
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
        if (!p.ok) { return 5; }
        if (p.policy.FinishLazySweep(
                LxrPauseKind::RefCount, TotalPages, LivePages, false, true, true, SIZE_MAX, SIZE_MAX / 100 + 1))
        {
            return 6;
        }
        if (p.policy.FinishLazySweep(
                LxrPauseKind::RefCount, TotalPages, SIZE_MAX / 100, false, true, true, SIZE_MAX, LivePages + 1))
        {
            return 7;
        }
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
