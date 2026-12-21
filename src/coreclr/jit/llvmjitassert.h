// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The LLVM headers include <cassert>, which replaces the Jit's assert with the C
// runtime's. A Checked Jit then aborts without naming the method or reporting to
// the host. Include this file after LLVM headers to restore the Jit's assert from
// host.h. It has no include guard on purpose.

#undef assert
#ifdef DEBUG
#define assert(p) (void)((p) || (assertAbort(#p, __FILE__, __LINE__), 0))
#else // !DEBUG
#define assert(p) (void)0
#endif // !DEBUG
