// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// LLVM lowers "llvm.roundeven" (used for Math.Round) to the C23 "roundeven" functions on targets
// without a rounding instruction (e. g. baseline x64). Some CRTs do not provide them.
#include <math.h>

// The Windows x86 runtime defaults to __stdcall (/Gz), but LLVM calls libm functions with the C convention.
#if defined(_MSC_VER) && defined(_M_IX86)
#define LIBM_CALL_CONV __cdecl
#else
#define LIBM_CALL_CONV
#endif

#ifdef NEED_ROUNDEVEN
extern "C" double LIBM_CALL_CONV roundeven(double x)
{
    // round rounds ties away from zero. Keep the truncated value when it is
    // even, independently of the caller's floating point rounding mode.
    double integral;
    return fabs(modf(x, &integral)) == 0.5 && fmod(integral, 2.0) == 0.0 ? integral : round(x);
}
#endif

#ifdef NEED_ROUNDEVENF
extern "C" float LIBM_CALL_CONV roundevenf(float x)
{
    float integral;
    return fabsf(modff(x, &integral)) == 0.5f && fmodf(integral, 2.0f) == 0.0f ? integral : roundf(x);
}
#endif
