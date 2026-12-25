// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Handlers of the opcodes that only the optimizing compiler emits (see the end of intops.def). Included in the dispatch
// loop of InterpExecMethod. A handler reads all its operands before it writes the result, which may be in the same slot.

                INTOP_CASE(INTOP_J_ENTRY) // zeroes the slots that are reported to the GC
                {
                    ZeroSlots(LOCAL_VAR_ADDR(ip[1], int8_t), ip[2]);
                    INTOP_POLL();
                    ip += 3;
                    INTOP_NEXT;
                }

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
