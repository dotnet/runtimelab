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

.intel_syntax noprefix
#include "unixasmmacros.inc"

// Otherwise the standalone GC would export the stubs.
.macro HIDDEN_SYMBOL Name
#if defined(__APPLE__)
        .private_extern C_FUNC(\Name)
#else
        .hidden C_FUNC(\Name)
#endif
.endm

//
// void SatoriEscapeStub(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
//
// The write barriers call this when a thread-local object escapes. (see SatoriRegion::m_escapeFunc)
// The JIT keeps values in the vector registers across a write barrier. They are not saved here, because the code that
// this calls is compiled without the use of vector registers. See SatoriEscapeWorker.
//
// On entry:
//   rdi - dst
//   rsi - src
//   rdx - region
//   The stack may be misaligned by 8 bytes.
//
// On exit:
//   rdi, rsi, rdx and all vector registers are preserved.
//   rax, rcx, r8, r9, r10, r11 are trashed.
//
HIDDEN_SYMBOL SatoriEscapeStub
NESTED_ENTRY SatoriEscapeStub, _TEXT, NoHandler
        push_nonvol_reg rbp
        mov     rbp, rsp
        set_cfa_register rbp, (2*8)
        END_PROLOGUE

        push    rdi
        push    rsi
        and     rsp, -16

        call    C_FUNC(SatoriEscapeWorker)

        mov     rdi, [rbp - 8]
        mov     rsi, [rbp - 16]
        mov     rdx, rsi
        and     rdx, 0xFFFFFFFFFFE00000         // source region

        RESET_FRAME_WITH_RBP
        ret
NESTED_END SatoriEscapeStub, _TEXT

#ifdef _DEBUG

//
// void SatoriEscapeCheckStub128(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
// void SatoriEscapeCheckStub256(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
// void SatoriEscapeCheckStub512(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
//
// Used instead of SatoriEscapeStub in Checked and Debug builds, to verify that SatoriEscapeStub and the code that it calls
// preserve the vector registers at the full width that the machine has. The registers are filled with a pattern for the call,
// since a change of a register that the caller does not use, or whose upper part is zero, would not be noticed otherwise.
// The entry and exit conditions are the same as for SatoriEscapeStub.
//
// g_satoriEscapeCheckPattern has 32 vectors of the largest size, followed by 8 masks. The smaller vectors use the start of it.
//

#define CHECK_MASKS (32 * 64)

// Expands "Op N" for the registers 0 - 15 or 0 - 31.
.macro FOR_16_REGS Op
        .irp    N, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
        \Op     \N
        .endr
.endm

.macro FOR_32_REGS Op
        FOR_16_REGS \Op
        .irp    N, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
        \Op     \N
        .endr
.endm

.macro SAVE_128 N
        movdqa  xmmword ptr [rsp + \N * 16], xmm\N
.endm
.macro FILL_128 N
        movdqa  xmm\N, xmmword ptr [r10 + \N * 16]
.endm
.macro CHECK_128 N
        mov     eax, \N
        pxor    xmm\N, xmmword ptr [r10 + \N * 16]
        ptest   xmm\N, xmm\N
        jnz     1f
.endm
.macro RESTORE_128 N
        movdqa  xmm\N, xmmword ptr [rsp + \N * 16]
.endm

.macro SAVE_256 N
        vmovdqa ymmword ptr [rsp + \N * 32], ymm\N
.endm
.macro FILL_256 N
        vmovdqa ymm\N, ymmword ptr [r10 + \N * 32]
.endm
.macro CHECK_256 N
        mov     eax, \N
        vxorps  ymm\N, ymm\N, ymmword ptr [r10 + \N * 32]
        vptest  ymm\N, ymm\N
        jnz     1f
.endm
.macro RESTORE_256 N
        vmovdqa ymm\N, ymmword ptr [rsp + \N * 32]
.endm

.macro SAVE_512 N
        vmovdqa64 zmmword ptr [rsp + \N * 64], zmm\N
.endm
.macro FILL_512 N
        vmovdqa64 zmm\N, zmmword ptr [r10 + \N * 64]
.endm
.macro CHECK_512 N
        mov     eax, \N
        vpcmpeqq k1, zmm\N, zmmword ptr [r10 + \N * 64]
        kortestb k1, k1                 // CF is set when all 8 are equal
        jnc     1f
.endm
.macro RESTORE_512 N
        vmovdqa64 zmm\N, zmmword ptr [rsp + \N * 64]
.endm

.macro SAVE_MASK N
        kmovq   qword ptr [rsp + CHECK_MASKS + \N * 8], k\N
.endm
.macro FILL_MASK N
        kmovq   k\N, qword ptr [r10 + CHECK_MASKS + \N * 8]
.endm
.macro CHECK_MASK N
        mov     eax, 32 + \N
        kmovq   r11, k\N
        cmp     r11, qword ptr [r10 + CHECK_MASKS + \N * 8]
        jne     1f
.endm
.macro RESTORE_MASK N
        kmovq   k\N, qword ptr [rsp + CHECK_MASKS + \N * 8]
.endm

// k0 is not checked, the JIT does not use it.
.macro FOR_MASKS Op
        .irp    N, 1, 2, 3, 4, 5, 6, 7
        \Op     \N
        .endr
.endm

.macro CHECK_STUB Bits, RegCount, FrameSize
HIDDEN_SYMBOL SatoriEscapeCheckStub\Bits
NESTED_ENTRY SatoriEscapeCheckStub\Bits, _TEXT, NoHandler
        push_nonvol_reg rbp
        mov     rbp, rsp
        set_cfa_register rbp, (2*8)
        END_PROLOGUE

        sub     rsp, \FrameSize
        and     rsp, -64

        lea     r10, [C_VAR(g_satoriEscapeCheckPattern)]
        FOR_\RegCount\()_REGS SAVE_\Bits
        FOR_\RegCount\()_REGS FILL_\Bits
        .if \Bits == 512
        FOR_MASKS SAVE_MASK
        FOR_MASKS FILL_MASK
        .endif

        call    C_FUNC(SatoriEscapeStub)

        lea     r10, [C_VAR(g_satoriEscapeCheckPattern)]
        .if \Bits == 512
        FOR_MASKS CHECK_MASK            // before the vectors, since CHECK_512 changes k1
        .endif
        FOR_\RegCount\()_REGS CHECK_\Bits
        FOR_\RegCount\()_REGS RESTORE_\Bits
        .if \Bits == 512
        FOR_MASKS RESTORE_MASK
        .endif

        .cfi_remember_state
        RESET_FRAME_WITH_RBP
        ret
        .cfi_restore_state

    1:
        mov     edi, eax
        call    C_FUNC(SatoriEscapeCheckFailed)
        int3
NESTED_END SatoriEscapeCheckStub\Bits, _TEXT
.endm

        CHECK_STUB 128, 16, (16 * 16)
        CHECK_STUB 256, 16, (16 * 32)
        CHECK_STUB 512, 32, (CHECK_MASKS + 8 * 8)

#endif // _DEBUG
