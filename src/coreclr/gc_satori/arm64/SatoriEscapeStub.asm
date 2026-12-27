; Copyright (c) 2025 Vladimir Sadov
;
; Permission is hereby granted, free of charge, to any person
; obtaining a copy of this software and associated documentation
; files (the "Software"), to deal in the Software without
; restriction, including without limitation the rights to use,
; copy, modify, merge, publish, distribute, sublicense, and/or sell
; copies of the Software, and to permit persons to whom the
; Software is furnished to do so, subject to the following
; conditions:
;
; The above copyright notice and this permission notice shall be
; included in all copies or substantial portions of the Software.
;
; THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
; EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
; OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
; NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
; HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
; WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
; FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
; OTHER DEALINGS IN THE SOFTWARE.
;
; SatoriEscapeStub.asm
;

#include "ksarm64.h"

    EXTERN SatoriEscapeWorker

    TEXTAREA

;
; void SatoriEscapeStub(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
;
; The write barriers jump here when a thread-local object escapes. (see SatoriRegion::m_escapeFunc)
; The JIT keeps values in the vector registers across a write barrier. They are not saved here, because the code that
; this calls does not use vector registers. See SatoriEscapeWorker.
;
; This is not a call, so that lr stays the return address of the barrier. Thus the barrier has nothing to save, and
; a stack walk goes from here to the caller of the barrier. The arguments are where the write barriers have them.
; This is not callable from C++.
;
; On entry:
;   x15 - src
;   x16 - region
;   x17 - the place in the barrier to continue from
;   (dst is not used and is not passed)
;
; On exit:
;   x0 - x11, x13 - x16, lr and all vector registers are preserved.
;   x12 and x17 are trashed.
;
; The registers that need saving, other than fp and lr:
;   x0 - x11, x13, x14 - the JIT keeps values in them across a write barrier. x14 is also the dst.
;   x15, x17           - src and the place to continue from, the barrier needs them.
; Those that do not:
;   x12                - the barriers may trash it.
;   x16                - region, it is computed from src again.
;   x18                - it is reserved for the TEB.
;
    NESTED_ENTRY SatoriEscapeStub
        PROLOG_SAVE_REG_PAIR fp, lr, #-144!

        stp     x0,  x1,  [fp, #16]
        stp     x2,  x3,  [fp, #32]
        stp     x4,  x5,  [fp, #48]
        stp     x6,  x7,  [fp, #64]
        stp     x8,  x9,  [fp, #80]
        stp     x10, x11, [fp, #96]
        stp     x13, x14, [fp, #112]
        stp     x15, x17, [fp, #128]

        mov     x1, x15
        mov     x2, x16
        bl      SatoriEscapeWorker

        ldp     x0,  x1,  [fp, #16]
        ldp     x2,  x3,  [fp, #32]
        ldp     x4,  x5,  [fp, #48]
        ldp     x6,  x7,  [fp, #64]
        ldp     x8,  x9,  [fp, #80]
        ldp     x10, x11, [fp, #96]
        ldp     x13, x14, [fp, #112]
        ldp     x15, x17, [fp, #128]
        and     x16, x15, #0xFFFFFFFFFFE00000   ; source region

        EPILOG_RESTORE_REG_PAIR fp, lr, #144!
        EPILOG_NOP br x17
    NESTED_END SatoriEscapeStub

#ifdef _DEBUG

    EXTERN SatoriEscapeCheckFailed
    EXTERN g_satoriEscapeCheckPattern

    MACRO
        STORE_VECTORS $Base

        stp     q0,  q1,  [$Base, #(16 * 0)]
        stp     q2,  q3,  [$Base, #(16 * 2)]
        stp     q4,  q5,  [$Base, #(16 * 4)]
        stp     q6,  q7,  [$Base, #(16 * 6)]
        stp     q8,  q9,  [$Base, #(16 * 8)]
        stp     q10, q11, [$Base, #(16 * 10)]
        stp     q12, q13, [$Base, #(16 * 12)]
        stp     q14, q15, [$Base, #(16 * 14)]
        stp     q16, q17, [$Base, #(16 * 16)]
        stp     q18, q19, [$Base, #(16 * 18)]
        stp     q20, q21, [$Base, #(16 * 20)]
        stp     q22, q23, [$Base, #(16 * 22)]
        stp     q24, q25, [$Base, #(16 * 24)]
        stp     q26, q27, [$Base, #(16 * 26)]
        stp     q28, q29, [$Base, #(16 * 28)]
        stp     q30, q31, [$Base, #(16 * 30)]
    MEND

    MACRO
        LOAD_VECTORS $Base

        ldp     q0,  q1,  [$Base, #(16 * 0)]
        ldp     q2,  q3,  [$Base, #(16 * 2)]
        ldp     q4,  q5,  [$Base, #(16 * 4)]
        ldp     q6,  q7,  [$Base, #(16 * 6)]
        ldp     q8,  q9,  [$Base, #(16 * 8)]
        ldp     q10, q11, [$Base, #(16 * 10)]
        ldp     q12, q13, [$Base, #(16 * 12)]
        ldp     q14, q15, [$Base, #(16 * 14)]
        ldp     q16, q17, [$Base, #(16 * 16)]
        ldp     q18, q19, [$Base, #(16 * 18)]
        ldp     q20, q21, [$Base, #(16 * 20)]
        ldp     q22, q23, [$Base, #(16 * 22)]
        ldp     q24, q25, [$Base, #(16 * 24)]
        ldp     q26, q27, [$Base, #(16 * 26)]
        ldp     q28, q29, [$Base, #(16 * 28)]
        ldp     q30, q31, [$Base, #(16 * 30)]
    MEND

; Trashes x16 and x17.
    MACRO
        CHECK_VECTOR $N

        ldr     x16, [x12, #($N * 16)]
        umov    x17, v$N..d[0]
        cmp     x16, x17
        ldr     x16, [x12, #($N * 16 + 8)]
        umov    x17, v$N..d[1]
        ccmpeq  x16, x17, #0
        mov     w16, #$N
        bne     Failed
    MEND

    MACRO
        CHECK_VECTORS $N0, $N1, $N2, $N3, $N4, $N5, $N6, $N7

        CHECK_VECTOR $N0
        CHECK_VECTOR $N1
        CHECK_VECTOR $N2
        CHECK_VECTOR $N3
        CHECK_VECTOR $N4
        CHECK_VECTOR $N5
        CHECK_VECTOR $N6
        CHECK_VECTOR $N7
    MEND

;
; void SatoriEscapeCheckStub128(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
;
; Used instead of SatoriEscapeStub in Checked and Debug builds, to verify that SatoriEscapeStub and the code that it calls
; preserve the vector registers. The registers are filled with a pattern (g_satoriEscapeCheckPattern) for the call,
; since a change of a register that the caller does not use would not be noticed otherwise.
; The entry and exit conditions are the same as for SatoriEscapeStub.
;
; NB: Loading a q register clears the rest of the SVE register, when SVE is wider than 128 bits. The JIT does not use SVE then,
;     unless DOTNET_JitUseScalableVectorT is set.
;
    NESTED_ENTRY SatoriEscapeCheckStub128
        PROLOG_SAVE_REG_PAIR fp, lr, #-32!

        str     x17, [fp, #16]
        sub     sp, sp, #512
        STORE_VECTORS sp
        adrp    x12, g_satoriEscapeCheckPattern
        add     x12, x12, g_satoriEscapeCheckPattern
        LOAD_VECTORS x12

        adr     x17, Checks
        bl      SatoriEscapeStub

Checks
        adrp    x12, g_satoriEscapeCheckPattern
        add     x12, x12, g_satoriEscapeCheckPattern
        CHECK_VECTORS 0, 1, 2, 3, 4, 5, 6, 7
        CHECK_VECTORS 8, 9, 10, 11, 12, 13, 14, 15
        CHECK_VECTORS 16, 17, 18, 19, 20, 21, 22, 23
        CHECK_VECTORS 24, 25, 26, 27, 28, 29, 30, 31
        b       Passed

Failed
        mov     w0, w16
        bl      SatoriEscapeCheckFailed
        EMIT_BREAKPOINT

Passed
        LOAD_VECTORS sp
        and     x16, x15, #0xFFFFFFFFFFE00000   ; source region
        ldr     x17, [fp, #16]

        EPILOG_STACK_RESTORE
        EPILOG_RESTORE_REG_PAIR fp, lr, #32!
        EPILOG_NOP br x17
    NESTED_END SatoriEscapeCheckStub128

#endif ; _DEBUG

    END
