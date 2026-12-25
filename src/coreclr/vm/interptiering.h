// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _INTERPTIERING_H_
#define _INTERPTIERING_H_

#if defined(FEATURE_INTERPRETER) && !defined(DACCESS_COMPILE)

// Two-step compilation of interpreted methods. The interpreter's own compiler compiles a method when it is first
// called; it is fast and supports everything. Its bytecode counts calls and loop iterations. Methods that run often
// are compiled again by the optimizing compiler (see InterpreterJitManager::GetOptimizingCompiler), which also produces
// bytecode. The new bytecode replaces the old one for the calls that start after that. Frames that already run keep
// the old bytecode, which stays allocated as long as the method does.
//
// This has nothing to do with TieredCompilationManager, which needs a JIT and is disabled when methods are interpreted.
class InterpreterTieringManager
{
public:
    enum class Mode
    {
        Disabled = 0,
        Background = 1,  // compile on a background thread
        Synchronous = 2, // compile on the thread that runs the method: for testing, and for runtimes without threads
    };

    static void StaticInitialize();

    static Mode GetMode()
    {
        LIMITED_METHOD_CONTRACT;
        return s_mode;
    }

    // Called before the first method is compiled if there is no optimizing compiler
    static void Disable()
    {
        LIMITED_METHOD_CONTRACT;
        s_mode = Mode::Disabled;
    }

    // Whether DOTNET_InterpTieringExcludeAssemblies lists the assembly of the method. Its methods keep the bytecode of the
    // interpreter's own compiler, and they are not inlined into optimized methods.
    static bool IsExcluded(MethodDesc* pMD)
    {
        WRAPPER_NO_CONTRACT;
        return (s_pExcludedAssemblies != NULL) && s_pExcludedAssemblies->IsInList(pMD->GetModule()->GetAssembly()->GetSimpleName());
    }

    // Whether the first compilation of the code version should count calls and loop iterations
    static bool IsEligible(NativeCodeVersion codeVersion);

    // Called by the bytecode of a method when its count is reached. Returns true if the method has new bytecode already.
    static bool OnMethodHot(InterpMethod* pMethod);

private:
    struct WorkItem
    {
        WorkItem* pNext;
        MethodDesc* pMD;
        OBJECTHANDLE hLoaderAllocator; // weak handle for collectible assemblies, otherwise NULL
    };

    static void Enqueue(MethodDesc* pMD);
    static void CreateBackgroundWorker();
    static DWORD WINAPI BackgroundWorkerStart(LPVOID args);
    static void BackgroundWorkerMain(LPVOID args);
    static WorkItem* TakeWork();
    static void ProcessWorkItem(WorkItem* pItem);
    static void Optimize(MethodDesc* pMD);

    static Mode s_mode;
    static AssemblyNamesList* s_pExcludedAssemblies; // NULL if there are none
    static CrstStatic s_lock; // protects the fields below
    static CLREventStatic s_workAvailableEvent;
    static WorkItem* s_pFirst;
    static WorkItem* s_pLast;
    static bool s_isWorkerRunning;
};

#endif // FEATURE_INTERPRETER && !DACCESS_COMPILE

#endif // _INTERPTIERING_H_
