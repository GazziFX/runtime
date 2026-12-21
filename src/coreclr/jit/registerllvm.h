// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
// clang-format off

/*****************************************************************************/
/*****************************************************************************/
#ifndef REGDEF
#error  Must define REGDEF macro before including this file
#endif
#ifndef REGALIAS
#define REGALIAS(alias, realname)
#endif

// WASM doesn't actually have any registers. But to avoid having to modify the frontend
// (in particular, fixing the assumption that "this" is always enregistered), we will
// pretend we have one register (both integer and FP, for simplicity).
//
/*
REGDEF(name,                     rnum,  mask, sname) */
REGDEF(R0,                          0, 0x001, "R0")
REGDEF(F0,                          1, 0x002, "F0")
REGDEF(LLVM,                        2, 0x004, "LLVM")
REGDEF(STK_CANDIDATE_UNCONDITIONAL, 3, 0x008, "SS_UNCONDITIONAL")
REGDEF(STK_CANDIDATE_TENTATIVE,     4, 0x010, "SS_TENTATIVE")
REGDEF(STK_CANDIDATE_COMMITED,      5, 0x020, "SS_COMMITED")
REGDEF(SHADOW_STACK_ARG,            6, 0x040, "SS_ARG")
REGDEF(ORIGINAL_SHADOW_STACK_ARG,   7, 0x080, "ORIGINAL_SS_ARG")
REGDEF(STK,                         8, 0x100, "SS")

/*****************************************************************************/
#undef  REGDEF
#undef  REGALIAS
/*****************************************************************************/

// clang-format on
