// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
#ifndef _TARGETPTRS_H_
#define _TARGETPTRS_H_

#ifdef TARGET_AMD64
typedef uint64_t UIntTarget;
#elif defined(TARGET_X86)
typedef uint32_t UIntTarget;
#elif defined(TARGET_ARM)
typedef uint32_t UIntTarget;
#elif defined(TARGET_ARM64)
typedef uint64_t UIntTarget;
// NAOT-LLVM: the LLVM targets are defined by their pointer size, not by a concrete architecture.
#elif defined(TARGET_LLVM) && defined(TARGET_64BIT)
typedef uint64_t UIntTarget;
#elif defined(TARGET_LLVM)
typedef uint32_t UIntTarget;
#elif defined(TARGET_LOONGARCH64) || defined(TARGET_RISCV64)
typedef uint64_t UIntTarget;
#else
#error unexpected target architecture
#endif

typedef void *                          TgtPTR_Void;
typedef class Thread *                  TgtPTR_Thread;

#endif // !_TARGETPTRS_H_
