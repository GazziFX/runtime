// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "CommonTypes.h"
#include "CommonMacros.h"

// The "return register" for the continuation of runtime async methods. A method that suspends stores
// its continuation here just before returning, and the code generated for the call takes it out (and
// nulls the slot) right after the call returns. This slot is thus not a GC root: it only holds a value
// in a window that has no safe points. The one exception is GC stress, see "RhpGcStressOnce".
extern "C" thread_local void* RhpAsyncContinuation = nullptr;
