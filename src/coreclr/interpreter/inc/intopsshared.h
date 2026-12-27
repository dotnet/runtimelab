// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _INTOPSSHARED_H_
#define _INTOPSSHARED_H_

// Whether the interpreter runs each instruction in a function of its own, see interpexechandlers.h. Otherwise, one function has
// the handlers of all instructions. The combinations in interpcombinations.def don't exist then: every handler ends with a jump
// to any of the others, so the time to compile that function grows with the square of their number.
// Without optimizations (Debug builds), the functions are too large for the positions in the bytecode, see InitializeOpcodeSlots.
#ifndef INTERP_USE_HANDLER_FUNCTIONS
#if defined(HOST_ARM64) && defined(__clang__) && defined(__OPTIMIZE__) && !defined(TARGET_WINDOWS)
#if __has_attribute(preserve_none) && __has_cpp_attribute(clang::musttail)
#define INTERP_USE_HANDLER_FUNCTIONS 1
#endif
#endif
#ifndef INTERP_USE_HANDLER_FUNCTIONS
#define INTERP_USE_HANDLER_FUNCTIONS 0
#endif
#endif // !INTERP_USE_HANDLER_FUNCTIONS

#define OPDEF(a,b,c,d,e,f) a,
typedef enum
{
#include "intops.def"
    INTOP_LAST
} InterpOpcode;
#undef OPDEF

// How the second instruction of a combination (see interpcombinations.def) uses the result of the first one
enum InterpCombinationLink
{
    INTERP_LINK_N = 0, // not at all
    // As its operand with this number. The result is not stored, nothing else uses it.
    INTERP_LINK_F1 = 1,
    INTERP_LINK_F2 = 2,
    INTERP_LINK_F3 = 3,
    INTERP_LINK_F4 = 4,
    INTERP_LINK_OPERAND_MASK = 7,
    // The same, but the result is stored too
    INTERP_LINK_KEEP = 8,
    INTERP_LINK_K1 = INTERP_LINK_KEEP | 1,
    INTERP_LINK_K2 = INTERP_LINK_KEEP | 2,
    INTERP_LINK_K3 = INTERP_LINK_KEEP | 3,
    INTERP_LINK_K4 = INTERP_LINK_KEEP | 4
};

// In published bytecode, the lower bits of the slot are the opcode. The runtime can use the other bits, see InterpEncodeOpcode.
#define INTERP_OPCODE_BITS 12

inline InterpOpcode InterpGetOpcode(int32_t slot)
{
    static_assert(INTOP_LAST <= (1 << INTERP_OPCODE_BITS), "Too many opcodes");
    return (InterpOpcode)(slot & ((1 << INTERP_OPCODE_BITS) - 1));
}

#endif
