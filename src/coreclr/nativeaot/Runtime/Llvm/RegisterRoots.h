// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

// RegisterRoots.s saves eight GPRs, five words for home space and the
// activation check, and one return PC. Evaluate in the FCALL itself.
#ifdef LLVM_REGISTER_ROOTS
#define LLVM_ENTRY_RETURN_SLOT() (static_cast<uintptr_t*>(_AddressOfReturnAddress()) + 14)
#else
#define LLVM_ENTRY_RETURN_SLOT() static_cast<uintptr_t*>(_AddressOfReturnAddress())
#endif
