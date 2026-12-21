// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Runtime.ExceptionServices;

namespace ILCompiler
{
    internal partial class Program
    {
        // NAOT-LLVM: A NullReferenceException or AccessViolationException inside the compiler is a bug in the compiler,
        // but the compiler wraps it (for example in CodeGenerationFailedException), prints it and exits with an error,
        // so no crash dump is written. When ILC_FAIL_FAST_ON_INTERNAL_FAULT=1, fail fast as soon as such an exception
        // is thrown, while the faulting frame is still on the stack, so that DOTNET_DbgEnableMiniDump can capture it.
        // CI sets this to diagnose intermittent compiler crashes (issue #243).
        private static void EnableFailFastOnInternalFault()
        {
            if (Environment.GetEnvironmentVariable("ILC_FAIL_FAST_ON_INTERNAL_FAULT") != "1")
                return;

            AppDomain.CurrentDomain.FirstChanceException += static (object sender, FirstChanceExceptionEventArgs e) =>
            {
                if (e.Exception is NullReferenceException or AccessViolationException)
                {
                    Environment.FailFast("Internal compiler fault, failing fast for a crash dump (ILC_FAIL_FAST_ON_INTERNAL_FAULT=1).", e.Exception);
                }
            };
        }
    }
}
