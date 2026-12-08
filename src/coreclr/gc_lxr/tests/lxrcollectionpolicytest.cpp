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
    // are no dead cycles. 40% of the admitted pages are free lines of reusable blocks, which a trace can reclaim into
    // whole free blocks by evacuating the live objects of those blocks. Without a trace, those lines often stay
    // unused: single-line gaps are skipped, and large objects, large copies and returning memory to the OS need whole
    // free blocks.
    constexpr size_t TotalPages = 100000;
    constexpr size_t MaturePages = 50000;
    constexpr size_t FragmentedPages = 40000;

    bool CycleAfterSweep(bool traceFragmentation, size_t fragmentedPages)
    {
        LxrPolicyConfiguration configuration;
        configuration.traceFragmentation = traceFragmentation;
        LxrCollectionPolicy policy;
        policy.Configure(configuration);
        // A Full pause sets the live prediction to the mature pages.
        if (!policy.FinishLazySweep(LxrPauseKind::Full, TotalPages, MaturePages, false, true, true, SIZE_MAX, 0))
        {
            return false;
        }
        if (policy.CycleHint())
        {
            return true;
        }
        policy.FinishLazySweep(
            LxrPauseKind::RefCount, TotalPages, MaturePages, false, true, true, SIZE_MAX, fragmentedPages);
        return policy.CycleHint();
    }
}

extern "C" DLLEXPORT int32_t GC_LxrCollectionPolicyTest_Run()
{
    // Fragmentation alone starts a trace.
    if (!CycleAfterSweep(true, FragmentedPages)) { return 1; }
    // The previous trigger ignored it.
    if (CycleAfterSweep(false, FragmentedPages)) { return 2; }
    // Fragmentation below the trace threshold does not.
    if (CycleAfterSweep(true, TotalPages / 100)) { return 3; }
    // More fragmented pages than admitted pages must not overflow the percent math.
    if (!CycleAfterSweep(true, SIZE_MAX)) { return 4; }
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
