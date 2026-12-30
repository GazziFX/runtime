# Licensed to the .NET Foundation under one or more agreements.
# The .NET Foundation licenses this file to you under the MIT license.

# Windows x64, standard object headers. RCX = MethodTable*,
# RDX = signed native length for array/string forms. Preserve both on miss.
.macro allocate kind, miss
    movl 4(%rcx), %r10d
.if \kind == 2
    # Unsigned comparison rejects negative and > INT32_MAX lengths.
    cmpq $0x7fffffff, %rdx
    ja \miss
    movzwl (%rcx), %r11d
    imulq %rdx, %r11
    leaq 7(%r10,%r11), %r10
    andq $-8, %r10
.endif
    movl _tls_index(%rip), %r8d
    movq %gs:0x58, %r9
    movq (%r9,%r8,8), %r9
    leaq tls_CurrentThread@SECREL32(%r9), %r9
    movq 8(%r9), %rax
    movq 16(%r9), %r11
    subq %rax, %r11
    cmpq %r10, %r11
    jb \miss
    addq %rax, %r10
    movq %r10, 8(%r9)
    movq %rcx, (%rax)
.if \kind == 2
    movl %edx, 8(%rax)
.endif
    retq
.endm
# Windows x64, at most four arguments. The helper uses ordinary C ABI.
# The return slot seen by its body is 14 words below the managed PC.
# [ret-9] is a self pointer, [ret-8..ret-1] are mutable restore slots.
.text
.macro entry name, poll=0, fast=0
.p2align 4
.globl \name
.def \name; .scl 2; .type 32; .endef
.seh_proc \name
\name:
.if \fast
    # A separate leaf range has no saves. Only the miss target owns
    # the full Win64 prologue and publishes a mutable register block.
    .seh_endprologue
    allocate \fast, .Lmiss_\name
    .seh_endproc
    .seh_proc .Lmiss_\name
.Lmiss_\name:
.endif
.if \poll
    # Match ThreadStore::IsTrapThreadsRequested on Win64. A normal
    # loop iteration never enters the slow prologue.
    testb $1, RhpTrapThreads(%rip)
    jz 1f
.endif
.irp r,rbx,rbp,rsi,rdi,r12,r13,r14,r15
    pushq %\r
    .seh_pushreg %\r
.endr
    subq $40, %rsp
    .seh_stackalloc 40
    .seh_endprologue
    leaq 104(%rsp), %r11
    movq %r11, 32(%rsp)
    callq LgcrBody_\name
    addq $40, %rsp
.irp r,r15,r14,r13,r12,rdi,rsi,rbp,rbx
    popq %\r
.endr
1:
    retq
.seh_endproc
.endm

entry RhpGcPoll,1
entry RhpGcPollFrame,1
entry RhpGcStressOnce
entry RhpGcStressFrame
entry RhpNewFast,0,1
entry RhpNewFinalizable
entry RhpNewArrayFast,0,2
entry RhpNewPtrArrayFast,0,2
entry RhNewString,0,2
