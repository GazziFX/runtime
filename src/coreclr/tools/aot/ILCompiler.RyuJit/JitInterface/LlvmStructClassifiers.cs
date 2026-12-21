// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using ILCompiler;
using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;
using Internal.TypeSystem;

namespace Internal.JitInterface
{
    // NAOT-LLVM: the struct classifiers of the LLVM targets (see "ILlvmStructClassifier").
    public static class LlvmStructClassifiers
    {
        /// <param name="int128ByValue">
        /// Pass Int128 and UInt128 by value in the native ABI, as clang passes "__int128" (an LLVM i128).
        /// TODO-LLVM: make it the default once the whole test matrix passes with it.
        /// </param>
        public static ILlvmStructClassifier Create(TargetDetails target, bool int128ByValue = false) =>
            target.IsWasm
                ? new WasmStructClassifier(WasmLowering.LowerToAbiType, WasmLowering.TryGetMultiSegmentLayout, int128ByValue)
                : new NativeStructClassifier(int128ByValue);

        // The managed ABI keeps the scalar wrapper rule, the native one follows the platform's C ABI.
        private sealed class NativeStructClassifier(bool int128ByValue) : ILlvmStructClassifier
        {
            public TypeDesc GetScalarType(TypeDesc type) => LlvmMethodAbi.GetPrimitiveTypeForTrivialStruct(type);

            public LlvmValueType ClassifyNativeStruct(TypeDesc type, bool isReturn, bool vectorCall)
            {
                // "__int128" exists only on 64-bit targets. LLVM's i128 follows the C ABI there: an even register pair
                // on ARM64, two registers or a 16-byte aligned stack slot on SysV x64. LLVM splits an i128 into two
                // registers on Windows x64, but the C ABI passes it by reference and returns it in XMM0 (a vector).
                TargetDetails target = type.Context.Target;
                if (int128ByValue && target.PointerSize == 8 && type is DefType defType &&
                    defType.GetTypeDefinition() is MetadataType { Module: var module } && module == type.Context.SystemModule &&
                    Int128FieldLayoutAlgorithm.IsIntegerType(defType))
                {
                    if (target.IsWindows)
                        return isReturn ? LlvmValueType.Vector128 : LlvmValueType.Void;

                    return LlvmValueType.I128;
                }

                return LlvmNativeAbi.ClassifyStruct(type, isReturn, vectorCall);
            }
        }
    }
}
