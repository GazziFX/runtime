// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;

// NAOT LLVM: Upstream methods throw in all methods so this assumes they are never called.
#if !READYTORUN
using WasmEmitter = ILCompiler.DependencyAnalysis.Wasm.LlvmWasmEmitter;
#endif

namespace ILCompiler.DependencyAnalysis
{
    public partial class UnboxingStubNode
    {
        protected override void EmitCode(NodeFactory factory, ref WasmEmitter encoder, bool relocsOnly) =>
            EmitStubCode<WasmEmitter>(factory, ref encoder, relocsOnly);

        protected override void EmitCode(NodeFactory factory, ref LlvmIrEmitter encoder, bool relocsOnly) =>
            EmitStubCode<LlvmIrEmitter>(factory, ref encoder, relocsOnly);

        private void EmitStubCode<TEmitter>(NodeFactory factory, ref TEmitter encoder, bool relocsOnly) where TEmitter : IStubEmitter
        {
            IMethodNode target = GetUnderlyingMethodEntrypoint(factory);
            if (relocsOnly)
            {
                encoder.EmitPointerReloc(target);
                return;
            }

            encoder.DefineNaturalLocals(0);

            uint argCount = factory.Target.IsWasm
                ? (uint)LlvmMethodAbi.GetWasmFunctionType(target.Method).Parameters.Length
                : (uint)LlvmAbi.GetFunctionType(factory, target.Method).Parameters.Length;
            for (uint argIndex = 0; argIndex < argCount; argIndex++)
            {
                encoder.EmitLocalGet(argIndex);
                if (argIndex == 1)
                {
                    // Adjust "this" by the method table offset.
                    encoder.EmitNaturalAddConst(factory.Target.PointerSize);
                }
            }

            encoder.EmitCall(target);
            encoder.EmitEnd();
        }
    }
}
