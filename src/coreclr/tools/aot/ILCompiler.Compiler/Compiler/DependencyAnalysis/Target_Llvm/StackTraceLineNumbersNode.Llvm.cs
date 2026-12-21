// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Collections.Generic;

using ILCompiler.DependencyAnalysis.Llvm;

using Internal.TypeSystem;

namespace ILCompiler.DependencyAnalysis
{
    public sealed partial class StackTraceLineNumbersNode
    {
        private static bool TryGetWasmNativeSequencePoints(
            NodeFactory factory, MethodDesc method, out ISymbolNode methodSymbol, out IEnumerable<NativeSequencePoint> sequencePoints)
        {
            // With precise virtual unwinding, the stack trace IP of a method is the address of its unwind info, and the
            // "native offset" is the index of the call site recorded by the frame (see "LlvmStackTraceCallSites").
            if (factory.TypeSystemContext.LlvmMethodLevelVirtualUnwindModel == LlvmMethodLevelVirtualUnwindModel.Precise &&
                factory.MethodEntrypoint(method) is ILlvmMethodCodeNode { PreciseVirtualUnwindInfo: { CallSites: { } callSites } unwindInfo })
            {
                methodSymbol = unwindInfo;
                sequencePoints = callSites.GetNativeSequencePoints();
                return true;
            }

            methodSymbol = null;
            sequencePoints = null;
            return false;
        }
    }
}
