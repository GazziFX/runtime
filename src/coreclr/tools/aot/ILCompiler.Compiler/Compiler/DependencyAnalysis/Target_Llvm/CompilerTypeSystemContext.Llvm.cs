// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Diagnostics;

using ILCompiler.DependencyAnalysis.Llvm;

using Internal.IL.Stubs;
using Internal.TypeSystem;

namespace ILCompiler
{
    public partial class CompilerTypeSystemContext
    {
        private LlvmMethodLevelVirtualUnwindModel? _llvmMethodLevelVirtualUnwindModel;
        private uint? _wasmGlobalBase;

        public LlvmMethodLevelVirtualUnwindModel LlvmMethodLevelVirtualUnwindModel => _llvmMethodLevelVirtualUnwindModel.Value;
        public uint WasmGlobalBase => _wasmGlobalBase.Value;

        private ILlvmStructClassifier _llvmStructClassifier;

        /// <summary>
        /// Whether Int128 and UInt128 are passed by value in the native ABI ("LlvmInt128ByValue"), as an LLVM i128.
        /// TODO-LLVM: make it the default once the whole test matrix passes with it.
        /// </summary>
        public bool LlvmInt128ByValue { get; set; }
        public bool LlvmPairedSingles { get; set; }
        public bool LlvmAlignUnwindPointers { get; set; }
        /// <summary>
        /// Whether the writable data slot of a MethodTable holds its RuntimeType cache directly
        /// ("Internal.Runtime.EmbeddedInlineTypeCache"), for embedded targets whose type data is writable.
        /// </summary>
        public bool InlineTypeCache { get; set; }
        public int WritableDataField => (int)Internal.Runtime.EETypeField.ETF_WritableData;

        /// <summary>
        /// The struct classifier of the target. It is set by the host (ILCompiler.RyuJit's "LlvmStructClassifiers"),
        /// since the classifiers reuse code of that assembly.
        /// </summary>
        public ILlvmStructClassifier LlvmStructClassifier
        {
            get => _llvmStructClassifier ?? throw new InvalidOperationException("The LLVM struct classifier is not set");
            set => _llvmStructClassifier = value;
        }

        public void InitializeLlvmCompilationOptions(
            LlvmMethodLevelVirtualUnwindModel? virtualUnwindModel,
            bool stackTracesEnabled,
            bool stackTraceLineNumbersEnabled,
            uint globalBase)
        {
            Debug.Assert(Target.IsLlvmCodegen);

            // Only the browser has a native virtual unwind API (JavaScript stack traces) for code compiled by LLVM.
            // Elsewhere (WASI and native targets), the precise model needs to be used for stack trace support.
            // The native model (Browser) only identifies the function of a frame, with the location within it given as an
            // offset into the final (linked) WASM binary, which the compiler cannot know. Line numbers in stack traces thus
            // need the precise model, where frames record their current call site (see "LlvmStackTraceCallSites").
            // Native LLVM also uses precise frames for GC slot maps when stack traces are stripped.
            virtualUnwindModel ??= !Target.IsWasm || (stackTracesEnabled && (Target.OperatingSystem != TargetOS.Browser || stackTraceLineNumbersEnabled))
                ? LlvmMethodLevelVirtualUnwindModel.Precise
                : LlvmMethodLevelVirtualUnwindModel.Native;
            _llvmMethodLevelVirtualUnwindModel = virtualUnwindModel.Value;

            // The global base is the lowest data address of a WASM module. It has no meaning for native targets.
            if (Target.IsWasm)
            {
                if (globalBase == 0)
                {
                    throw new InvalidOperationException("WASM global base cannot be 0 (null)");
                }
                _wasmGlobalBase = globalBase;
            }
        }

        /// <summary>
        /// Returns whether the method is called through runtime-allocated thunks that pass it a context, which
        /// it reads with "RhGetCurrentThunkContext". On WASM, these thunks are compiled ahead of time.
        /// </summary>
        public bool IsWasmThunkTarget(MethodDesc method)
        {
            // The reverse delegate marshalling stubs ("Marshal.GetFunctionPointerForDelegate") and the instantiating
            // stubs of shared default interface methods on IDynamicInterfaceCastable implementations.
            return method is DelegateMarshallingMethodThunk
                    { Kind: DelegateMarshallingMethodThunkKind.ReverseOpenStatic or DelegateMarshallingMethodThunkKind.ReverseClosed }
                || method is DefaultInterfaceMethodImplementationInstantiationThunk { UseContextFromRuntime: true };
        }
    }
}
