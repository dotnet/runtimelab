// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _INTOPSSHARED_H_
#define _INTOPSSHARED_H_

#define OPDEF(a,b,c,d,e,f) a,
typedef enum
{
#include "intops.def"
    INTOP_LAST
} InterpOpcode;
#undef OPDEF

// In published bytecode, the lower bits of the slot are the opcode. The runtime can use the other bits, see InterpEncodeOpcode.
#define INTERP_OPCODE_BITS 12

inline InterpOpcode InterpGetOpcode(int32_t slot)
{
    static_assert(INTOP_LAST <= (1 << INTERP_OPCODE_BITS), "Too many opcodes");
    return (InterpOpcode)(slot & ((1 << INTERP_OPCODE_BITS) - 1));
}

#endif
