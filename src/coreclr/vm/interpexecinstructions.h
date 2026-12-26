// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The instructions that only access locals and memory, listed in interpinstructions.def, and their combinations, listed in
// interpcombinations.def. Included by interpexec.cpp. interpinstructionbodies.inl has the work of each instruction.
//
// A combined instruction does the work of two instructions that follow each other, without a dispatch between them. Only the
// opcode of the first one is different, everything else in the bytecode stays as it is. So each instruction still has its own
// address: an exception is thrown at the address of the instruction that causes it, a branch can go to the second instruction,
// and the debugger can split the combination again.
//
// Instruction_<opcode>::Run does the work of one instruction. It reads all its operands before it writes the result, which may
// be in the same slot.

#ifndef _INTERPEXECINSTRUCTIONS_H_
#define _INTERPEXECINSTRUCTIONS_H_

static FORCEINLINE bool IsNullAddress(char* address)
{
    return UNLIKELY((size_t)address < INTERP_NULL_AREA_SIZE);
}

// Copy 8 bytes and a TSecond. The two can overlap.
template <typename TSecond>
static FORCEINLINE void CopyStruct(void* destination, const void* source)
{
    int64_t first = *(const int64_t*)source;
    TSecond second = *(const TSecond*)((const int64_t*)source + 1);
    *(int64_t*)destination = first;
    *(TSecond*)((int64_t*)destination + 1) = second;
}

template <int Count>
static FORCEINLINE void CopySlots(int64_t* destination, const int64_t* source)
{
    int64_t values[Count];
    memcpy(values, source, sizeof(values));
    memcpy(destination, values, sizeof(values));
}

// Neighbouring 4-byte fields and the neighbouring slots of their values, copied one after the other
template <int Count, int ToStep, int FromStep>
static FORCEINLINE void CopyFields(int32_t* destination, const int32_t* source)
{
    destination[0] = source[0];
    destination[ToStep] = source[FromStep];
    if constexpr (Count > 2)
    {
        destination[2 * ToStep] = source[2 * FromStep];
    }
    if constexpr (Count > 3)
    {
        destination[3 * ToStep] = source[3 * FromStep];
    }
}

#if USE_INSTRUCTION_CLASSES

#if USE_HANDLER_FUNCTIONS
typedef HandlerIP InstructionPointer;
#else
typedef const int32_t* InstructionPointer;
#endif

struct NoResult
{
};

static constexpr RuntimeExceptionKind kNoException = kLastException;

enum class InstructionKind
{
    Other,
    Branch, // the last operand is the distance to the target
    Loop,   // a branch at the end of a loop, with a poll
    Return
};

// Start is the position of the instruction in the combination, Link the connection of the second instruction to the first one
// (see InterpCombinationLink), and TInput the type of the result of the first one. Store is false if only the second
// instruction uses that result.
template <int Start, int Link, typename TInput, bool Store>
struct InstructionOperands
{
    static constexpr int Position = Start;

    const InstructionPointer ip;
    int8_t* const stack;
    InterpMethodContextFrame* const pFrame;
    const TInput input;
    int32_t next; // the position of the next instruction, unless a branch is taken
    bool taken;
    char* address; // see CheckIndirect

    template <int Operand, typename T>
    FORCEINLINE T Var() const
    {
        if constexpr ((Link == INTERP_LINK_N) || (Operand != (Link & INTERP_LINK_OPERAND_MASK)))
        {
            return *(T*)(stack + ip[Start + Operand]);
        }
        else if constexpr (std::is_same<T, TInput>::value)
        {
            return input;
        }
        else
        {
            static_assert(!std::is_same<TInput, NoResult>::value, "The instruction before has no result");
            // The rest of a slot that the result does not fill is undefined, but the rest of a local can be in use.
            static_assert((sizeof(T) <= sizeof(TInput)) || ((Link & INTERP_LINK_KEEP) == 0), "The operand is larger than the result");
            T value = {};
            memcpy(&value, &input, sizeof(T) < sizeof(TInput) ? sizeof(T) : sizeof(TInput));
            return value;
        }
    }

    // For an operand that has several slots
    template <int Operand>
    FORCEINLINE int8_t* Slot() const
    {
        static_assert((Link == INTERP_LINK_N) || (Operand != (Link & INTERP_LINK_OPERAND_MASK)), "The result may not have been stored");
        return stack + Imm(Operand);
    }

    FORCEINLINE int32_t Imm(int operand) const
    {
        return ip[Start + operand];
    }

    template <typename T>
    FORCEINLINE T Result(T value) const
    {
        if constexpr (Store)
        {
            *(T*)(stack + ip[Start + 1]) = value;
        }
        return value;
    }

    FORCEINLINE NoResult Branch(bool condition)
    {
        taken = condition;
        return {};
    }

    template <int Operand>
    FORCEINLINE RuntimeExceptionKind CheckNotNull() const
    {
        return IsNullAddress(Var<Operand, char*>()) ? kNullReferenceException : kNoException;
    }

    // Reads the pointer in a field and leaves it in address. It must not be read again, another thread can change the field.
    template <int Operand>
    FORCEINLINE RuntimeExceptionKind CheckIndirect(int32_t offset)
    {
        char* base = Var<Operand, char*>();
        if (IsNullAddress(base))
        {
            return kNullReferenceException;
        }
        address = VolatileLoadWithoutBarrier((char**)(base + offset));
        return IsNullAddress(address) ? kNullReferenceException : kNoException;
    }

    template <int ArrayOperand, int IndexOperand>
    FORCEINLINE RuntimeExceptionKind CheckElement() const
    {
        ArrayBase* array = Var<ArrayOperand, ArrayBase*>();
        if (UNLIKELY(array == NULL))
        {
            return kNullReferenceException;
        }
        return UNLIKELY((Var<IndexOperand, uint32_t>() >= array->GetNumComponents())) ? kIndexOutOfRangeException : kNoException;
    }

    // The address base + index * sizeof(T) + offset
    template <int BaseOperand, int IndexOperand, typename T>
    FORCEINLINE T* Element(int32_t offset) const
    {
        return (T*)(Var<BaseOperand, char*>() + (size_t)Var<IndexOperand, uint32_t>() * sizeof(T) + offset);
    }
};

// The check is the exception that the instruction throws, or kNoException. Run is called after all checks have passed.
#define INSTRUCTION_OF_KIND(kind, name, check, ...) \
    struct Instruction_ ## name \
    { \
        static constexpr InstructionKind Kind = InstructionKind::kind; \
        static constexpr int Length = s_instructionLengths[INTOP_ ## name]; \
        template <typename Operands> static FORCEINLINE RuntimeExceptionKind Check(Operands& o) { return check; } \
        template <typename Operands> static FORCEINLINE auto Run(Operands& o) { __VA_ARGS__ } \
    };
#define VAR(operand, type) o.template Var<operand, type>()
#define LOCAL_SLOT(operand) o.template Slot<operand>()
#define IMM(operand) o.Imm(operand)
#define METHOD_FRAME o.pFrame
#define SET_RESULT(type, ...) return o.Result((type)(__VA_ARGS__));
#define STORE_RESULT(type, ...) o.Result((type)(__VA_ARGS__))
#define NO_RESULT return NoResult();
#define BRANCH_IF(...) return o.Branch(__VA_ARGS__);
#define CONTINUE_AT(position) o.next = Operands::Position + (position); return NoResult();
#define NO_CHECK kNoException
#define THROW_IF(condition, exception) (UNLIKELY((condition)) ? (exception) : kNoException)
#define NOT_NULL(operand) o.template CheckNotNull<operand>()
#define ELEMENT(array, index) (o.template CheckElement<array, index>())
#define ELEMENT_ADDRESS(base, index, type) o.template Element<base, index, type>(IMM(4))
#define INDIRECT_NOT_NULL(operand, offset) o.template CheckIndirect<operand>(IMM(offset))
#define INDIRECT_ADDRESS o.address
#include "interpinstructionbodies.inl"

struct InstructionEnd
{
    int32_t next; // the position of the next instruction, or of the one that throws
    bool taken;   // a branch whose last operand is the distance to the next instruction
    RuntimeExceptionKind exception;
};

// Runs the last or only instruction, except for the change of ip and of the frame
template <typename Instruction, int Start, int Link, typename TInput>
static FORCEINLINE InstructionEnd RunLastInstruction(InstructionPointer ip, int8_t* stack, InterpMethodContextFrame* pFrame, TInput input)
{
    InstructionOperands<Start, Link, TInput, /* Store */ true> operands = { ip, stack, pFrame, input, Start + Instruction::Length, false, nullptr };
    RuntimeExceptionKind exception = Instruction::Check(operands);
    if (exception != kNoException)
    {
        return { Start, false, exception };
    }
    Instruction::Run(operands);
    return { operands.next, operands.taken, kNoException };
}

template <typename Instruction>
struct SingleInstruction
{
    using First = Instruction;
    using Last = Instruction;
    static constexpr int LastPosition = 0;

    static FORCEINLINE InstructionEnd Run(InstructionPointer ip, int8_t* stack, InterpMethodContextFrame* pFrame)
    {
        return RunLastInstruction<Instruction, 0, INTERP_LINK_N>(ip, stack, pFrame, NoResult());
    }
};

template <typename FirstInstruction, int Link, typename SecondInstruction>
struct CombinedInstructions
{
    using First = FirstInstruction;
    using Last = SecondInstruction;
    static constexpr int LastPosition = First::Length;

    static FORCEINLINE InstructionEnd Run(InstructionPointer ip, int8_t* stack, InterpMethodContextFrame* pFrame)
    {
        static_assert(First::Kind == InstructionKind::Other, "The first instruction can't be a branch");
        constexpr bool store = (Link == INTERP_LINK_N) || ((Link & INTERP_LINK_KEEP) != 0);
        InstructionOperands<0, INTERP_LINK_N, NoResult, store> operands = { ip, stack, pFrame, NoResult(), First::Length, false, nullptr };
        RuntimeExceptionKind exception = First::Check(operands);
        if (exception != kNoException)
        {
            return { 0, false, exception };
        }
        auto result = First::Run(operands);
        return RunLastInstruction<Last, First::Length, Link>(ip, stack, pFrame, result);
    }
};

#endif // USE_INSTRUCTION_CLASSES

#endif // _INTERPEXECINSTRUCTIONS_H_
