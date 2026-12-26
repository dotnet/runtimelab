// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// What the instructions listed in interpinstructions.def do. INSTRUCTION_OF_KIND and the macros for operands, results and checks
// come from the file that includes this one: interpexecinstructions.h makes a class of each instruction, and interpexec.cpp a
// handler if the compiler can't deal with hundreds of these classes in one function.
//
// An instruction reads all its operands before it writes the result, which may be in the same slot. Only J_ADDBL* reads its limit
// after that, which is never in the same slot. The check comes first. If it fails, the instruction throws and has not changed
// anything.

#define INSTRUCTION(name, ...) INSTRUCTION_OF_KIND(Other, name, NO_CHECK, __VA_ARGS__)
#define INSTRUCTION_VALUE(name, type, ...) INSTRUCTION(name, SET_RESULT(type, __VA_ARGS__))
#define CHECKED_INSTRUCTION(name, check, ...) INSTRUCTION_OF_KIND(Other, name, check, __VA_ARGS__)
#define CHECKED_VALUE(name, type, check, ...) CHECKED_INSTRUCTION(name, check, SET_RESULT(type, __VA_ARGS__))
#define IMM_R4(operand) FloatFromBits(IMM(operand))

INSTRUCTION_VALUE(MOV_4, int32_t, VAR(2, int32_t))
INSTRUCTION_VALUE(MOV_8, int64_t, VAR(2, int64_t))
INSTRUCTION_VALUE(MOV_I4_I1, int32_t, VAR(2, int8_t))
INSTRUCTION_VALUE(MOV_I4_U1, int32_t, VAR(2, uint8_t))
INSTRUCTION_VALUE(MOV_I4_I2, int32_t, VAR(2, int16_t))
INSTRUCTION_VALUE(MOV_I4_U2, int32_t, VAR(2, uint16_t))
INSTRUCTION_VALUE(LDC_I4, int32_t, IMM(2))
INSTRUCTION_VALUE(LDC_I4_0, int32_t, 0)
INSTRUCTION_VALUE(LDC_I8_0, int64_t, 0)
INSTRUCTION_VALUE(LDC_I8, int64_t, (int64_t)(uint32_t)IMM(2) + ((int64_t)IMM(3) << 32))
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
    INSTRUCTION_VALUE(ADD_ ## suffix ## _IMM, utype, VAR(2, utype) + (utype)(int64_t)IMM(3)) \
    INSTRUCTION_VALUE(J_MUL_ ## suffix ## _IMM, utype, VAR(2, utype) * (utype)(int64_t)IMM(3)) \
    INSTRUCTION_VALUE(J_AND_ ## suffix ## _IMM, utype, VAR(2, utype) & (utype)(int64_t)IMM(3)) \
    INSTRUCTION_VALUE(J_OR_ ## suffix ## _IMM, utype, VAR(2, utype) | (utype)(int64_t)IMM(3)) \
    INSTRUCTION_VALUE(J_XOR_ ## suffix ## _IMM, utype, VAR(2, utype) ^ (utype)(int64_t)IMM(3)) \
    INSTRUCTION_VALUE(J_SHL_ ## suffix ## _IMM, utype, VAR(2, utype) << (IMM(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_SHR_ ## suffix ## _IMM, type, VAR(2, type) >> (IMM(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_SHR_UN_ ## suffix ## _IMM, utype, VAR(2, utype) >> (IMM(3) & ((bits) - 1))) \
    INSTRUCTION_VALUE(J_RSUB_ ## suffix ## _IMM, utype, (utype)(int64_t)IMM(3) - VAR(2, utype)) \
    INSTRUCTION(J_ROL_ ## suffix, \
        utype value = VAR(2, utype); \
        uint32_t count = VAR(3, uint32_t) & ((bits) - 1); \
        SET_RESULT(utype, (value << count) | (value >> (((bits) - count) & ((bits) - 1))))) \
    INSTRUCTION(J_ROR_ ## suffix, \
        utype value = VAR(2, utype); \
        uint32_t count = VAR(3, uint32_t) & ((bits) - 1); \
        SET_RESULT(utype, (value >> count) | (value << (((bits) - count) & ((bits) - 1))))) \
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
        SET_RESULT(type, ((a != a) || (a > b) || ((a == b) && !signbit(a))) ? a : b)) \
    INSTRUCTION(J_MIN_ ## suffix, \
        type a = VAR(2, type), b = VAR(3, type); \
        SET_RESULT(type, ((a != a) || (a < b) || ((a == b) && signbit(a))) ? a : b)) \
    INSTRUCTION(J_MULADD_ ## suffix, type product = VAR(2, type) * VAR(3, type); SET_RESULT(type, product + VAR(4, type))) \
    INSTRUCTION(J_MULSUB_ ## suffix, type product = VAR(2, type) * VAR(3, type); SET_RESULT(type, product - VAR(4, type))) \
    INSTRUCTION(J_MULRSUB_ ## suffix, type product = VAR(2, type) * VAR(3, type); SET_RESULT(type, VAR(4, type) - product))
INSTRUCTION_FLOATING_OPS(R4, float, f)
INSTRUCTION_FLOATING_OPS(R8, double, )
#undef INSTRUCTION_FLOATING_OPS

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
INSTRUCTION(J_MULADD_R4_IMM, float product = VAR(2, float) * IMM_R4(3); SET_RESULT(float, product + VAR(4, float)))
#define INSTRUCTION_MEM(name, type, ...) \
    CHECKED_INSTRUCTION(J_ ## name ## _MEM, NOT_NULL(3), \
        type left = VAR(2, type); \
        type field = *(type*)(VAR(3, char*) + IMM(4)); \
        SET_RESULT(type, __VA_ARGS__))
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
    CHECKED_VALUE(LDIND_ ## suffix, type, NOT_NULL(2), *(mtype*)(VAR(2, char*) + IMM(3)))
#define INSTRUCTION_STORE(suffix, type, mtype) \
    CHECKED_INSTRUCTION(STIND_ ## suffix, NOT_NULL(1), *(mtype*)(VAR(1, char*) + IMM(3)) = (mtype)VAR(2, type); NO_RESULT)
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
    SetObjectReferenceUnchecked((OBJECTREF*)(VAR(1, char*) + IMM(3)), ObjectToOBJECTREF(VAR(2, Object*)));
    NO_RESULT)

// Structs without references
#define INSTRUCTION_STRUCT(size, second) \
    INSTRUCTION(J_MOV_ ## size, CopyStruct<second>(LOCAL_SLOT(1), LOCAL_SLOT(2)); NO_RESULT) \
    CHECKED_INSTRUCTION(J_LDIND_ ## size, NOT_NULL(2), \
        CopyStruct<second>(LOCAL_SLOT(1), VAR(2, char*) + IMM(3)); \
        NO_RESULT) \
    CHECKED_INSTRUCTION(J_STIND_ ## size, NOT_NULL(1), \
        CopyStruct<second>(VAR(1, char*) + IMM(3), LOCAL_SLOT(2)); \
        NO_RESULT)
INSTRUCTION_STRUCT(12, int32_t)
INSTRUCTION_STRUCT(16, int64_t)
#undef INSTRUCTION_STRUCT
INSTRUCTION(J_MOV_24, CopySlots<3>((int64_t*)(LOCAL_SLOT(1)), (int64_t*)(LOCAL_SLOT(2))); NO_RESULT)
INSTRUCTION(J_MOV_32, CopySlots<4>((int64_t*)(LOCAL_SLOT(1)), (int64_t*)(LOCAL_SLOT(2))); NO_RESULT)
#define INSTRUCTION_FIELDS(count) \
    CHECKED_INSTRUCTION(J_LDIND_I4_X ## count, NOT_NULL(2), \
        CopyFields<count, 2, 1>((int32_t*)(LOCAL_SLOT(1)), (int32_t*)(VAR(2, char*) + IMM(3))); \
        NO_RESULT) \
    CHECKED_INSTRUCTION(J_STIND_I4_X ## count, NOT_NULL(1), \
        CopyFields<count, 1, 2>((int32_t*)(VAR(1, char*) + IMM(3)), (int32_t*)(LOCAL_SLOT(2))); \
        NO_RESULT)
INSTRUCTION_FIELDS(2)
INSTRUCTION_FIELDS(3)
INSTRUCTION_FIELDS(4)
#undef INSTRUCTION_FIELDS
// Small fields of a struct in the frame
INSTRUCTION(J_STLOC_1, *(int8_t*)(LOCAL_SLOT(1)) = (int8_t)VAR(2, int32_t); NO_RESULT)
INSTRUCTION(J_STLOC_2, *(int16_t*)(LOCAL_SLOT(1)) = (int16_t)VAR(2, int32_t); NO_RESULT)

// Fields at a constant address
#define INSTRUCTION_ADDRESS(operand) \
    ((char*)(size_t)((uint64_t)(uint32_t)IMM(operand) | ((uint64_t)(uint32_t)IMM((operand) + 1) << 32)))
INSTRUCTION_VALUE(J_LDABS_I1, int32_t, *(int8_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_U1, int32_t, *(uint8_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_I2, int32_t, *(int16_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_U2, int32_t, *(uint16_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_4, int32_t, *(int32_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION_VALUE(J_LDABS_8, int64_t, *(int64_t*)INSTRUCTION_ADDRESS(2))
INSTRUCTION(J_STABS_1, *(int8_t*)INSTRUCTION_ADDRESS(2) = (int8_t)VAR(1, int32_t); NO_RESULT)
INSTRUCTION(J_STABS_2, *(int16_t*)INSTRUCTION_ADDRESS(2) = (int16_t)VAR(1, int32_t); NO_RESULT)
INSTRUCTION(J_STABS_4, *(int32_t*)INSTRUCTION_ADDRESS(2) = VAR(1, int32_t); NO_RESULT)
INSTRUCTION(J_STABS_8, *(int64_t*)INSTRUCTION_ADDRESS(2) = VAR(1, int64_t); NO_RESULT)
#undef INSTRUCTION_ADDRESS

// The null check includes the index and the offset
#define NOT_NULL_INDEXED(base, index, type) THROW_IF(IsNullAddress((char*)ELEMENT_ADDRESS(base, index, type)), kNullReferenceException)
#define INSTRUCTION_INDEXED(suffix, type, mtype) \
    CHECKED_VALUE(J_LDX_ ## suffix, type, NOT_NULL_INDEXED(2, 3, mtype), *ELEMENT_ADDRESS(2, 3, mtype))
#define INSTRUCTION_INDEXED_STORE(suffix, type, mtype) \
    CHECKED_INSTRUCTION(J_STX_ ## suffix, NOT_NULL_INDEXED(1, 2, mtype), \
        *ELEMENT_ADDRESS(1, 2, mtype) = (mtype)VAR(3, type); \
        NO_RESULT)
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
    SetObjectReferenceUnchecked((OBJECTREF*)ELEMENT_ADDRESS(1, 2, void*), ObjectToOBJECTREF(VAR(3, Object*)));
    NO_RESULT)
#undef NOT_NULL_INDEXED

#define INSTRUCTION_LOAD_INDIRECT(suffix, type) \
    CHECKED_VALUE(J_LDIND2_ ## suffix, type, INDIRECT_NOT_NULL(2, 3), *(type*)(INDIRECT_ADDRESS + IMM(4)))
INSTRUCTION_LOAD_INDIRECT(4, int32_t)
INSTRUCTION_LOAD_INDIRECT(8, int64_t)
#undef INSTRUCTION_LOAD_INDIRECT

#define INSTRUCTION_ADD_TO(name, type, value) \
    CHECKED_INSTRUCTION(J_ADDTO_ ## name, NOT_NULL(1), \
        *(type*)(VAR(1, char*) + IMM(2)) += (value); \
        NO_RESULT)
INSTRUCTION_ADD_TO(I4, uint32_t, VAR(3, uint32_t))
INSTRUCTION_ADD_TO(I4_IMM, uint32_t, (uint32_t)IMM(3))
INSTRUCTION_ADD_TO(R4, float, VAR(3, float))
#undef INSTRUCTION_ADD_TO

INSTRUCTION_VALUE(J_LEAX, char*, VAR(2, char*) + (size_t)VAR(3, uint32_t) * (size_t)IMM(4) + IMM(5))
INSTRUCTION_VALUE(J_LEAX8, char*, VAR(2, char*) + VAR(3, int64_t) * (int64_t)IMM(4) + IMM(5))

// Checks and array elements
CHECKED_INSTRUCTION(J_NULLCHECK, NOT_NULL(1), NO_RESULT)
CHECKED_INSTRUCTION(J_BOUNDS, THROW_IF(VAR(1, uint32_t) >= VAR(2, uint32_t), kIndexOutOfRangeException), NO_RESULT)
CHECKED_INSTRUCTION(J_BOUNDS_ARR, ELEMENT(2, 1), NO_RESULT)
CHECKED_VALUE(J_LDELEM_U1, int32_t, ELEMENT(2, 3), *ELEMENT_ADDRESS(2, 3, uint8_t))
CHECKED_VALUE(J_LDELEM_4, int32_t, ELEMENT(2, 3), *ELEMENT_ADDRESS(2, 3, int32_t))
CHECKED_VALUE(J_LDELEM_8, int64_t, ELEMENT(2, 3), *ELEMENT_ADDRESS(2, 3, int64_t))
CHECKED_INSTRUCTION(J_STELEM_4, ELEMENT(1, 2), *ELEMENT_ADDRESS(1, 2, int32_t) = VAR(3, int32_t); NO_RESULT)
CHECKED_INSTRUCTION(J_STELEM_8, ELEMENT(1, 2), *ELEMENT_ADDRESS(1, 2, int64_t) = VAR(3, int64_t); NO_RESULT)

// Branches. J_BL* is the back edge of a loop.
#define INSTRUCTION_BRANCH(name, ...) INSTRUCTION_OF_KIND(Branch, name, NO_CHECK, BRANCH_IF(__VA_ARGS__))
#define INSTRUCTION_LOOP(name, ...) INSTRUCTION_OF_KIND(Loop, name, NO_CHECK, BRANCH_IF(__VA_ARGS__))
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
    INSTRUCTION_BRANCH(J_BEQ_ ## suffix ## _IMM, VAR(1, type) == (type)(int64_t)IMM(2)) \
    INSTRUCTION_BRANCH(J_BNE_ ## suffix ## _IMM, VAR(1, type) != (type)(int64_t)IMM(2))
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
    INSTRUCTION_BRANCH(J_B ## name ## _IMM, VAR(1, type) op (type)IMM(2))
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
    INSTRUCTION_LOOP(J_BL ## name ## _IMM, VAR(1, type) op (type)IMM(2))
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
    INSTRUCTION_OF_KIND(Loop, J_ADDBL ## name, NO_CHECK, \
        int32_t value = STORE_RESULT(int32_t, VAR(1, uint32_t) + (uint32_t)IMM(2)); \
        BRANCH_IF(value op VAR(3, int32_t))) \
    INSTRUCTION_OF_KIND(Loop, J_ADDBL ## name ## _IMM, NO_CHECK, \
        int32_t value = STORE_RESULT(int32_t, VAR(1, uint32_t) + (uint32_t)IMM(2)); \
        BRANCH_IF(value op IMM(3)))
INSTRUCTION_ADD_BRANCH(NE_I4, !=)
INSTRUCTION_ADD_BRANCH(LT_I4, <)
INSTRUCTION_ADD_BRANCH(LE_I4, <=)
INSTRUCTION_ADD_BRANCH(GT_I4, >)
INSTRUCTION_ADD_BRANCH(GE_I4, >=)
#undef INSTRUCTION_ADD_BRANCH
#undef INSTRUCTION_BRANCH
#undef INSTRUCTION_LOOP

INSTRUCTION_OF_KIND(Branch, SWITCH, NO_CHECK,
    uint32_t value = VAR(1, uint32_t);
    uint32_t count = (uint32_t)IMM(2);
    CONTINUE_AT(3 + (int32_t)((value < count) ? value + (uint32_t)IMM(3 + (int)value) : count)))

// Returns. The handler does the rest of the work.
INSTRUCTION_OF_KIND(Return, RET, NO_CHECK, *(int64_t*)METHOD_FRAME->pRetVal = VAR(1, int64_t); NO_RESULT)
// The value was often just written. Reading 8 bytes of which 4 are still on the way to the cache makes some CPUs wait.
INSTRUCTION_OF_KIND(Return, J_RET_4, NO_CHECK, *(int64_t*)METHOD_FRAME->pRetVal = VAR(1, uint32_t); NO_RESULT)
INSTRUCTION_OF_KIND(Return, RET_VOID, NO_CHECK, NO_RESULT)

#undef INSTRUCTION
#undef INSTRUCTION_VALUE
#undef CHECKED_INSTRUCTION
#undef CHECKED_VALUE
#undef IMM_R4
#undef INSTRUCTION_OF_KIND
#undef VAR
#undef LOCAL_SLOT
#undef IMM
#undef METHOD_FRAME
#undef SET_RESULT
#undef STORE_RESULT
#undef NO_RESULT
#undef BRANCH_IF
#undef CONTINUE_AT
#undef NO_CHECK
#undef THROW_IF
#undef NOT_NULL
#undef ELEMENT
#undef ELEMENT_ADDRESS
#undef INDIRECT_NOT_NULL
#undef INDIRECT_ADDRESS
