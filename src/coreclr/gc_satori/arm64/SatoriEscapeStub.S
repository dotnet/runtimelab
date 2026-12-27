// Copyright (c) 2025 Vladimir Sadov
//
// Permission is hereby granted, free of charge, to any person
// obtaining a copy of this software and associated documentation
// files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use,
// copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following
// conditions:
//
// The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
// OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
// HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
// WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
// OTHER DEALINGS IN THE SOFTWARE.
//
// SatoriEscapeStub.S
//

#include "unixasmmacros.inc"

// Otherwise the standalone GC would export the stubs, and a call of a stub could go through the PLT, which trashes x16.
.macro HIDDEN_SYMBOL Name
#if defined(__APPLE__)
        .private_extern C_FUNC(\Name)
#else
        .hidden C_FUNC(\Name)
#endif
.endm

// The integer registers that need saving, other than fp and lr:
//   x0 - x11, x13, x14 - the JIT keeps values in them across a write barrier. x14 is also the dst.
//   x15, x17           - src and the place to continue from, the barrier needs them.
// Those that do not:
//   x12                - the barriers may trash it.
//   x16                - region, it is computed from src again.
//   x18                - the JIT does not use it, and on macOS it is reserved.
.macro SAVE_INTEGERS
        stp     x0,  x1,  [fp, #16]
        stp     x2,  x3,  [fp, #32]
        stp     x4,  x5,  [fp, #48]
        stp     x6,  x7,  [fp, #64]
        stp     x8,  x9,  [fp, #80]
        stp     x10, x11, [fp, #96]
        stp     x13, x14, [fp, #112]
        stp     x15, x17, [fp, #128]
.endm

.macro RESTORE_INTEGERS
        ldp     x0,  x1,  [fp, #16]
        ldp     x2,  x3,  [fp, #32]
        ldp     x4,  x5,  [fp, #48]
        ldp     x6,  x7,  [fp, #64]
        ldp     x8,  x9,  [fp, #80]
        ldp     x10, x11, [fp, #96]
        ldp     x13, x14, [fp, #112]
        ldp     x15, x17, [fp, #128]
.endm

//
// void SatoriEscapeStub(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
//
// The write barriers jump here when a thread-local object escapes. (see SatoriRegion::m_escapeFunc)
// The JIT keeps values in the vector registers across a write barrier. They are not saved here, because the code that
// this calls is compiled without the use of vector registers. See SatoriEscapeWorker.
//
// This is not a call, so that lr stays the return address of the barrier. Thus the barrier has nothing to save, and
// a stack walk goes from here to the caller of the barrier. The arguments are where the write barriers have them.
// This is not callable from C++.
//
// On entry:
//   x15 - src
//   x16 - region
//   x17 - the place in the barrier to continue from
//   (dst is not used and is not passed)
//
// On exit:
//   x0 - x11, x13 - x16, lr and all vector and predicate registers are preserved.
//   x12 and x17 are trashed.
//
HIDDEN_SYMBOL SatoriEscapeStub
NESTED_ENTRY SatoriEscapeStub, _TEXT, NoHandler
        PROLOG_SAVE_REG_PAIR_INDEXED fp, lr, -144
        SAVE_INTEGERS

        mov     x1, x15
        mov     x2, x16
        bl      C_FUNC(SatoriEscapeWorker)

        RESTORE_INTEGERS
        and     x16, x15, #0xFFFFFFFFFFE00000   // source region
        .cfi_def_cfa_register sp
        EPILOG_RESTORE_REG_PAIR_INDEXED fp, lr, 144
        EPILOG_BRANCH_REG x17
NESTED_END SatoriEscapeStub, _TEXT

#ifdef _DEBUG

.macro STORE_VECTORS Base
        stp     q0,  q1,  [\Base, #(16 * 0)]
        stp     q2,  q3,  [\Base, #(16 * 2)]
        stp     q4,  q5,  [\Base, #(16 * 4)]
        stp     q6,  q7,  [\Base, #(16 * 6)]
        stp     q8,  q9,  [\Base, #(16 * 8)]
        stp     q10, q11, [\Base, #(16 * 10)]
        stp     q12, q13, [\Base, #(16 * 12)]
        stp     q14, q15, [\Base, #(16 * 14)]
        stp     q16, q17, [\Base, #(16 * 16)]
        stp     q18, q19, [\Base, #(16 * 18)]
        stp     q20, q21, [\Base, #(16 * 20)]
        stp     q22, q23, [\Base, #(16 * 22)]
        stp     q24, q25, [\Base, #(16 * 24)]
        stp     q26, q27, [\Base, #(16 * 26)]
        stp     q28, q29, [\Base, #(16 * 28)]
        stp     q30, q31, [\Base, #(16 * 30)]
.endm

.macro LOAD_VECTORS Base
        ldp     q0,  q1,  [\Base, #(16 * 0)]
        ldp     q2,  q3,  [\Base, #(16 * 2)]
        ldp     q4,  q5,  [\Base, #(16 * 4)]
        ldp     q6,  q7,  [\Base, #(16 * 6)]
        ldp     q8,  q9,  [\Base, #(16 * 8)]
        ldp     q10, q11, [\Base, #(16 * 10)]
        ldp     q12, q13, [\Base, #(16 * 12)]
        ldp     q14, q15, [\Base, #(16 * 14)]
        ldp     q16, q17, [\Base, #(16 * 16)]
        ldp     q18, q19, [\Base, #(16 * 18)]
        ldp     q20, q21, [\Base, #(16 * 20)]
        ldp     q22, q23, [\Base, #(16 * 22)]
        ldp     q24, q25, [\Base, #(16 * 24)]
        ldp     q26, q27, [\Base, #(16 * 26)]
        ldp     q28, q29, [\Base, #(16 * 28)]
        ldp     q30, q31, [\Base, #(16 * 30)]
.endm

// Trashes x16 and x17.
.macro CHECK_VECTOR N
        ldr     x16, [x12, #(\N * 16)]
        umov    x17, v\N\().d[0]
        cmp     x16, x17
        ldr     x16, [x12, #(\N * 16 + 8)]
        umov    x17, v\N\().d[1]
        ccmp    x16, x17, #0, eq
        mov     w16, #\N
        bne     1f
.endm

//
// void SatoriEscapeCheckStub128(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
//
// Used instead of SatoriEscapeStub in Checked and Debug builds, to verify that SatoriEscapeStub and the code that it calls
// preserve the vector registers. The registers are filled with a pattern (g_satoriEscapeCheckPattern) for the call,
// since a change of a register that the caller does not use would not be noticed otherwise.
// The entry and exit conditions are the same as for SatoriEscapeStub.
//
HIDDEN_SYMBOL SatoriEscapeCheckStub128
NESTED_ENTRY SatoriEscapeCheckStub128, _TEXT, NoHandler
        PROLOG_SAVE_REG_PAIR_INDEXED fp, lr, -32
        str     x17, [fp, #16]

        sub     sp, sp, #512
        STORE_VECTORS sp
        PREPARE_EXTERNAL_VAR g_satoriEscapeCheckPattern, x12
        LOAD_VECTORS x12

        adr     x17, 2f
        bl      C_FUNC(SatoriEscapeStub)
    2:

        PREPARE_EXTERNAL_VAR g_satoriEscapeCheckPattern, x12
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        CHECK_VECTOR \N
        .endr
        .irp    N, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        CHECK_VECTOR \N
        .endr
        LOAD_VECTORS sp

        and     x16, x15, #0xFFFFFFFFFFE00000   // source region
        ldr     x17, [fp, #16]
        .cfi_remember_state
        EPILOG_STACK_RESTORE
        .cfi_def_cfa_register sp
        EPILOG_RESTORE_REG_PAIR_INDEXED fp, lr, 32
        EPILOG_BRANCH_REG x17
        .cfi_restore_state

    1:
        mov     w0, w16
        bl      C_FUNC(SatoriEscapeCheckFailed)
        EMIT_BREAKPOINT
NESTED_END SatoriEscapeCheckStub128, _TEXT

.arch_extension sve

// z0 - z31, followed by p0 - p15. This takes 34 vectors, since a predicate register has a bit for every byte of a vector.
// Trashes x17.
.macro STORE_SVE Base
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        str     z\N, [\Base, #\N, mul vl]
        .endr
        .irp    N, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        str     z\N, [\Base, #\N, mul vl]
        .endr
        addvl   x17, \Base, #31
        addvl   x17, x17, #1
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        str     p\N, [x17, #\N, mul vl]
        .endr
.endm

.macro LOAD_SVE Base
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        ldr     z\N, [\Base, #\N, mul vl]
        .endr
        .irp    N, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        ldr     z\N, [\Base, #\N, mul vl]
        .endr
        addvl   x17, \Base, #31
        addvl   x17, x17, #1
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        ldr     p\N, [x17, #\N, mul vl]
        .endr
.endm

//
// void SatoriEscapeCheckStubSve(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
//
// The same as SatoriEscapeCheckStub128, but for the machines that have SVE. Checks the vector registers at their full width
// and the predicate registers.
//
HIDDEN_SYMBOL SatoriEscapeCheckStubSve
NESTED_ENTRY SatoriEscapeCheckStubSve, _TEXT, NoHandler
        PROLOG_SAVE_REG_PAIR_INDEXED fp, lr, -160
        str     x17, [fp, #144]                 // after the space that SAVE_INTEGERS uses

        addvl   sp, sp, #-17
        addvl   sp, sp, #-17
        STORE_SVE sp
        PREPARE_EXTERNAL_VAR g_satoriEscapeCheckPattern, x12
        LOAD_SVE x12

        adr     x17, 1f
        bl      C_FUNC(SatoriEscapeStub)
    1:

        SAVE_INTEGERS
        addvl   sp, sp, #-17
        addvl   sp, sp, #-17
        STORE_SVE sp
        mov     x0, sp
        rdvl    x1, #1
        bl      C_FUNC(SatoriEscapeCheckSve)

        addvl   sp, sp, #17
        addvl   sp, sp, #17
        LOAD_SVE sp
        RESTORE_INTEGERS

        and     x16, x15, #0xFFFFFFFFFFE00000   // source region
        ldr     x17, [fp, #144]
        EPILOG_STACK_RESTORE
        .cfi_def_cfa_register sp
        EPILOG_RESTORE_REG_PAIR_INDEXED fp, lr, 160
        EPILOG_BRANCH_REG x17
NESTED_END SatoriEscapeCheckStubSve, _TEXT

#endif // _DEBUG
