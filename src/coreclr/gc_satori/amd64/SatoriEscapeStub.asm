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

        extern  SatoriEscapeWorker:proc

_TEXT   segment para 'CODE'

;
; void SatoriEscapeStub(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
;
; The write barriers call this when a thread-local object escapes. (see SatoriRegion::m_escapeFunc)
; The JIT keeps values in the vector registers across a write barrier. They are not saved here, because the code that
; this calls does not use vector registers. See SatoriEscapeWorker.
;
; On entry:
;   rcx - dst
;   rdx - src
;   r8  - region
;   The stack may be misaligned by 8 bytes.
;
; On exit:
;   rcx, rdx, r8 and all vector registers are preserved.
;   rax, r9, r10, r11 are trashed.
;
        align   16
        public  SatoriEscapeStub
SatoriEscapeStub proc frame
        push    rbp
        .pushreg rbp
        mov     rbp, rsp
        .setframe rbp, 0
        .endprolog

        push    rcx
        push    rdx
        sub     rsp, 20h                        ; shadow space
        and     rsp, -16

        call    SatoriEscapeWorker

        mov     rcx, [rbp - 8]
        mov     rdx, [rbp - 10h]
        mov     r8,  rdx
        and     r8,  0FFFFFFFFFFE00000h         ; source region

        lea     rsp, [rbp]
        pop     rbp
        ret
SatoriEscapeStub endp

ifdef _DEBUG

        extern  SatoriEscapeCheckFailed:proc
        extern  g_satoriEscapeCheckPattern:qword

;
; void SatoriEscapeCheckStub128(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
; void SatoriEscapeCheckStub256(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
; void SatoriEscapeCheckStub512(SatoriObject** dst, SatoriObject* src, SatoriRegion* region)
;
; Used instead of SatoriEscapeStub in Checked and Debug builds, to verify that SatoriEscapeStub and the code that it calls
; preserve the vector registers at the full width that the machine has. The registers are filled with a pattern for the call,
; since a change of a register that the caller does not use, or whose upper part is zero, would not be noticed otherwise.
; The entry and exit conditions are the same as for SatoriEscapeStub.
;
; g_satoriEscapeCheckPattern has 32 vectors of the largest size, followed by 8 masks. The smaller vectors use the start of it.
;

CHECK_MASKS     EQU 32 * 64
SAVED_VECTORS   EQU 40h                 ; after the shadow space, aligned for any vector
SAVED_MASKS     EQU SAVED_VECTORS + CHECK_MASKS

; Expands "Op N" for the registers from First to Last.
FOR_REGS macro First, Last, Op
        REG_NUM = First
        repeat  Last - First + 1
        Op      %REG_NUM
        REG_NUM = REG_NUM + 1
        endm
        endm

SAVE_128 macro N
        movdqa  xmmword ptr [rsp + SAVED_VECTORS + N * 16], xmm&N
        endm
FILL_128 macro N
        movdqa  xmm&N, xmmword ptr [r10 + N * 16]
        endm
CHECK_128 macro N
        mov     eax, N
        pxor    xmm&N, xmmword ptr [r10 + N * 16]
        ptest   xmm&N, xmm&N
        jnz     Failed
        endm
RESTORE_128 macro N
        movdqa  xmm&N, xmmword ptr [rsp + SAVED_VECTORS + N * 16]
        endm

SAVE_256 macro N
        vmovdqa ymmword ptr [rsp + SAVED_VECTORS + N * 32], ymm&N
        endm
FILL_256 macro N
        vmovdqa ymm&N, ymmword ptr [r10 + N * 32]
        endm
CHECK_256 macro N
        mov     eax, N
        vxorps  ymm&N, ymm&N, ymmword ptr [r10 + N * 32]
        vptest  ymm&N, ymm&N
        jnz     Failed
        endm
RESTORE_256 macro N
        vmovdqa ymm&N, ymmword ptr [rsp + SAVED_VECTORS + N * 32]
        endm

SAVE_512 macro N
        vmovdqa64 zmmword ptr [rsp + SAVED_VECTORS + N * 64], zmm&N
        endm
FILL_512 macro N
        vmovdqa64 zmm&N, zmmword ptr [r10 + N * 64]
        endm
CHECK_512 macro N
        mov     eax, N
        vpcmpeqq k1, zmm&N, zmmword ptr [r10 + N * 64]
        kortestb k1, k1                 ; CF is set when all 8 are equal
        jnc     Failed
        endm
RESTORE_512 macro N
        vmovdqa64 zmm&N, zmmword ptr [rsp + SAVED_VECTORS + N * 64]
        endm

SAVE_MASK macro N
        kmovq   qword ptr [rsp + SAVED_MASKS + N * 8], k&N
        endm
FILL_MASK macro N
        kmovq   k&N, qword ptr [r10 + CHECK_MASKS + N * 8]
        endm
CHECK_MASK macro N
        mov     eax, 32 + N
        kmovq   r11, k&N
        cmp     r11, qword ptr [r10 + CHECK_MASKS + N * 8]
        jne     Failed
        endm
RESTORE_MASK macro N
        kmovq   k&N, qword ptr [rsp + SAVED_MASKS + N * 8]
        endm

CHECK_STUB macro Bits, LastReg, FrameSize
        align   16
        public  SatoriEscapeCheckStub&Bits
SatoriEscapeCheckStub&Bits proc frame
        push    rbp
        .pushreg rbp
        mov     rbp, rsp
        .setframe rbp, 0
        .endprolog

        sub     rsp, FrameSize
        and     rsp, -64

        lea     r10, g_satoriEscapeCheckPattern
        FOR_REGS 0, LastReg, SAVE_&Bits
        FOR_REGS 0, LastReg, FILL_&Bits
if Bits eq 512
        FOR_REGS 1, 7, SAVE_MASK
        FOR_REGS 1, 7, FILL_MASK
endif

        call    SatoriEscapeStub

        lea     r10, g_satoriEscapeCheckPattern
if Bits eq 512
        FOR_REGS 1, 7, CHECK_MASK       ; before the vectors, since CHECK_512 changes k1
endif
        FOR_REGS 0, LastReg, CHECK_&Bits
        FOR_REGS 0, LastReg, RESTORE_&Bits
if Bits eq 512
        FOR_REGS 1, 7, RESTORE_MASK
endif

        lea     rsp, [rbp]
        pop     rbp
        ret

    Failed:
        mov     ecx, eax
        call    SatoriEscapeCheckFailed
        int     3
SatoriEscapeCheckStub&Bits endp
        endm

        CHECK_STUB 128, 15, SAVED_VECTORS + 16 * 16
        CHECK_STUB 256, 15, SAVED_VECTORS + 16 * 32
        CHECK_STUB 512, 31, SAVED_MASKS + 8 * 8

endif ; _DEBUG

_TEXT   ends

        end
