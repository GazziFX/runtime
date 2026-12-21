;; Licensed to the .NET Foundation under one or more agreements.
;; The .NET Foundation licenses this file to you under the MIT license.

;; Helpers of the native exception handling of LLVM code on Windows x64 (see NativeExceptionHandling.cpp).
;; The layout of the context must match "NativeContext" there.

OFFSETOF__NativeContext__Rbx  equ 3 * 8
OFFSETOF__NativeContext__Rsp  equ 4 * 8
OFFSETOF__NativeContext__Rbp  equ 5 * 8
OFFSETOF__NativeContext__Rsi  equ 6 * 8
OFFSETOF__NativeContext__Rdi  equ 7 * 8
OFFSETOF__NativeContext__R12  equ 12 * 8
OFFSETOF__NativeContext__R13  equ 13 * 8
OFFSETOF__NativeContext__R14  equ 14 * 8
OFFSETOF__NativeContext__R15  equ 15 * 8
OFFSETOF__NativeContext__Rip  equ 16 * 8
OFFSETOF__NativeContext__Xmm6 equ 18 * 8

_TEXT segment para 'CODE'

;; void RhpLlvmCaptureNonvolatileContext(NativeContext* pContext)
;;
;; Stores the nonvolatile registers of the caller, and its stack pointer and instruction pointer as they are
;; after this call returns.
RhpLlvmCaptureNonvolatileContext proc public
        mov     [rcx + OFFSETOF__NativeContext__Rbx], rbx
        mov     [rcx + OFFSETOF__NativeContext__Rbp], rbp
        mov     [rcx + OFFSETOF__NativeContext__Rsi], rsi
        mov     [rcx + OFFSETOF__NativeContext__Rdi], rdi
        mov     [rcx + OFFSETOF__NativeContext__R12], r12
        mov     [rcx + OFFSETOF__NativeContext__R13], r13
        mov     [rcx + OFFSETOF__NativeContext__R14], r14
        mov     [rcx + OFFSETOF__NativeContext__R15], r15
        lea     rax, [rsp + 8]
        mov     [rcx + OFFSETOF__NativeContext__Rsp], rax
        mov     rax, [rsp]
        mov     [rcx + OFFSETOF__NativeContext__Rip], rax
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 0 * 16], xmm6
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 1 * 16], xmm7
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 2 * 16], xmm8
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 3 * 16], xmm9
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 4 * 16], xmm10
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 5 * 16], xmm11
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 6 * 16], xmm12
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 7 * 16], xmm13
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 8 * 16], xmm14
        movups  [rcx + OFFSETOF__NativeContext__Xmm6 + 9 * 16], xmm15
        ret
RhpLlvmCaptureNonvolatileContext endp

;; void RhpLlvmRestoreNonvolatileContext(NativeContext* pContext, size_t shadowStackPopCount, size_t rax)
;;
;; Resumes execution in the given context, with "rax" set to the given value. Drops the given number of return
;; addresses from the CET shadow stack first, if it is enabled: those of the frames being unwound, and the one of
;; this call.
RhpLlvmRestoreNonvolatileContext proc public
        xor     r9, r9
        rdsspq  r9                              ; r9 stays 0 if shadow stacks are not enabled
        test    r9, r9
        je      NoShadowStack
        ; "incsspq" uses only the lowest 8 bits of its operand.
        mov     r9, 255
PopLoop:
        cmp     rdx, r9
        cmovb   r9, rdx
        incsspq r9
        sub     rdx, r9
        ja      PopLoop
NoShadowStack:
        mov     rbx, [rcx + OFFSETOF__NativeContext__Rbx]
        mov     rbp, [rcx + OFFSETOF__NativeContext__Rbp]
        mov     rsi, [rcx + OFFSETOF__NativeContext__Rsi]
        mov     rdi, [rcx + OFFSETOF__NativeContext__Rdi]
        mov     r12, [rcx + OFFSETOF__NativeContext__R12]
        mov     r13, [rcx + OFFSETOF__NativeContext__R13]
        mov     r14, [rcx + OFFSETOF__NativeContext__R14]
        mov     r15, [rcx + OFFSETOF__NativeContext__R15]
        movups  xmm6, [rcx + OFFSETOF__NativeContext__Xmm6 + 0 * 16]
        movups  xmm7, [rcx + OFFSETOF__NativeContext__Xmm6 + 1 * 16]
        movups  xmm8, [rcx + OFFSETOF__NativeContext__Xmm6 + 2 * 16]
        movups  xmm9, [rcx + OFFSETOF__NativeContext__Xmm6 + 3 * 16]
        movups  xmm10, [rcx + OFFSETOF__NativeContext__Xmm6 + 4 * 16]
        movups  xmm11, [rcx + OFFSETOF__NativeContext__Xmm6 + 5 * 16]
        movups  xmm12, [rcx + OFFSETOF__NativeContext__Xmm6 + 6 * 16]
        movups  xmm13, [rcx + OFFSETOF__NativeContext__Xmm6 + 7 * 16]
        movups  xmm14, [rcx + OFFSETOF__NativeContext__Xmm6 + 8 * 16]
        movups  xmm15, [rcx + OFFSETOF__NativeContext__Xmm6 + 9 * 16]
        mov     rax, r8
        mov     rdx, [rcx + OFFSETOF__NativeContext__Rip]
        mov     rsp, [rcx + OFFSETOF__NativeContext__Rsp]
        jmp     rdx
RhpLlvmRestoreNonvolatileContext endp

_TEXT ends

end
