// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Handlers of the opcodes that only the optimizing compiler emits (see the end of intops.def). Included in the dispatch
// loop of InterpExecMethod. A handler reads all its operands before it writes the result, which may be in the same slot.

#define J_POLL() do { if (UNLIKELY(g_TrapReturningThreads)) { pFrame->ip = ip; InterpHandleThreadTrap(); } } while (0)
#define J_BRANCH(cond, length) ip += (cond) ? ip[(length) - 1] : (length)
#define J_IMM(n, type) ((type)(int64_t)ip[n]) // immediate operands are sign-extended
#define J_ABS(n) (((uint64_t)(uint32_t)ip[n]) | ((uint64_t)(uint32_t)ip[(n) + 1] << 32))

                INTOP_CASE(INTOP_J_ENTRY) // zeroes the slots that are reported to the GC
                {
                    int64_t* zero = LOCAL_VAR_ADDR(ip[1], int64_t);
                    for (int32_t n = ip[2]; n > 0; n--)
                        *zero++ = 0;
                    J_POLL();
                    ip += 3;
                    INTOP_NEXT;
                }

                // Compare and branch: J_B*_IMM with an immediate, J_BL* for the back edge of a loop (with a poll),
                // J_ADDBL* also increments the loop variable
                INTOP_CASE(INTOP_J_BR_POLL)
                    J_POLL();
                    ip += ip[1];
                    INTOP_NEXT;

#define J_BRANCH_IMM(name, type, op) \
                INTOP_CASE(INTOP_J_B ## name ## _IMM) \
                    J_BRANCH(LOCAL_VAR(ip[1], type) op J_IMM(2, type), 4); \
                    INTOP_NEXT;
#define J_BRANCH_LOOP(name, type, op) \
                INTOP_CASE(INTOP_J_BL ## name) \
                    J_POLL(); \
                    J_BRANCH(LOCAL_VAR(ip[1], type) op LOCAL_VAR(ip[2], type), 4); \
                    INTOP_NEXT; \
                INTOP_CASE(INTOP_J_BL ## name ## _IMM) \
                    J_POLL(); \
                    J_BRANCH(LOCAL_VAR(ip[1], type) op J_IMM(2, type), 4); \
                    INTOP_NEXT;
#define J_ADD_BRANCH(name, op) \
                INTOP_CASE(INTOP_J_ADDBL ## name) \
                { \
                    J_POLL(); \
                    int32_t value = (int32_t)(LOCAL_VAR(ip[1], uint32_t) + (uint32_t)ip[2]); \
                    LOCAL_VAR(ip[1], int32_t) = value; \
                    J_BRANCH(value op LOCAL_VAR(ip[3], int32_t), 5); \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_ADDBL ## name ## _IMM) \
                { \
                    J_POLL(); \
                    int32_t value = (int32_t)(LOCAL_VAR(ip[1], uint32_t) + (uint32_t)ip[2]); \
                    LOCAL_VAR(ip[1], int32_t) = value; \
                    J_BRANCH(value op ip[3], 5); \
                    INTOP_NEXT; \
                }
                J_BRANCH_IMM(EQ_I4, int32_t, ==)
                J_BRANCH_IMM(NE_I4, int32_t, !=)
                J_BRANCH_IMM(LT_I4, int32_t, <)
                J_BRANCH_IMM(LE_I4, int32_t, <=)
                J_BRANCH_IMM(GT_I4, int32_t, >)
                J_BRANCH_IMM(GE_I4, int32_t, >=)
                J_BRANCH_IMM(LT_UN_I4, uint32_t, <)
                J_BRANCH_IMM(LE_UN_I4, uint32_t, <=)
                J_BRANCH_IMM(GT_UN_I4, uint32_t, >)
                J_BRANCH_IMM(GE_UN_I4, uint32_t, >=)
                J_BRANCH_IMM(EQ_I8, int64_t, ==)
                J_BRANCH_IMM(NE_I8, int64_t, !=)
                J_BRANCH_LOOP(EQ_I4, int32_t, ==)
                J_BRANCH_LOOP(NE_I4, int32_t, !=)
                J_BRANCH_LOOP(LT_I4, int32_t, <)
                J_BRANCH_LOOP(LE_I4, int32_t, <=)
                J_BRANCH_LOOP(GT_I4, int32_t, >)
                J_BRANCH_LOOP(GE_I4, int32_t, >=)
                J_BRANCH_LOOP(LT_UN_I4, uint32_t, <)
                J_BRANCH_LOOP(LE_UN_I4, uint32_t, <=)
                J_BRANCH_LOOP(GT_UN_I4, uint32_t, >)
                J_BRANCH_LOOP(GE_UN_I4, uint32_t, >=)
                J_ADD_BRANCH(NE_I4, !=)
                J_ADD_BRANCH(LT_I4, <)
                J_ADD_BRANCH(LE_I4, <=)
                J_ADD_BRANCH(GT_I4, >)
                J_ADD_BRANCH(GE_I4, >=)
#undef J_BRANCH_IMM
#undef J_BRANCH_LOOP
#undef J_ADD_BRANCH

                // The same with a field as the operand: left, base, offset, target
#define J_BRANCH_MEM(name, type, op) \
                INTOP_CASE(INTOP_J_B ## name ## _MEM) \
                { \
                    char* base = LOCAL_VAR(ip[2], char*); \
                    NULL_CHECK_SMALL(base); \
                    J_BRANCH(LOCAL_VAR(ip[1], type) op *(type*)(base + ip[3]), 5); \
                    INTOP_NEXT; \
                }
                J_BRANCH_MEM(EQ_I4, int32_t, ==)
                J_BRANCH_MEM(NE_I4, int32_t, !=)
                J_BRANCH_MEM(LT_I4, int32_t, <)
                J_BRANCH_MEM(LE_I4, int32_t, <=)
                J_BRANCH_MEM(GT_I4, int32_t, >)
                J_BRANCH_MEM(GE_I4, int32_t, >=)
                J_BRANCH_MEM(LT_UN_I4, uint32_t, <)
                J_BRANCH_MEM(GE_UN_I4, uint32_t, >=)
#undef J_BRANCH_MEM

                // Comparisons
#define J_COMPARE(name, type, op) \
                INTOP_CASE(INTOP_J_C ## name) \
                    LOCAL_VAR(ip[1], int32_t) = LOCAL_VAR(ip[2], type) op LOCAL_VAR(ip[3], type); \
                    ip += 4; \
                    INTOP_NEXT;
#define J_COMPARE_IMM(name, type, op) \
                INTOP_CASE(INTOP_J_C ## name ## _IMM) \
                    LOCAL_VAR(ip[1], int32_t) = LOCAL_VAR(ip[2], type) op J_IMM(3, type); \
                    ip += 4; \
                    INTOP_NEXT;
                J_COMPARE(NE_I4, int32_t, !=)
                J_COMPARE(LE_I4, int32_t, <=)
                J_COMPARE(GE_I4, int32_t, >=)
                J_COMPARE(LE_UN_I4, uint32_t, <=)
                J_COMPARE(GE_UN_I4, uint32_t, >=)
                J_COMPARE(NE_I8, int64_t, !=)
                J_COMPARE(LE_I8, int64_t, <=)
                J_COMPARE(GE_I8, int64_t, >=)
                J_COMPARE(LE_UN_I8, uint64_t, <=)
                J_COMPARE(GE_UN_I8, uint64_t, >=)
                J_COMPARE_IMM(EQ_I4, int32_t, ==)
                J_COMPARE_IMM(NE_I4, int32_t, !=)
                J_COMPARE_IMM(LT_I4, int32_t, <)
                J_COMPARE_IMM(LE_I4, int32_t, <=)
                J_COMPARE_IMM(GT_I4, int32_t, >)
                J_COMPARE_IMM(GE_I4, int32_t, >=)
                J_COMPARE_IMM(LT_UN_I4, uint32_t, <)
                J_COMPARE_IMM(LE_UN_I4, uint32_t, <=)
                J_COMPARE_IMM(GT_UN_I4, uint32_t, >)
                J_COMPARE_IMM(GE_UN_I4, uint32_t, >=)
                J_COMPARE_IMM(EQ_I8, int64_t, ==)
                J_COMPARE_IMM(NE_I8, int64_t, !=)
#undef J_COMPARE
#undef J_COMPARE_IMM

                // Arithmetic. The unsigned types avoid undefined behavior in case of an overflow.
#define J_VALUE(name, length, type, value) \
                INTOP_CASE(INTOP_J_ ## name) \
                    LOCAL_VAR(ip[1], type) = (type)(value); \
                    ip += (length); \
                    INTOP_NEXT;
#define J_INTEGER_OPS(suffix, type, utype, bits) \
                J_VALUE(MUL_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) * J_IMM(3, utype)) \
                J_VALUE(AND_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) & J_IMM(3, utype)) \
                J_VALUE(OR_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) | J_IMM(3, utype)) \
                J_VALUE(XOR_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) ^ J_IMM(3, utype)) \
                J_VALUE(SHL_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) << (ip[3] & ((bits) - 1))) \
                J_VALUE(SHR_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], type) >> (ip[3] & ((bits) - 1))) \
                J_VALUE(SHR_UN_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) >> (ip[3] & ((bits) - 1))) \
                J_VALUE(RSUB_ ## suffix ## _IMM, 4, type, J_IMM(3, utype) - LOCAL_VAR(ip[2], utype)) \
                /* The divisor is not 0 or -1 */ \
                J_VALUE(DIV_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], type) / J_IMM(3, type)) \
                J_VALUE(REM_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], type) % J_IMM(3, type)) \
                J_VALUE(DIV_UN_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) / J_IMM(3, utype)) \
                J_VALUE(REM_UN_ ## suffix ## _IMM, 4, type, LOCAL_VAR(ip[2], utype) % J_IMM(3, utype)) \
                J_VALUE(MULADD_ ## suffix, 5, type, LOCAL_VAR(ip[2], utype) * LOCAL_VAR(ip[3], utype) + LOCAL_VAR(ip[4], utype)) \
                INTOP_CASE(INTOP_J_ROL_ ## suffix) \
                { \
                    utype value = LOCAL_VAR(ip[2], utype); \
                    uint32_t count = LOCAL_VAR(ip[3], uint32_t) & ((bits) - 1); \
                    LOCAL_VAR(ip[1], utype) = (value << count) | (value >> (((bits) - count) & ((bits) - 1))); \
                    ip += 4; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_ROR_ ## suffix) \
                { \
                    utype value = LOCAL_VAR(ip[2], utype); \
                    uint32_t count = LOCAL_VAR(ip[3], uint32_t) & ((bits) - 1); \
                    LOCAL_VAR(ip[1], utype) = (value >> count) | (value << (((bits) - count) & ((bits) - 1))); \
                    ip += 4; \
                    INTOP_NEXT; \
                }
                J_INTEGER_OPS(I4, int32_t, uint32_t, 32)
                J_INTEGER_OPS(I8, int64_t, uint64_t, 64)
#undef J_INTEGER_OPS

                // The product is rounded before the addition, so this is not a fused multiply-add.
                // MAX and MIN are the IEEE maximum and minimum: they propagate NaN, and -0 is smaller than +0.
#define J_FLOATING_OPS(suffix, type, f) \
                INTOP_CASE(INTOP_J_MULADD_ ## suffix) \
                { \
                    type product = LOCAL_VAR(ip[2], type) * LOCAL_VAR(ip[3], type); \
                    LOCAL_VAR(ip[1], type) = product + LOCAL_VAR(ip[4], type); \
                    ip += 5; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_MULSUB_ ## suffix) \
                { \
                    type product = LOCAL_VAR(ip[2], type) * LOCAL_VAR(ip[3], type); \
                    LOCAL_VAR(ip[1], type) = product - LOCAL_VAR(ip[4], type); \
                    ip += 5; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_MULRSUB_ ## suffix) \
                { \
                    type product = LOCAL_VAR(ip[2], type) * LOCAL_VAR(ip[3], type); \
                    LOCAL_VAR(ip[1], type) = LOCAL_VAR(ip[4], type) - product; \
                    ip += 5; \
                    INTOP_NEXT; \
                } \
                J_VALUE(ABS_ ## suffix, 3, type, fabs ## f(LOCAL_VAR(ip[2], type))) \
                J_VALUE(CEIL_ ## suffix, 3, type, ceil ## f(LOCAL_VAR(ip[2], type))) \
                J_VALUE(FLOOR_ ## suffix, 3, type, floor ## f(LOCAL_VAR(ip[2], type))) \
                J_VALUE(TRUNC_ ## suffix, 3, type, trunc ## f(LOCAL_VAR(ip[2], type))) \
                J_VALUE(ROUND_ ## suffix, 3, type, rint ## f(LOCAL_VAR(ip[2], type))) \
                INTOP_CASE(INTOP_J_MAX_ ## suffix) \
                { \
                    type a = LOCAL_VAR(ip[2], type), b = LOCAL_VAR(ip[3], type); \
                    LOCAL_VAR(ip[1], type) = ((a != a) || (a > b) || ((a == b) && !signbit(a))) ? a : b; \
                    ip += 4; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_MIN_ ## suffix) \
                { \
                    type a = LOCAL_VAR(ip[2], type), b = LOCAL_VAR(ip[3], type); \
                    LOCAL_VAR(ip[1], type) = ((a != a) || (a < b) || ((a == b) && signbit(a))) ? a : b; \
                    ip += 4; \
                    INTOP_NEXT; \
                }
                J_FLOATING_OPS(R4, float, f)
                J_FLOATING_OPS(R8, double, )
#undef J_FLOATING_OPS

                // Arithmetic with a constant
#define J_IMM_R4(n) (*(const float*)&ip[n])
                J_VALUE(ADD_R4_IMM, 4, float, LOCAL_VAR(ip[2], float) + J_IMM_R4(3))
                J_VALUE(MUL_R4_IMM, 4, float, LOCAL_VAR(ip[2], float) * J_IMM_R4(3))
                INTOP_CASE(INTOP_J_MULADD_R4_IMM)
                {
                    float product = LOCAL_VAR(ip[2], float) * J_IMM_R4(3);
                    LOCAL_VAR(ip[1], float) = product + LOCAL_VAR(ip[4], float);
                    ip += 5;
                    INTOP_NEXT;
                }
#undef J_IMM_R4

                // Arithmetic with a field as the operand: result, left, base, offset. The value of R* is field - left.
#define J_VALUE_MEM(name, type, expr) \
                INTOP_CASE(INTOP_J_ ## name ## _MEM) \
                { \
                    char* base = LOCAL_VAR(ip[3], char*); \
                    NULL_CHECK_SMALL(base); \
                    type left = LOCAL_VAR(ip[2], type), field = *(type*)(base + ip[4]); \
                    LOCAL_VAR(ip[1], type) = (expr); \
                    ip += 5; \
                    INTOP_NEXT; \
                }
                J_VALUE_MEM(ADD_I4, uint32_t, left + field)
                J_VALUE_MEM(SUB_I4, uint32_t, left - field)
                J_VALUE_MEM(RSUB_I4, uint32_t, field - left)
                J_VALUE_MEM(ADD_R4, float, left + field)
                J_VALUE_MEM(SUB_R4, float, left - field)
                J_VALUE_MEM(RSUB_R4, float, field - left)
                J_VALUE_MEM(MUL_R4, float, left * field)
#undef J_VALUE_MEM

                // field += value: base, offset, value
#define J_ADD_TO_MEM(name, type, value) \
                INTOP_CASE(INTOP_J_ADDTO_ ## name) \
                { \
                    char* base = LOCAL_VAR(ip[1], char*); \
                    NULL_CHECK_SMALL(base); \
                    *(type*)(base + ip[2]) += (value); \
                    ip += 4; \
                    INTOP_NEXT; \
                }
                J_ADD_TO_MEM(I4, uint32_t, LOCAL_VAR(ip[3], uint32_t))
                J_ADD_TO_MEM(I4_IMM, uint32_t, (uint32_t)ip[3])
                J_ADD_TO_MEM(R4, float, LOCAL_VAR(ip[3], float))
#undef J_ADD_TO_MEM

                // Loads and stores: base + index * size + offset, absolute addresses, fields of a field
#define J_LOAD(suffix, type, mtype) \
                INTOP_CASE(INTOP_J_LDX_ ## suffix) \
                { \
                    char* addr = LOCAL_VAR(ip[2], char*) + (size_t)LOCAL_VAR(ip[3], uint32_t) * sizeof(mtype) + ip[4]; \
                    NULL_CHECK_SMALL(addr); \
                    LOCAL_VAR(ip[1], type) = *(mtype*)addr; \
                    ip += 5; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_LDABS_ ## suffix) \
                    LOCAL_VAR(ip[1], type) = *(mtype*)J_ABS(2); \
                    ip += 4; \
                    INTOP_NEXT;
#define J_STORE(suffix, type, mtype) \
                INTOP_CASE(INTOP_J_STX_ ## suffix) \
                { \
                    char* addr = LOCAL_VAR(ip[1], char*) + (size_t)LOCAL_VAR(ip[2], uint32_t) * sizeof(mtype) + ip[4]; \
                    NULL_CHECK_SMALL(addr); \
                    *(mtype*)addr = (mtype)LOCAL_VAR(ip[3], type); \
                    ip += 5; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_STABS_ ## suffix) \
                    *(mtype*)J_ABS(2) = (mtype)LOCAL_VAR(ip[1], type); \
                    ip += 4; \
                    INTOP_NEXT;
#define J_LOAD_INDIRECT(suffix, type, mtype) \
                INTOP_CASE(INTOP_J_LDIND2_ ## suffix) \
                { \
                    char* base = LOCAL_VAR(ip[2], char*); \
                    NULL_CHECK_SMALL(base); \
                    base = *(char**)(base + ip[3]); \
                    NULL_CHECK_SMALL(base); \
                    LOCAL_VAR(ip[1], type) = *(mtype*)(base + ip[4]); \
                    ip += 5; \
                    INTOP_NEXT; \
                }
                J_LOAD(I1, int32_t, int8_t)
                J_LOAD(U1, int32_t, uint8_t)
                J_LOAD(I2, int32_t, int16_t)
                J_LOAD(U2, int32_t, uint16_t)
                J_LOAD(4, int32_t, int32_t)
                J_LOAD(8, int64_t, int64_t)
                J_STORE(1, int32_t, int8_t)
                J_STORE(2, int32_t, int16_t)
                J_STORE(4, int32_t, int32_t)
                J_STORE(8, int64_t, int64_t)
                J_LOAD_INDIRECT(4, int32_t, int32_t)
                J_LOAD_INDIRECT(8, int64_t, int64_t)
#undef J_LOAD
#undef J_STORE
#undef J_LOAD_INDIRECT

                INTOP_CASE(INTOP_J_STX_REF)
                {
                    char* addr = LOCAL_VAR(ip[1], char*) + (size_t)LOCAL_VAR(ip[2], uint32_t) * sizeof(void*) + ip[4];
                    NULL_CHECK_SMALL(addr);
                    OBJECTREF storeObj = LOCAL_VAR_OBJREF(ip[3]);
                    SetObjectReferenceUnchecked((OBJECTREF*)addr, storeObj);
                    ip += 5;
                    INTOP_NEXT;
                }
                J_VALUE(LEAX, 6, char*, LOCAL_VAR(ip[2], char*) + (size_t)LOCAL_VAR(ip[3], uint32_t) * (size_t)ip[4] + ip[5])
                J_VALUE(LEAX8, 6, char*, LOCAL_VAR(ip[2], char*) + LOCAL_VAR(ip[3], int64_t) * (int64_t)ip[4] + ip[5])
#undef J_VALUE

                // Arrays: range check, or range check with the load or store of an element
#define J_CHECK_ELEMENT(arrayOperand, indexOperand) \
                    ArrayBase* array = LOCAL_VAR(ip[arrayOperand], ArrayBase*); \
                    uint32_t index = LOCAL_VAR(ip[indexOperand], uint32_t); \
                    NULL_CHECK(array); \
                    if (UNLIKELY(index >= array->GetNumComponents())) INTERP_THROW(kIndexOutOfRangeException)
                INTOP_CASE(INTOP_J_BOUNDS)
                    if (UNLIKELY(LOCAL_VAR(ip[1], uint32_t) >= LOCAL_VAR(ip[2], uint32_t))) INTERP_THROW(kIndexOutOfRangeException);
                    ip += 3;
                    INTOP_NEXT;
                INTOP_CASE(INTOP_J_BOUNDS_ARR)
                {
                    J_CHECK_ELEMENT(2, 1);
                    ip += 3;
                    INTOP_NEXT;
                }
#define J_LOAD_ELEMENT(suffix, type, mtype) \
                INTOP_CASE(INTOP_J_LDELEM_ ## suffix) \
                { \
                    J_CHECK_ELEMENT(2, 3); \
                    LOCAL_VAR(ip[1], type) = *(mtype*)((char*)array + (size_t)index * sizeof(mtype) + ip[4]); \
                    ip += 5; \
                    INTOP_NEXT; \
                }
#define J_STORE_ELEMENT(suffix, type) \
                INTOP_CASE(INTOP_J_STELEM_ ## suffix) \
                { \
                    J_CHECK_ELEMENT(1, 2); \
                    *(type*)((char*)array + (size_t)index * sizeof(type) + ip[4]) = LOCAL_VAR(ip[3], type); \
                    ip += 5; \
                    INTOP_NEXT; \
                }
                J_LOAD_ELEMENT(U1, int32_t, uint8_t)
                J_LOAD_ELEMENT(4, int32_t, int32_t)
                J_LOAD_ELEMENT(8, int64_t, int64_t)
                J_STORE_ELEMENT(4, int32_t)
                J_STORE_ELEMENT(8, int64_t)
#undef J_LOAD_ELEMENT
#undef J_STORE_ELEMENT
#undef J_CHECK_ELEMENT

                // Copies. The source and the destination may overlap.
#define J_COPY(destination, source, type) \
                    int64_t* from = (int64_t*)(source); \
                    int64_t* to = (int64_t*)(destination); \
                    int64_t first = from[0]; \
                    type second = *(type*)&from[1]; \
                    to[0] = first; \
                    *(type*)&to[1] = second
                INTOP_CASE(INTOP_J_MOV2) // two independent slots, for arguments
                {
                    int64_t first = LOCAL_VAR(ip[2], int64_t);
                    int64_t second = LOCAL_VAR(ip[4], int64_t);
                    LOCAL_VAR(ip[1], int64_t) = first;
                    LOCAL_VAR(ip[3], int64_t) = second;
                    ip += 5;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_MOV_12)
                {
                    J_COPY(LOCAL_VAR_ADDR(ip[1], char), LOCAL_VAR_ADDR(ip[2], char), int32_t);
                    ip += 3;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_MOV_16)
                {
                    J_COPY(LOCAL_VAR_ADDR(ip[1], char), LOCAL_VAR_ADDR(ip[2], char), int64_t);
                    ip += 3;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_MOV_24)
                {
                    int64_t* from = LOCAL_VAR_ADDR(ip[2], int64_t);
                    int64_t* to = LOCAL_VAR_ADDR(ip[1], int64_t);
                    int64_t v0 = from[0], v1 = from[1], v2 = from[2];
                    to[0] = v0; to[1] = v1; to[2] = v2;
                    ip += 3;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_MOV_32)
                {
                    int64_t* from = LOCAL_VAR_ADDR(ip[2], int64_t);
                    int64_t* to = LOCAL_VAR_ADDR(ip[1], int64_t);
                    int64_t v0 = from[0], v1 = from[1], v2 = from[2], v3 = from[3];
                    to[0] = v0; to[1] = v1; to[2] = v2; to[3] = v3;
                    ip += 3;
                    INTOP_NEXT;
                }
#define J_COPY_FIELD(size, type) \
                INTOP_CASE(INTOP_J_LDIND_ ## size) \
                { \
                    char* base = LOCAL_VAR(ip[2], char*); \
                    NULL_CHECK_SMALL(base); \
                    J_COPY(LOCAL_VAR_ADDR(ip[1], char), base + ip[3], type); \
                    ip += 4; \
                    INTOP_NEXT; \
                } \
                INTOP_CASE(INTOP_J_STIND_ ## size) \
                { \
                    char* base = LOCAL_VAR(ip[1], char*); \
                    NULL_CHECK_SMALL(base); \
                    J_COPY(base + ip[3], LOCAL_VAR_ADDR(ip[2], char), type); \
                    ip += 4; \
                    INTOP_NEXT; \
                }
                J_COPY_FIELD(12, int32_t)
                J_COPY_FIELD(16, int64_t)
#undef J_COPY_FIELD
#undef J_COPY
                INTOP_CASE(INTOP_J_STLOC_1) // small fields of a struct in the frame
                    LOCAL_VAR(ip[1], int8_t) = (int8_t)LOCAL_VAR(ip[2], int32_t);
                    ip += 3;
                    INTOP_NEXT;
                INTOP_CASE(INTOP_J_STLOC_2)
                    LOCAL_VAR(ip[1], int16_t) = (int16_t)LOCAL_VAR(ip[2], int32_t);
                    ip += 3;
                    INTOP_NEXT;
                INTOP_CASE(INTOP_J_CPOBJ)
                {
                    char* dst = LOCAL_VAR(ip[1], char*);
                    char* src = LOCAL_VAR(ip[2], char*);
                    NULL_CHECK_SMALL(dst);
                    NULL_CHECK_SMALL(src);
                    CopyValueClassUnchecked(dst + ip[3], src + ip[4], (MethodTable*)pMethod->pDataItems[ip[5]]);
                    ip += 6;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_CPBLK_IMM)
                {
                    char* dst = LOCAL_VAR(ip[1], char*);
                    char* src = LOCAL_VAR(ip[2], char*);
                    NULL_CHECK_SMALL(dst);
                    NULL_CHECK_SMALL(src);
                    memmove(dst + ip[3], src + ip[4], (size_t)ip[5]);
                    ip += 6;
                    INTOP_NEXT;
                }
                INTOP_CASE(INTOP_J_NULLCHECK)
                    NULL_CHECK_SMALL(LOCAL_VAR(ip[1], char*));
                    ip += 2;
                    INTOP_NEXT;

                // Calls of JIT helpers with integer arguments
#define J_HELPER(n, types, args) \
                INTOP_CASE(INTOP_J_HELPER_ ## n) \
                { \
                    typedef int64_t (*HELPER) types; \
                    HELPER helper = GetPossiblyIndirectHelper<HELPER>(pMethod, ip[2]); \
                    const int32_t* operands = ip; \
                    ip += 3 + (n); \
                    pFrame->ip = ip; \
                    int64_t result = helper args; \
                    LOCAL_VAR(operands[1], int64_t) = result; \
                    INTOP_NEXT; \
                }
#define J_ARG(n) LOCAL_VAR(operands[3 + (n)], int64_t)
                J_HELPER(0, (), ())
                J_HELPER(1, (int64_t), (J_ARG(0)))
                J_HELPER(2, (int64_t, int64_t), (J_ARG(0), J_ARG(1)))
                J_HELPER(3, (int64_t, int64_t, int64_t), (J_ARG(0), J_ARG(1), J_ARG(2)))
                J_HELPER(4, (int64_t, int64_t, int64_t, int64_t), (J_ARG(0), J_ARG(1), J_ARG(2), J_ARG(3)))
                J_HELPER(5, (int64_t, int64_t, int64_t, int64_t, int64_t), (J_ARG(0), J_ARG(1), J_ARG(2), J_ARG(3), J_ARG(4)))
#undef J_HELPER
#undef J_ARG

#undef J_POLL
#undef J_BRANCH
#undef J_IMM
#undef J_ABS
