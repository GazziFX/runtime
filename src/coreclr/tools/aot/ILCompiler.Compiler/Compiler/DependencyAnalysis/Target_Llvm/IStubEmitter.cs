// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace ILCompiler.DependencyAnalysis.Llvm
{
    //
    // The operations the compiler-generated stubs (see "AssemblyStubNode") are written with. A stub is
    // expressed once, as a sequence of calls to a (stack machine style) emitter, which then produces
    // either WASM bytecode ("LlvmWasmEmitter") or LLVM IR ("LlvmIrEmitter").
    //
    // "Natural" values are the ones of pointer size. They are integers in WASM, and 'ptr's in LLVM IR.
    // Local 0 is the shadow stack, followed by the other parameters, followed by the declared locals.
    //
    public interface IStubEmitter
    {
        // Only reports a dependency on the symbol.
        void EmitPointerReloc(ISymbolNode target);

        void DefineNaturalLocals(uint count);

        void EmitLocalGet(uint index);
        void EmitLocalTee(uint index);

        void EmitLoadNatural(uint offset = 0);
        void EmitLoadInt32(uint offset = 0);

        void EmitNaturalConst(ISymbolNode target, int delta = 0);
        void EmitNaturalConst(int value);
        void EmitNaturalAddConst(int addend);
        void EmitNaturalEQZ();

        void EmitIf();
        void EmitEnd();
        void EmitReturn();
        void EmitUnreachable();
        void EmitDrop();

        void EmitCall(ISymbolNode target);
        // The helper always returns void. Emulated EH still needs a correctly typed default result.
        void EmitReturnAfterAlwaysThrowCall(ISymbolNode caller, bool isEnd);
    }

    // Code nodes that the LLVM IR object writer emits as functions, with the type of their (first) symbol.
    public interface ILlvmIrFunctionNode
    {
        void EmitLlvmIr(NodeFactory factory, ref LlvmIrEmitter encoder);
    }

    public static class StubEmitterHelpers
    {
        public static void EmitCctorCheck<TEmitter>(
            ref TEmitter encoder, NodeFactory factory, uint nonGcStaticBaseLocal, uint cctorContextLocal) where TEmitter : IStubEmitter
        {
            encoder.EmitLocalTee(nonGcStaticBaseLocal);
            encoder.EmitNaturalAddConst(-NonGCStaticsNode.GetClassConstructorContextSize(factory.Target));
            encoder.EmitLocalTee(cctorContextLocal);
            encoder.EmitLoadNatural();
            encoder.EmitIf();
            {
                encoder.EmitLocalGet(0); // Shadow stack.
                encoder.EmitLocalGet(cctorContextLocal);
                encoder.EmitLocalGet(nonGcStaticBaseLocal);
                encoder.EmitCall(factory.HelperEntrypoint(HelperEntrypoint.EnsureClassConstructorRunAndReturnNonGCStaticBase));
                encoder.EmitDrop();
            }
            encoder.EmitEnd();
        }
    }
}
