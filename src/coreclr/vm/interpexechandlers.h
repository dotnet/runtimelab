// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Turns the handlers of the interpreter loop into functions that jump to each other. Included by interpexec.cpp.
//
// In one large function, the compiler has to find registers for everything that hundreds of handlers use, and the code of one
// handler has an influence on all others. In small functions with fixed parameters, the state of the interpreter is in the
// same registers all the time. This needs guaranteed tail calls and a calling convention without callee-saved registers.

#ifndef _INTERPEXECHANDLERS_H_
#define _INTERPEXECHANDLERS_H_

#define HANDLER_FUNCTION __attribute__((preserve_none)) void

// loopStart is the last target of a loop, see INTOP_LOOP. words1 and words2 are the first four slots of the instruction, or what
// INTOP_GOTO passes to a shared part of several handlers.
#define HANDLER_PARAMETERS \
    const int32_t* currentIp, int8_t* stack, const char* firstHandler, InterpMethodContextFrame* pFrame, InterpMethod* pMethod, \
    InterpThreadContext* pThreadContext, InterpreterFrame* pInterpreterFrame, const int32_t* loopStart, uint64_t words1, uint64_t words2
#define HANDLER_ARGUMENTS ip, stack, firstHandler, pFrame, pMethod, pThreadContext, pInterpreterFrame, loopStart, words1, words2

typedef HANDLER_FUNCTION Handler(HANDLER_PARAMETERS);

// ip in a handler. Two loads for the opcode and three operands take less time than one load for each of them.
class HandlerIP
{
    const int32_t* m_ip;
    const uint64_t m_words1;
    const uint64_t m_words2;
    bool m_moved = false;

public:
    FORCEINLINE HandlerIP(const int32_t* ip, uint64_t words1, uint64_t words2)
        : m_ip(ip), m_words1(words1), m_words2(words2)
    {
    }

    FORCEINLINE operator const int32_t*() const { return m_ip; }

    FORCEINLINE int32_t operator[](int index) const
    {
        if (__builtin_constant_p(index) && (index >= 0) && (index < 4) && !m_moved)
        {
            return (int32_t)(((index < 2) ? m_words1 : m_words2) >> ((index & 1) * 32));
        }
        return m_ip[index];
    }

    FORCEINLINE HandlerIP& operator=(const int32_t* ip)
    {
        m_ip = ip;
        m_moved = true;
        return *this;
    }
    FORCEINLINE HandlerIP& operator+=(int count) { return *this = m_ip + count; }
    FORCEINLINE void operator++(int) { *this = m_ip + 1; }
};

FORCEINLINE uint64_t ReadBytecodeWords(const int32_t* ip)
{
    uint64_t words;
    memcpy(&words, ip, sizeof(words));
    return words;
}

#define HANDLER_LOCALS \
    [[maybe_unused]] HandlerIP ip(currentIp, words1, words2); \
    [[maybe_unused]] int32_t returnOffset, callArgsOffset, methodSlot; \
    [[maybe_unused]] bool frameNeedsTailcallUpdate, isGenericContinuation; \
    [[maybe_unused]] MethodDesc* targetMethod; \
    [[maybe_unused]] ExceptionClauseArgs* const pExceptionClauseArgs = pInterpreterFrame->GetExceptionClauseArgs(); \
    [[maybe_unused]] const TADDR frameListEnd = (TADDR)pInterpreterFrame - INTERP_FRAME_LIST_SIZE;

#define JUMP_TO_HANDLER(handler) [[clang::musttail]] return (handler)(HANDLER_ARGUMENTS)

#define INTOP_CASE(op) \
    } \
    static HANDLER_FUNCTION Handler_ ## op(HANDLER_PARAMETERS) \
    { \
        HANDLER_LOCALS

#define INTOP_NEXT \
    do \
    { \
        words1 = ReadBytecodeWords(ip); \
        words2 = ReadBytecodeWords(ip + 2); \
        JUMP_TO_HANDLER((Handler*)(firstHandler + ((uint32_t)words1 >> INTERP_OPCODE_BITS))); \
    } while (0)

// Runs the instruction at ip with a different opcode
#define INTOP_DISPATCH(op) \
    do \
    { \
        uint32_t opcode = (uint32_t)(op); \
        words1 = (ReadBytecodeWords(ip) >> 32 << 32) | opcode; \
        words2 = ReadBytecodeWords(ip + 2); \
        JUMP_TO_HANDLER((Handler*)(firstHandler + (opcode >> INTERP_OPCODE_BITS))); \
    } while (0)

// The method of the first frame returns, so InterpExecMethod does too
#define INTOP_RETURN do { pThreadContext->pStackPointer = pFrame->pStack; return; } while (0)

// Rare calls are in functions of their own, so the handlers don't need a native frame for them
#undef INTERP_THROW
#define INTERP_THROW(exType) do { words1 = (uint64_t)(exType); JUMP_TO_HANDLER(ThrowException); } while (0)

// PollThread calls the handler of the same instruction again. loopStart tells it that this has been done, because
// g_TrapReturningThreads can still be set.
#define POLLED ((const int32_t*)1)
#define INTOP_POLL() \
    do \
    { \
        if (UNLIKELY(g_TrapReturningThreads)) \
        { \
            if (loopStart != POLLED) \
            { \
                JUMP_TO_HANDLER(PollThread); \
            } \
            loopStart = NULL; \
        } \
    } while (0)

// Jumps to ip + offset. There is no conditional move in a conditional branch, so ip doesn't depend on the operands of the comparison.
#define INTOP_JUMP(offset) \
    do \
    { \
        const int32_t* target = ip + (offset); \
        __asm__ volatile(""); \
        ip = target; \
        INTOP_NEXT; \
    } while (0)

// The same for the branch at the end of a loop. The processor can't run the next iteration before it has the new ip, and that
// depends on ip and on the offset in the bytecode. With this comparison, which it predicts, the start of the loop comes from a
// register instead. The asm is volatile, so that the compiler does not merge both ways into a conditional select.
#define INTOP_LOOP(offset) \
    do \
    { \
        const int32_t* target = ip + (offset); \
        if (LIKELY(target == loopStart)) \
        { \
            __asm__ volatile("" : "=r"(target) : "0"(loopStart)); \
        } \
        else \
        { \
            loopStart = target; \
        } \
        ip = target; \
        INTOP_NEXT; \
    } while (0)

// Shared parts of several handlers are functions too. INTOP_GOTO passes the variables that they use.
#define INTOP_GOTO(label) INTOP_GOTO_ ## label
#define INTOP_LABEL(label) INTOP_LABEL_ ## label

// The parts that call targetMethod
#define INTOP_GOTO_CALL(function, isTailCall) \
    do \
    { \
        words1 = (uint64_t)targetMethod | ((isTailCall) ? 1 : 0); \
        words2 = (uint32_t)returnOffset | ((uint64_t)(uint32_t)callArgsOffset << 32); \
        JUMP_TO_HANDLER(function); \
    } while (0)
#define INTOP_GOTO_CALL_OR_TAILCALL_INTERP_METHOD INTOP_GOTO_CALL(CallMethod, frameNeedsTailcallUpdate)
#define INTOP_GOTO_CALL_INTERP_METHOD INTOP_GOTO_CALL(CallMethod, false)
#define INTOP_GOTO_CALL_INTERP_SLOT do { targetMethod = (MethodDesc*)pMethod->pDataItems[methodSlot]; INTOP_GOTO_CALL_INTERP_METHOD; } while (0)
#define INTOP_GOTO_PREPARE_AND_CALL_OR_TAILCALL_METHOD INTOP_GOTO_CALL(PrepareAndCallMethod, frameNeedsTailcallUpdate)
#define INTOP_GOTO_PREPARE_AND_CALL_METHOD INTOP_GOTO_CALL(PrepareAndCallMethod, false)
#define INTOP_GOTO_CALL_COMPILED_METHOD INTOP_GOTO_CALL(CallCompiledMethod, false)

#define INTOP_LABEL_CALL(function) \
    } \
    static NOINLINE HANDLER_FUNCTION function(HANDLER_PARAMETERS) \
    { \
        HANDLER_LOCALS \
        targetMethod = (MethodDesc*)(words1 & ~(uint64_t)1); \
        frameNeedsTailcallUpdate = (words1 & 1) != 0; \
        returnOffset = (int32_t)words2; \
        callArgsOffset = (int32_t)(words2 >> 32);
#define INTOP_LABEL_CALL_OR_TAILCALL_INTERP_METHOD INTOP_LABEL_CALL(CallMethod)
#define INTOP_LABEL_PREPARE_AND_CALL_OR_TAILCALL_METHOD INTOP_LABEL_CALL(PrepareAndCallMethod)
#define INTOP_LABEL_CALL_COMPILED_METHOD INTOP_LABEL_CALL(CallCompiledMethod)

// These start with the first slots of the instruction like a handler
#define INTOP_GOTO_CALLVIRT_OR_TAIL JUMP_TO_HANDLER(CallVirt)
#define INTOP_GOTO_CALLI_OR_TAIL JUMP_TO_HANDLER(CallI)
#define INTOP_GOTO_CALLDELEGATE_OR_TAIL JUMP_TO_HANDLER(CallDelegate)
#define INTOP_GOTO_HANDLE_CONTINUATION JUMP_TO_HANDLER(HandleContinuation)
#define INTOP_LABEL_OF_TWO(function, variable, op) \
    } \
    static NOINLINE HANDLER_FUNCTION function(HANDLER_PARAMETERS) \
    { \
        HANDLER_LOCALS \
        variable = (InterpGetOpcode((uint32_t)words1) == (op));
#define INTOP_LABEL_CALLVIRT_OR_TAIL INTOP_LABEL_OF_TWO(CallVirt, frameNeedsTailcallUpdate, INTOP_CALLVIRT_TAIL)
#define INTOP_LABEL_CALLI_OR_TAIL INTOP_LABEL_OF_TWO(CallI, frameNeedsTailcallUpdate, INTOP_CALLI_TAIL)
#define INTOP_LABEL_CALLDELEGATE_OR_TAIL INTOP_LABEL_OF_TWO(CallDelegate, frameNeedsTailcallUpdate, INTOP_CALLDELEGATE_TAIL)
#define INTOP_LABEL_HANDLE_CONTINUATION INTOP_LABEL_OF_TWO(HandleContinuation, isGenericContinuation, INTOP_HANDLE_CONTINUATION_GENERIC)

// The handlers have to be close to each other, see InitializeOpcodeSlots. With profile data, the compiler and the linker would
// otherwise move the frequent and the rare ones to different parts of the library.
#ifdef __APPLE__
#define HANDLER_SECTION __attribute__((section("__TEXT,__interp,regular,pure_instructions")))
#else
#define HANDLER_SECTION __attribute__((section(".text.interp")))
#endif
#define OPDEF(a,b,c,d,e,f) HANDLER_SECTION static Handler Handler_ ## a;
#include "intops.def"
#undef OPDEF
static Handler CallMethod, PrepareAndCallMethod, CallCompiledMethod, CallVirt, CallI, CallDelegate, HandleContinuation;

// A handler that needs another InterpMethodContextFrame returns to InterpExecMethod, which adds one and calls the handler again
#define INTOP_ENSURE_CHILD_FRAME(handler) \
    if (UNLIKELY(pFrame->pNext == NULL)) \
    { \
        pThreadContext->interruptedHandler = { (void*)&handler, currentIp, pFrame, words1, words2 }; \
        return; \
    }

static NOINLINE HANDLER_FUNCTION ThrowException(HANDLER_PARAMETERS)
{
    InterpThrow(pFrame, currentIp, (RuntimeExceptionKind)words1);
}

static NOINLINE HANDLER_FUNCTION PollThread(HANDLER_PARAMETERS)
{
    pFrame->ip = currentIp;
    InterpHandleThreadTrap();

    const int32_t* ip = currentIp;
    loopStart = POLLED;
    // Not the opcode at ip, which can be a breakpoint
    JUMP_TO_HANDLER((Handler*)(firstHandler + ((uint32_t)words1 >> INTERP_OPCODE_BITS)));
}

#endif // _INTERPEXECHANDLERS_H_
