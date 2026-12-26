// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _INTERPEXEC_H_
#define _INTERPEXEC_H_

#include <interpretershared.h>
#include "interpframeallocator.h"

// Every thread that runs interpreted code reserves a stack of this size.
// Optimized bytecode has larger frames than unoptimized bytecode, because inlined methods bring their locals along,
// so recursion needs more than 1 MB to get as deep as before.
#ifdef HOST_64BIT
#define INTERP_STACK_SIZE (8 * 1024 * 1024)
#else
#define INTERP_STACK_SIZE (1024 * 1024)
#endif
#ifdef HOST_WINDOWS
// Committed memory counts towards the commit limit of the system even if it's never touched, so commit it in steps
#define INTERP_STACK_COMMIT_SIZE (1024 * 1024)
#else
#define INTERP_STACK_COMMIT_SIZE INTERP_STACK_SIZE
#endif
// The arguments of a call are written before the frame of the target is compared with pStackEnd.
// This much committed memory follows pStackEnd for them. A compiled caller that passes a larger struct by value
// can still write past the committed memory.
#define INTERP_STACK_SLACK_SIZE (64 * 1024)
#define INTERP_STACK_FRAGMENT_SIZE 4096
// Every interpreted call takes an InterpMethodContextFrame from the native stack. It is reused by later calls, but only given
// back when InterpExecMethod returns. So when they take this much, the next call starts another InterpExecMethod. Otherwise a
// deep recursion would leave too little of the native stack for later calls, and
// RuntimeHelpers.EnsureSufficientExecutionStack would fail even after it has returned.
#ifndef INTERP_FRAME_LIST_SIZE
#define INTERP_FRAME_LIST_SIZE (64 * 1024)
#endif

struct StackVal
{
    union
    {
        int32_t i;
        int64_t l;
        size_t s;
        float f;
        double d;
        void *o;
        void *p;
    } data;
};

typedef DPTR(struct InterpMethodContextFrame) PTR_InterpMethodContextFrame;
class InterpreterFrame;

struct InterpMethodContextFrame
{
    PTR_InterpMethodContextFrame pParent;
    PTR_InterpByteCodeStart startIp; // from startIp we can obtain InterpMethod and MethodDesc
    int8_t *pStack;
    int8_t *pRetVal;
    const int32_t *ip; // This ip is updated only when execution can leave the frame
    PTR_InterpMethodContextFrame pNext;

#ifndef DACCESS_COMPILE
    FORCEINLINE_NONDEBUG void ReInit(InterpMethodContextFrame *pParent, InterpByteCodeStart* startIp, int8_t *pRetVal, int8_t *pStack)
    {
        this->pParent = pParent;
        this->startIp = startIp;
        this->pRetVal = pRetVal;
        this->pStack = pStack;
        this->ip = NULL;
    }
#endif // DACCESS_COMPILE
};

struct InterpThreadContext
{
    PTR_INT8 pStackStart;
    // Frames have to end here. GrowStack moves it up to pStackMaxEnd.
    PTR_INT8 pStackEnd;

    // This stack pointer is the highest stack memory that can be used by the current frame. This does not
    // change throughout the execution of a frame and it is essentially the upper limit of the execution
    // stack pointer. It is needed when re-entering interp, to know from which address we can start using
    // stack, and also needed for the GC to be able to scan the stack.
    PTR_INT8 pStackPointer;

    // The thread that this context belongs to
    PTR_Thread pThread;

    // Where calls of methods that are not async leave the value of the register for a continuation
    Object* unusedContinuation;

    FrameDataAllocator frameDataAllocator;

    PTR_INT8 pStackMaxEnd;

    // Interpreted calls also take a little of the native stack, for InterpMethodContextFrame
    TADDR nativeStackLimit;
    size_t nativeStackReserve;

    // Set by a handler that returned to InterpExecMethod for another InterpMethodContextFrame, see interpexechandlers.h
    struct InterruptedHandler
    {
        void* pHandler;
        const int32_t* ip;
        InterpMethodContextFrame* pFrame;
        uint64_t words1;
        uint64_t words2;
    };
    InterruptedHandler interruptedHandler;

    // Commits more memory if a frame that ends at pFrameEnd doesn't fit. Returns false if the stack can't grow that far.
    bool EnsureStack(int8_t *pFrameEnd)
    {
        WRAPPER_NO_CONTRACT;
        return (pFrameEnd <= pStackEnd) || GrowStack(pFrameEnd);
    }
    bool GrowStack(int8_t *pFrameEnd);

    // Whether an address on the native stack is so close to its end that no more frames should be added
    bool IsNativeStackExhausted(void *address) const
    {
        LIMITED_METHOD_CONTRACT;
        return ((TADDR)address - nativeStackLimit) < nativeStackReserve;
    }

#ifdef DEBUGGING_SUPPORTED
    // Breakpoint bypass state. When the debugger wants the interpreter to skip
    // a breakpoint and execute the original opcode, it sets these fields.
    // Stored on thread context rather than frame context to avoid bloating
    // the hot InterpMethodContextFrame struct with debug-only fields.
    const int32_t *m_bypassAddress;   // Address of breakpoint to bypass (NULL = no bypass)
    int32_t        m_bypassOpcode;    // Original opcode to execute instead of INTOP_BREAKPOINT

    void SetBypass(const int32_t* address, int32_t opcode)
    {
        _ASSERTE(m_bypassAddress == NULL);
        m_bypassAddress = address;
        m_bypassOpcode = opcode;
    }

    void ClearBypass()
    {
        m_bypassAddress = NULL;
        m_bypassOpcode = 0;
    }

    bool HasBypass(const int32_t* address, int32_t* pOpcode) const
    {
        if (m_bypassAddress == address)
        {
            if (pOpcode != NULL)
                *pOpcode = m_bypassOpcode;
            return true;
        }
        return false;
    }
#endif // DEBUGGING_SUPPORTED

    InterpThreadContext(Thread *pThread);
    ~InterpThreadContext();
};

struct ExceptionClauseArgs
{
    // Address of the exception clause IR code
    const int32_t *ip;
    // Frame in which context the exception clause is executed
    InterpMethodContextFrame *pFrame;
    // Set to true if the exception clause is a filter
    bool isFilter;
    // The exception object passed to the filter or catch clause
    OBJECTREF throwable;
};

// Has to run before bytecode is published
void InterpInitialize();

// The value that the slot of an opcode has in published bytecode, see InterpGetOpcode
int32_t InterpEncodeOpcode(InterpOpcode opcode);

// Encodes the opcodes of bytecode that is about to be published
void InterpEncodeOpcodes(InterpByteCodeStart* pCode);

// Undoes the combination of instructions in published bytecode, so that every instruction can have a breakpoint. Other
// threads can run the method meanwhile. Has to be called before the method has a breakpoint, and not on two threads at once.
void InterpSeparateInstructions(InterpByteCodeStart* pCode);

void InterpExecMethod(InterpreterFrame *pInterpreterFrame, InterpMethodContextFrame *pFrame, InterpThreadContext *pThreadContext, ExceptionClauseArgs *pExceptionClauseArgs = NULL);
EXTERN_C FCDECL2(ContinuationObject*, AsyncHelpers_ResumeInterpreterContinuation, ContinuationObject* cont, uint8_t* resultStorage);

extern "C" void LookupUnmanagedCallersOnlyMethodByName(const char* fullQualifiedTypeName, const char* methodName, MethodDesc** ppMD);
extern "C" void* ExecuteInterpretedMethodFromUnmanaged(MethodDesc* pMD, int8_t* args, size_t argSize, int8_t* ret, PCODE callerIp);
#ifdef TARGET_WASMARCH
extern "C" void* GetR2RNativeCodeForUnmanagedCallersOnly(MethodDesc* pMD);
#endif // TARGET_WASMARCH

CallStubHeader *CreateNativeToInterpreterCallStub(InterpMethod* pInterpMethod);

void InvokeManagedMethod(MethodDesc *pMD, int8_t *pArgs, int8_t *pRet, PCODE target, Object** pContinuationRet);

void InterpDispatchCache_ReclaimAll();
void InterpDispatchCache_ClearForLoaderAllocator(LoaderAllocator* pLoaderAllocator);

#endif // _INTERPEXEC_H_
