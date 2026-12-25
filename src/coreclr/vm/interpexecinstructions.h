// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The instructions that only access locals and memory, listed in interpinstructions.def, and their combinations, listed in
// interpcombinations.def. Included by interpexec.cpp.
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
    FORCEINLINE RuntimeExceptionKind CheckNotNull(int32_t offset = 0) const
    {
        return IsNull(Var<Operand, char*>() + offset) ? kNullReferenceException : kNoException;
    }

    // Reads the pointer in a field and leaves it in address. It must not be read again, another thread can change the field.
    template <int Operand>
    FORCEINLINE RuntimeExceptionKind CheckIndirect(int32_t offset)
    {
        char* base = Var<Operand, char*>();
        if (IsNull(base))
        {
            return kNullReferenceException;
        }
        address = VolatileLoadWithoutBarrier((char**)(base + offset));
        return IsNull(address) ? kNullReferenceException : kNoException;
    }

    FORCEINLINE static bool IsNull(char* address)
    {
        return UNLIKELY((size_t)address < INTERP_NULL_AREA_SIZE);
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

    // Copy 8 bytes and a TSecond. The two can overlap.
    template <typename TSecond>
    FORCEINLINE void Copy(void* destination, const void* source) const
    {
        int64_t first = *(const int64_t*)source;
        TSecond second = *(const TSecond*)((const int64_t*)source + 1);
        *(int64_t*)destination = first;
        *(TSecond*)((int64_t*)destination + 1) = second;
    }

    template <int Count>
    FORCEINLINE void CopySlots(int64_t* destination, const int64_t* source) const
    {
        int64_t values[Count];
        memcpy(values, source, sizeof(values));
        memcpy(destination, values, sizeof(values));
    }

    // Neighbouring 4-byte fields and the neighbouring slots of their values, copied one after the other
    template <int Count, int ToStep, int FromStep>
    FORCEINLINE void CopyFields(int32_t* destination, const int32_t* source) const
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
};

// check returns the exception that the instruction throws, or kNoException. Run is called after all checks have passed.
#define INSTRUCTION_OF_KIND(kind, name, check, ...) \
    struct Instruction_ ## name \
    { \
        static constexpr InstructionKind Kind = InstructionKind::kind; \
        static constexpr int Length = s_instructionLengths[INTOP_ ## name]; \
        template <typename Operands> static FORCEINLINE RuntimeExceptionKind Check(Operands& o) { return check; } \
        template <typename Operands> static FORCEINLINE auto Run(Operands& o) { __VA_ARGS__ } \
    };
#define INSTRUCTION(name, ...) INSTRUCTION_OF_KIND(Other, name, kNoException, __VA_ARGS__)
#define INSTRUCTION_VALUE(name, type, ...) INSTRUCTION(name, return o.Result((type)(__VA_ARGS__));)
#define CHECKED_INSTRUCTION(name, check, ...) INSTRUCTION_OF_KIND(Other, name, check, __VA_ARGS__)
#define CHECKED_VALUE(name, type, check, ...) CHECKED_INSTRUCTION(name, check, return o.Result((type)(__VA_ARGS__));)
#define NOT_NULL(operand) o.template CheckNotNull<operand>()
#define ELEMENT(array, index) (o.template CheckElement<array, index>())
#define VAR(operand, type) o.template Var<operand, type>()
#define LOCAL_SLOT(operand) o.template Slot<operand>()

INSTRUCTION_VALUE(MOV_4, int32_t, VAR(2, int32_t))
INSTRUCTION_VALUE(MOV_8, int64_t, VAR(2, int64_t))
INSTRUCTION_VALUE(MOV_I4_I1, int32_t, VAR(2, int8_t))
INSTRUCTION_VALUE(MOV_I4_U1, int32_t, VAR(2, uint8_t))
INSTRUCTION_VALUE(MOV_I4_I2, int32_t, VAR(2, int16_t))
INSTRUCTION_VALUE(MOV_I4_U2, int32_t, VAR(2, uint16_t))
INSTRUCTION_VALUE(LDC_I4, int32_t, o.Imm(2))
INSTRUCTION_VALUE(LDC_I4_0, int32_t, 0)
INSTRUCTION_VALUE(LDC_I8_0, int64_t, 0)
INSTRUCTION_VALUE(LDC_I8, int64_t, (int64_t)(uint32_t)o.Imm(2) + ((int64_t)o.Imm(3) << 32))
INSTRUCTION_VALUE(LDLOCA, void*, LOCAL_SLOT(2))

// Arithmetic. The unsigned types avoid undefined behavior in case of an overflow.
#define INSTRUCTION_INTEGER_OPS(suffix, type, utype, bits) \
    INSTRUCTION_VALUE(ADD_ ## suffix, utype, VAR(2, utype) + VAR(3, utype)) \
    INSTRUCTION_VALUE(SUB_ ## suffix, utype, VAR(2, utype) - VAR(3, utype)) \
    INSTRUCTION_VALUE(MUL_ ## suffix, utype, VAR(2, utype) * VAR(3, utype)) \
    INSTRUCTION_VALUE(AND_ ## suffix, utype, VAR(2, utype) & VAR(3, utype)) \
    INSTRUCTION_VALUE(OR_ ## suffix, utype, VAR(2, utype) | VAR(3, utype)) \
    INSTRUCTION_VALUE(XOR_ ## suffix, utype, VAR(2, utype) ^ VAR(3, utype)) \
    INSTRUCTION_VALUE(SHL_ ## suffix, utype, VAR(2, utype) << VAR(3, int32_t)) \
    INSTRUCTION_VALUE(SHR_ ## suffix, type, VAR(2, type) >> VAR(3, int32_t)) \
    INSTRUCTION_VALUE(SHR_UN_ ## suffix, utype, VAR(2, utype) >> VAR(3, int32_t)) \
    INSTRUCTION_VALUE(NEG_ ## suffix, utype, 0 - VAR(2, utype)) \
    INSTRUCTION_VALUE(NOT_ ## suffix, utype, ~VAR(2, utype)) \
    INSTRUCTION_VALUE(ADD_ ## suffix ## _IMM, utype, VAR(2, utype) + (utype)(int64_t)o.Imm(3)) \
    INSTRUCTION_VALUE(J_MUL_ ## suffix ## _IMM, utype, VAR(2, utype) * (utype)(int64_t)o.Imm(3)) \
    INSTRUCTION_VALUE(J_AND_ ## suffix ## _IMM, utype, VAR(2, utype) & (utype)(int64_t)o.Imm(3)) \
    INSTRUCTION_VALUE(J_OR_ ## suffix ## _IMM, utype, VAR(2, utype) | (utype)(int64_t)o.Imm(3)) \
    INSTRUCTION_VALUE(J_XOR_ ## suffix ## _IMM, utype, VAR(2, utype) ^ (utype)(int64_t)o.Imm(3)) \
    INSTRUCTION_VALUE(J_SHL_ ## suffix ## _IMM, utype, VAR(2, utype) << (o.Imm(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_SHR_ ## suffix ## _IMM, type, VAR(2, type) >> (o.Imm(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_SHR_UN_ ## suffix ## _IMM, utype, VAR(2, utype) >> (o.Imm(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_RSUB_ ## suffix ## _IMM, utype, (utype)(int64_t)o.Imm(3) - VAR(2, utype)) \
    INSTRUCTION(J_ROL_ ## suffix, \
        utype value = VAR(2, utype); \
        uint32_t count = VAR(3, uint32_t) & ((bits) - 1); \
        return o.Result((utype)((value << count) | (value >> (((bits) - count) & ((bits) - 1)))));) \
    INSTRUCTION(J_ROR_ ## suffix, \
        utype value = VAR(2, utype); \
        uint32_t count = VAR(3, uint32_t) & ((bits) - 1); \
        return o.Result((utype)((value >> count) | (value << (((bits) - count) & ((bits) - 1)))));) \
    INSTRUCTION_VALUE(J_MULADD_ ## suffix, utype, VAR(2, utype) * VAR(3, utype) + VAR(4, utype)) \
    INSTRUCTION_VALUE(CEQ_ ## suffix, int32_t, VAR(2, type) == VAR(3, type)) \
    INSTRUCTION_VALUE(CGT_ ## suffix, int32_t, VAR(2, type) > VAR(3, type)) \
    INSTRUCTION_VALUE(CGT_UN_ ## suffix, int32_t, VAR(2, utype) > VAR(3, utype)) \
    INSTRUCTION_VALUE(CLT_ ## suffix, int32_t, VAR(2, type) < VAR(3, type)) \
    INSTRUCTION_VALUE(CLT_UN_ ## suffix, int32_t, VAR(2, utype) < VAR(3, utype))
INSTRUCTION_INTEGER_OPS(I4, int32_t, uint32_t, 32)
INSTRUCTION_INTEGER_OPS(I8, int64_t, uint64_t, 64)
#undef INSTRUCTION_INTEGER_OPS

// The product is rounded before the addition, so this is not a fused multiply-add.
// The comparisons with UN are true for a NaN, the others are false. MAX and MIN are the IEEE maximum and minimum: they propagate NaN, and -0 is smaller than +0.
#define INSTRUCTION_FLOATING_OPS(suffix, type, f) \
    INSTRUCTION_VALUE(ADD_ ## suffix, type, VAR(2, type) + VAR(3, type)) \
    INSTRUCTION_VALUE(SUB_ ## suffix, type, VAR(2, type) - VAR(3, type)) \
    INSTRUCTION_VALUE(MUL_ ## suffix, type, VAR(2, type) * VAR(3, type)) \
    INSTRUCTION_VALUE(DIV_ ## suffix, type, VAR(2, type) / VAR(3, type)) \
    INSTRUCTION_VALUE(CEQ_ ## suffix, int32_t, VAR(2, type) == VAR(3, type)) \
    INSTRUCTION_VALUE(CGT_ ## suffix, int32_t, VAR(2, type) > VAR(3, type)) \
    INSTRUCTION_VALUE(CGT_UN_ ## suffix, int32_t, !(VAR(2, type) <= VAR(3, type))) \
    INSTRUCTION_VALUE(CLT_ ## suffix, int32_t, VAR(2, type) < VAR(3, type)) \
    INSTRUCTION_VALUE(CLT_UN_ ## suffix, int32_t, !(VAR(2, type) >= VAR(3, type))) \
    INSTRUCTION_VALUE(NEG_ ## suffix, type, -VAR(2, type)) \
    INSTRUCTION_VALUE(SQRT_ ## suffix, type, sqrt ## f(VAR(2, type))) \
    INSTRUCTION_VALUE(J_ABS_ ## suffix, type, fabs ## f(VAR(2, type))) \
    INSTRUCTION_VALUE(J_CEIL_ ## suffix, type, ceil ## f(VAR(2, type))) \
    INSTRUCTION_VALUE(J_FLOOR_ ## suffix, type, floor ## f(VAR(2, type))) \
    INSTRUCTION_VALUE(J_TRUNC_ ## suffix, type, trunc ## f(VAR(2, type))) \
    INSTRUCTION_VALUE(J_ROUND_ ## suffix, type, rint ## f(VAR(2, type))) \
    INSTRUCTION(J_MAX_ ## suffix, \
        type a = VAR(2, type), b = VAR(3, type); \
        return o.Result((type)(((a != a) || (a > b) || ((a == b) && !signbit(a))) ? a : b));) \
    INSTRUCTION(J_MIN_ ## suffix, \
        type a = VAR(2, type), b = VAR(3, type); \
        return o.Result((type)(((a != a) || (a < b) || ((a == b) && signbit(a))) ? a : b));) \
    INSTRUCTION(J_MULADD_ ## suffix, type product = VAR(2, type) * VAR(3, type); return o.Result(product + VAR(4, type));) \
    INSTRUCTION(J_MULSUB_ ## suffix, type product = VAR(2, type) * VAR(3, type); return o.Result(product - VAR(4, type));) \
    INSTRUCTION(J_MULRSUB_ ## suffix, type product = VAR(2, type) * VAR(3, type); return o.Result(VAR(4, type) - product);)
INSTRUCTION_FLOATING_OPS(R4, float, f)
INSTRUCTION_FLOATING_OPS(R8, double, )
#undef INSTRUCTION_FLOATING_OPS

#define IMM_R4(operand) FloatFromBits(o.Imm(operand))

// Conversions
INSTRUCTION_VALUE(CONV_I1_I4, int32_t, (int8_t)VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_U1_I4, int32_t, (uint8_t)VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_I2_I4, int32_t, (int16_t)VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_U2_I4, int32_t, (uint16_t)VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_I8_I4, int64_t, VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_I8_U4, uint64_t, VAR(2, uint32_t))
INSTRUCTION_VALUE(CONV_R4_I4, float, VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_R4_R8, float, VAR(2, double))
INSTRUCTION_VALUE(CONV_R8_I4, double, VAR(2, int32_t))
INSTRUCTION_VALUE(CONV_R8_R4, double, VAR(2, float))
INSTRUCTION_VALUE(CONV_I4_R4, int32_t, ConvertFloatingPoint<int32_t, int32_t>(VAR(2, float)))
INSTRUCTION_VALUE(CONV_I4_R8, int32_t, ConvertFloatingPoint<int32_t, int32_t>(VAR(2, double)))

// Arithmetic with a constant, or with a field as the operand. The value of RSUB is field - left.
INSTRUCTION_VALUE(J_ADD_R4_IMM, float, VAR(2, float) + IMM_R4(3))
INSTRUCTION_VALUE(J_MUL_R4_IMM, float, VAR(2, float) * IMM_R4(3))
INSTRUCTION(J_MULADD_R4_IMM, float product = VAR(2, float) * IMM_R4(3); return o.Result(product + VAR(4, float));)
#define INSTRUCTION_MEM(name, type, ...) \
    CHECKED_INSTRUCTION(J_ ## name ## _MEM, NOT_NULL(3), \
        type left = VAR(2, type); \
        type field = *(type*)(VAR(3, char*) + o.Imm(4)); \
        return o.Result((type)(__VA_ARGS__));)
INSTRUCTION_MEM(ADD_I4, uint32_t, left + field)
INSTRUCTION_MEM(SUB_I4, uint32_t, left - field)
INSTRUCTION_MEM(RSUB_I4, uint32_t, field - left)
INSTRUCTION_MEM(ADD_R4, float, left + field)
INSTRUCTION_MEM(SUB_R4, float, left - field)
INSTRUCTION_MEM(RSUB_R4, float, field - left)
INSTRUCTION_MEM(MUL_R4, float, left * field)
#undef INSTRUCTION_MEM

// Loads and stores
#define INSTRUCTION_LOAD(suffix, type, mtype) \
    CHECKED_VALUE(LDIND_ ## suffix, type, NOT_NULL(2), *(mtype*)(VAR(2, char*) + o.Imm(3)))
#define INSTRUCTION_STORE(suffix, type, mtype) \
    CHECKED_INSTRUCTION(STIND_ ## suffix, NOT_NULL(1), *(mtype*)(VAR(1, char*) + o.Imm(3)) = (mtype)VAR(2, type); return NoResult();)
INSTRUCTION_LOAD(I1, int32_t, int8_t)
INSTRUCTION_LOAD(U1, int32_t, uint8_t)
INSTRUCTION_LOAD(I2, int32_t, int16_t)
INSTRUCTION_LOAD(U2, int32_t, uint16_t)
INSTRUCTION_LOAD(I4, int32_t, int32_t)
INSTRUCTION_LOAD(I8, int64_t, int64_t)
INSTRUCTION_LOAD(R4, float, float)
INSTRUCTION_LOAD(R8, double, double)
INSTRUCTION_STORE(I1, int32_t, int8_t)
INSTRUCTION_STORE(U1, int32_t, uint8_t)
INSTRUCTION_STORE(I2, int32_t, int16_t)
INSTRUCTION_STORE(U2, int32_t, uint16_t)
INSTRUCTION_STORE(I4, int32_t, int32_t)
INSTRUCTION_STORE(I8, int64_t, int64_t)
INSTRUCTION_STORE(R4, float, float)
INSTRUCTION_STORE(R8, double, double)
#undef INSTRUCTION_LOAD
#undef INSTRUCTION_STORE

CHECKED_INSTRUCTION(STIND_O, NOT_NULL(1),
    SetObjectReferenceUnchecked((OBJECTREF*)(VAR(1, char*) + o.Imm(3)), ObjectToOBJECTREF(VAR(2, Object*)));
    return NoResult();)

// Structs without references
#define INSTRUCTION_STRUCT(size, second) \
    INSTRUCTION(J_MOV_ ## size, o.template Copy<second>(LOCAL_SLOT(1), LOCAL_SLOT(2)); return NoResult();) \
    CHECKED_INSTRUCTION(J_LDIND_ ## size, NOT_NULL(2), \
        o.template Copy<second>(LOCAL_SLOT(1), VAR(2, char*) + o.Imm(3)); \
        return NoResult();) \
    CHECKED_INSTRUCTION(J_STIND_ ## size, NOT_NULL(1), \
        o.template Copy<second>(VAR(1, char*) + o.Imm(3), LOCAL_SLOT(2)); \
        return NoResult();)
INSTRUCTION_STRUCT(12, int32_t)
INSTRUCTION_STRUCT(16, int64_t)
#undef INSTRUCTION_STRUCT
INSTRUCTION(J_MOV_24, o.template CopySlots<3>((int64_t*)(LOCAL_SLOT(1)), (int64_t*)(LOCAL_SLOT(2))); return NoResult();)
INSTRUCTION(J_MOV_32, o.template CopySlots<4>((int64_t*)(LOCAL_SLOT(1)), (int64_t*)(LOCAL_SLOT(2))); return NoResult();)
#define INSTRUCTION_FIELDS(count) \
    CHECKED_INSTRUCTION(J_LDIND_I4_X ## count, NOT_NULL(2), \
        o.template CopyFields<count, 2, 1>((int32_t*)(LOCAL_SLOT(1)), (int32_t*)(VAR(2, char*) + o.Imm(3))); \
        return NoResult();) \
    CHECKED_INSTRUCTION(J_STIND_I4_X ## count, NOT_NULL(1), \
        o.template CopyFields<count, 1, 2>((int32_t*)(VAR(1, char*) + o.Imm(3)), (int32_t*)(LOCAL_SLOT(2))); \
        return NoResult();)
INSTRUCTION_FIELDS(2)
INSTRUCTION_FIELDS(3)
INSTRUCTION_FIELDS(4)
#undef INSTRUCTION_FIELDS
// Small fields of a struct in the frame
INSTRUCTION(J_STLOC_1, *(int8_t*)(LOCAL_SLOT(1)) = (int8_t)VAR(2, int32_t); return NoResult();)
INSTRUCTION(J_STLOC_2, *(int16_t*)(LOCAL_SLOT(1)) = (int16_t)VAR(2, int32_t); return NoResult();)

// Fields at a constant address
#define INSTRUCTION_ADDRESS(operand) \
    ((char*)(size_t)((uint64_t)(uint32_t)o.Imm(operand) | ((uint64_t)(uint32_t)o.Imm((operand) + 1) << 32)))
INSTRUCTION_VALUE(J_LDABS_I1, int32_t, *(int8_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_U1, int32_t, *(uint8_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_I2, int32_t, *(int16_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_U2, int32_t, *(uint16_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_4, int32_t, *(int32_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_8, int64_t, *(int64_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION(J_STABS_1, *(int8_t*)INSTRUCTION_ADDRESS(2) = (int8_t)VAR(1, int32_t); return NoResult();)
INSTRUCTION(J_STABS_2, *(int16_t*)INSTRUCTION_ADDRESS(2) = (int16_t)VAR(1, int32_t); return NoResult();)
INSTRUCTION(J_STABS_4, *(int32_t*)INSTRUCTION_ADDRESS(2) = VAR(1, int32_t); return NoResult();)
INSTRUCTION(J_STABS_8, *(int64_t*)INSTRUCTION_ADDRESS(2) = VAR(1, int64_t); return NoResult();)
#undef INSTRUCTION_ADDRESS

// The null check includes the index and the offset
#define INDEXED_ADDRESS(base, index, type) o.template Element<base, index, type>(o.Imm(4))
#define NOT_NULL_INDEXED(base, index, type) (o.IsNull((char*)INDEXED_ADDRESS(base, index, type)) ? kNullReferenceException : kNoException)
#define INSTRUCTION_INDEXED(suffix, type, mtype) \
    CHECKED_VALUE(J_LDX_ ## suffix, type, NOT_NULL_INDEXED(2, 3, mtype), *INDEXED_ADDRESS(2, 3, mtype))
#define INSTRUCTION_INDEXED_STORE(suffix, type, mtype) \
    CHECKED_INSTRUCTION(J_STX_ ## suffix, NOT_NULL_INDEXED(1, 2, mtype), \
        *INDEXED_ADDRESS(1, 2, mtype) = (mtype)VAR(3, type); \
        return NoResult();)
INSTRUCTION_INDEXED(I1, int32_t, int8_t)
INSTRUCTION_INDEXED(U1, int32_t, uint8_t)
INSTRUCTION_INDEXED(I2, int32_t, int16_t)
INSTRUCTION_INDEXED(U2, int32_t, uint16_t)
INSTRUCTION_INDEXED(4, int32_t, int32_t)
INSTRUCTION_INDEXED(8, int64_t, int64_t)
INSTRUCTION_INDEXED_STORE(1, int32_t, int8_t)
INSTRUCTION_INDEXED_STORE(2, int32_t, int16_t)
INSTRUCTION_INDEXED_STORE(4, int32_t, int32_t)
INSTRUCTION_INDEXED_STORE(8, int64_t, int64_t)
#undef INSTRUCTION_INDEXED
#undef INSTRUCTION_INDEXED_STORE
CHECKED_INSTRUCTION(J_STX_REF, NOT_NULL_INDEXED(1, 2, void*),
    SetObjectReferenceUnchecked((OBJECTREF*)INDEXED_ADDRESS(1, 2, void*), ObjectToOBJECTREF(VAR(3, Object*)));
    return NoResult();)
#undef INDEXED_ADDRESS
#undef NOT_NULL_INDEXED

#define INSTRUCTION_LOAD_INDIRECT(suffix, type) \
    CHECKED_VALUE(J_LDIND2_ ## suffix, type, o.template CheckIndirect<2>(o.Imm(3)), *(type*)(o.address + o.Imm(4)))
INSTRUCTION_LOAD_INDIRECT(4, int32_t)
INSTRUCTION_LOAD_INDIRECT(8, int64_t)
#undef INSTRUCTION_LOAD_INDIRECT

#define INSTRUCTION_ADD_TO(name, type, value) \
    CHECKED_INSTRUCTION(J_ADDTO_ ## name, NOT_NULL(1), \
        *(type*)(VAR(1, char*) + o.Imm(2)) += (value); \
        return NoResult();)
INSTRUCTION_ADD_TO(I4, uint32_t, VAR(3, uint32_t))
INSTRUCTION_ADD_TO(I4_IMM, uint32_t, (uint32_t)o.Imm(3))
INSTRUCTION_ADD_TO(R4, float, VAR(3, float))
#undef INSTRUCTION_ADD_TO

INSTRUCTION_VALUE(J_LEAX, char*, VAR(2, char*) + (size_t)VAR(3, uint32_t) * (size_t)o.Imm(4) + o.Imm(5))
INSTRUCTION_VALUE(J_LEAX8, char*, VAR(2, char*) + VAR(3, int64_t) * (int64_t)o.Imm(4) + o.Imm(5))

// Checks and array elements
CHECKED_INSTRUCTION(J_NULLCHECK, NOT_NULL(1), return NoResult();)
CHECKED_INSTRUCTION(J_BOUNDS, (UNLIKELY((VAR(1, uint32_t) >= VAR(2, uint32_t))) ? kIndexOutOfRangeException : kNoException), return NoResult();)
CHECKED_INSTRUCTION(J_BOUNDS_ARR, ELEMENT(2, 1), return NoResult();)
CHECKED_VALUE(J_LDELEM_U1, int32_t, ELEMENT(2, 3), *o.template Element<2, 3, uint8_t>(o.Imm(4)))
CHECKED_VALUE(J_LDELEM_4, int32_t, ELEMENT(2, 3), *o.template Element<2, 3, int32_t>(o.Imm(4)))
CHECKED_VALUE(J_LDELEM_8, int64_t, ELEMENT(2, 3), *o.template Element<2, 3, int64_t>(o.Imm(4)))
CHECKED_INSTRUCTION(J_STELEM_4, ELEMENT(1, 2), *o.template Element<1, 2, int32_t>(o.Imm(4)) = VAR(3, int32_t); return NoResult();)
CHECKED_INSTRUCTION(J_STELEM_8, ELEMENT(1, 2), *o.template Element<1, 2, int64_t>(o.Imm(4)) = VAR(3, int64_t); return NoResult();)

// Branches. J_BL* is the back edge of a loop.
#define INSTRUCTION_BRANCH(name, ...) INSTRUCTION_OF_KIND(Branch, name, kNoException, return o.Branch(__VA_ARGS__);)
#define INSTRUCTION_LOOP(name, ...) INSTRUCTION_OF_KIND(Loop, name, kNoException, return o.Branch(__VA_ARGS__);)
INSTRUCTION_BRANCH(BR, true)
INSTRUCTION_LOOP(J_BR_POLL, true)
INSTRUCTION_BRANCH(BRFALSE_I4, VAR(1, int32_t) == 0)
INSTRUCTION_BRANCH(BRFALSE_I8, VAR(1, int64_t) == 0)
INSTRUCTION_BRANCH(BRTRUE_I4, VAR(1, int32_t) != 0)
INSTRUCTION_BRANCH(BRTRUE_I8, VAR(1, int64_t) != 0)
#define INSTRUCTION_INTEGER_BRANCHES(suffix, type, utype) \
    INSTRUCTION_BRANCH(BEQ_ ## suffix, VAR(1, type) == VAR(2, type)) \
    INSTRUCTION_BRANCH(BNE_UN_ ## suffix, VAR(1, type) != VAR(2, type)) \
    INSTRUCTION_BRANCH(BLT_ ## suffix, VAR(1, type) < VAR(2, type)) \
    INSTRUCTION_BRANCH(BLE_ ## suffix, VAR(1, type) <= VAR(2, type)) \
    INSTRUCTION_BRANCH(BGT_ ## suffix, VAR(1, type) > VAR(2, type)) \
    INSTRUCTION_BRANCH(BGE_ ## suffix, VAR(1, type) >= VAR(2, type)) \
    INSTRUCTION_BRANCH(BLT_UN_ ## suffix, VAR(1, utype) < VAR(2, utype)) \
    INSTRUCTION_BRANCH(BLE_UN_ ## suffix, VAR(1, utype) <= VAR(2, utype)) \
    INSTRUCTION_BRANCH(BGT_UN_ ## suffix, VAR(1, utype) > VAR(2, utype)) \
    INSTRUCTION_BRANCH(BGE_UN_ ## suffix, VAR(1, utype) >= VAR(2, utype)) \
    INSTRUCTION_BRANCH(J_BEQ_ ## suffix ## _IMM, VAR(1, type) == (type)(int64_t)o.Imm(2)) \
    INSTRUCTION_BRANCH(J_BNE_ ## suffix ## _IMM, VAR(1, type) != (type)(int64_t)o.Imm(2))
INSTRUCTION_INTEGER_BRANCHES(I4, int32_t, uint32_t)
INSTRUCTION_INTEGER_BRANCHES(I8, int64_t, uint64_t)
#undef INSTRUCTION_INTEGER_BRANCHES
// The comparisons are false for a NaN, so the unordered branches (UN) use the opposite one.
#define INSTRUCTION_FLOATING_BRANCHES(suffix, type) \
    INSTRUCTION_BRANCH(BEQ_ ## suffix, VAR(1, type) == VAR(2, type)) \
    INSTRUCTION_BRANCH(BLT_ ## suffix, VAR(1, type) < VAR(2, type)) \
    INSTRUCTION_BRANCH(BLE_ ## suffix, VAR(1, type) <= VAR(2, type)) \
    INSTRUCTION_BRANCH(BGT_ ## suffix, VAR(1, type) > VAR(2, type)) \
    INSTRUCTION_BRANCH(BGE_ ## suffix, VAR(1, type) >= VAR(2, type)) \
    INSTRUCTION_BRANCH(BNE_UN_ ## suffix, !(VAR(1, type) == VAR(2, type))) \
    INSTRUCTION_BRANCH(BLT_UN_ ## suffix, !(VAR(1, type) >= VAR(2, type))) \
    INSTRUCTION_BRANCH(BLE_UN_ ## suffix, !(VAR(1, type) > VAR(2, type))) \
    INSTRUCTION_BRANCH(BGT_UN_ ## suffix, !(VAR(1, type) <= VAR(2, type))) \
    INSTRUCTION_BRANCH(BGE_UN_ ## suffix, !(VAR(1, type) < VAR(2, type)))
INSTRUCTION_FLOATING_BRANCHES(R4, float)
INSTRUCTION_FLOATING_BRANCHES(R8, double)
#undef INSTRUCTION_FLOATING_BRANCHES
#define INSTRUCTION_ORDERED_BRANCHES(name, type, op) \
    INSTRUCTION_BRANCH(J_B ## name ## _IMM, VAR(1, type) op (type)o.Imm(2))
INSTRUCTION_ORDERED_BRANCHES(LT_I4, int32_t, <)
INSTRUCTION_ORDERED_BRANCHES(LE_I4, int32_t, <=)
INSTRUCTION_ORDERED_BRANCHES(GT_I4, int32_t, >)
INSTRUCTION_ORDERED_BRANCHES(GE_I4, int32_t, >=)
INSTRUCTION_ORDERED_BRANCHES(LT_UN_I4, uint32_t, <)
INSTRUCTION_ORDERED_BRANCHES(LE_UN_I4, uint32_t, <=)
INSTRUCTION_ORDERED_BRANCHES(GT_UN_I4, uint32_t, >)
INSTRUCTION_ORDERED_BRANCHES(GE_UN_I4, uint32_t, >=)
#undef INSTRUCTION_ORDERED_BRANCHES
#define INSTRUCTION_LOOP_BRANCHES(name, type, op) \
    INSTRUCTION_LOOP(J_BL ## name, VAR(1, type) op VAR(2, type)) \
    INSTRUCTION_LOOP(J_BL ## name ## _IMM, VAR(1, type) op (type)o.Imm(2))
INSTRUCTION_LOOP_BRANCHES(EQ_I4, int32_t, ==)
INSTRUCTION_LOOP_BRANCHES(NE_I4, int32_t, !=)
INSTRUCTION_LOOP_BRANCHES(LT_I4, int32_t, <)
INSTRUCTION_LOOP_BRANCHES(LE_I4, int32_t, <=)
INSTRUCTION_LOOP_BRANCHES(GT_I4, int32_t, >)
INSTRUCTION_LOOP_BRANCHES(GE_I4, int32_t, >=)
INSTRUCTION_LOOP_BRANCHES(LT_UN_I4, uint32_t, <)
INSTRUCTION_LOOP_BRANCHES(LE_UN_I4, uint32_t, <=)
INSTRUCTION_LOOP_BRANCHES(GT_UN_I4, uint32_t, >)
INSTRUCTION_LOOP_BRANCHES(GE_UN_I4, uint32_t, >=)
#undef INSTRUCTION_LOOP_BRANCHES
#define INSTRUCTION_ADD_BRANCH(name, op) \
    INSTRUCTION_LOOP(J_ADDBL ## name, o.Result((int32_t)(VAR(1, uint32_t) + (uint32_t)o.Imm(2))) op VAR(3, int32_t)) \
    INSTRUCTION_LOOP(J_ADDBL ## name ## _IMM, o.Result((int32_t)(VAR(1, uint32_t) + (uint32_t)o.Imm(2))) op o.Imm(3))
INSTRUCTION_ADD_BRANCH(NE_I4, !=)
INSTRUCTION_ADD_BRANCH(LT_I4, <)
INSTRUCTION_ADD_BRANCH(LE_I4, <=)
INSTRUCTION_ADD_BRANCH(GT_I4, >)
INSTRUCTION_ADD_BRANCH(GE_I4, >=)
#undef INSTRUCTION_ADD_BRANCH
#undef INSTRUCTION_BRANCH
#undef INSTRUCTION_LOOP

INSTRUCTION_OF_KIND(Branch, SWITCH, kNoException,
    uint32_t value = VAR(1, uint32_t);
    uint32_t count = (uint32_t)o.Imm(2);
    o.next = Operands::Position + 3 + (int32_t)((value < count) ? value + (uint32_t)o.Imm(3 + (int)value) : count);
    return NoResult();)

// Returns. The rest of the work is in RUN_INSTRUCTIONS.
INSTRUCTION_OF_KIND(Return, RET, kNoException, *(int64_t*)o.pFrame->pRetVal = VAR(1, int64_t); return NoResult();)
// The value was often just written. Reading 8 bytes of which 4 are still on the way to the cache makes some CPUs wait.
INSTRUCTION_OF_KIND(Return, J_RET_4, kNoException, *(int64_t*)o.pFrame->pRetVal = VAR(1, uint32_t); return NoResult();)
INSTRUCTION_OF_KIND(Return, RET_VOID, kNoException, return NoResult();)

#undef CHECKED_VALUE
#undef CHECKED_INSTRUCTION
#undef INSTRUCTION_VALUE
#undef INSTRUCTION
#undef INSTRUCTION_OF_KIND
#undef NOT_NULL
#undef ELEMENT
#undef VAR
#undef LOCAL_SLOT
#undef IMM_R4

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

#endif // _INTERPEXECINSTRUCTIONS_H_
