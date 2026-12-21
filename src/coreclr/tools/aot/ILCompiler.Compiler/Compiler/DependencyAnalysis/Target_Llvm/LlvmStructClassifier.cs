// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;

using ILCompiler.DependencyAnalysis.Wasm;

using Internal.TypeSystem;

namespace ILCompiler.DependencyAnalysis.Llvm
{
    /// <summary>
    /// How a target passes structs. The managed calling convention is private to this backend, while the native one
    /// (P/Invoke, UnmanagedCallersOnly) has to match the platform's C compilers. The classifiers live with the code they
    /// reuse (ILCompiler.RyuJit), see <see cref="CompilerTypeSystemContext.LlvmStructClassifier"/>.
    /// </summary>
    public interface ILlvmStructClassifier
    {
        /// <summary>
        /// The scalar type that a struct is passed and returned as in the managed ABI (and, on WebAssembly, in the native
        /// one), or null when it is passed by reference. The JIT gets it through "getPrimitiveTypeForLlvmStruct".
        /// </summary>
        TypeDesc GetScalarType(TypeDesc type);

        /// <summary>
        /// How the native C ABI passes or returns a struct. <see cref="LlvmValueType.Void"/> means by reference.
        /// </summary>
        LlvmValueType ClassifyNativeStruct(TypeDesc type, bool isReturn, bool vectorCall);
    }

    /// <summary>
    /// The WebAssembly classifier, on the upstream type rules ("WasmLowering"): a struct with one scalar field, possibly
    /// nested, is passed as that scalar (the basic C ABI).
    /// </summary>
    public sealed class WasmStructClassifier(
        Func<TypeDesc, TypeDesc> lowerToAbiType, WasmStructClassifier.TryGetMultiSegmentLayout tryGetMultiSegmentLayout,
        bool int128ByValue) : ILlvmStructClassifier
    {
        public delegate bool TryGetMultiSegmentLayout(TypeDesc type, out WasmValueType slotType, out int slotCount);

        private readonly Func<TypeDesc, TypeDesc> _lowerToAbiType = lowerToAbiType;
        private readonly TryGetMultiSegmentLayout _tryGetMultiSegmentLayout = tryGetMultiSegmentLayout;
        private readonly bool _int128ByValue = int128ByValue;

        public TypeDesc GetScalarType(TypeDesc type)
        {
            // Int128 and the wide vectors (split into several scalars upstream) lower to null.
            // TODO-LLVM: pass v128 by value when "simd128" is enabled.
            TypeDesc lowered = _lowerToAbiType(type);
            return lowered is { IsValueType: true, IsPrimitive: false } ? null : lowered;
        }

        public LlvmValueType ClassifyNativeStruct(TypeDesc type, bool isReturn, bool vectorCall)
        {
            // Clang passes "__int128" (and a struct that wraps one) as an LLVM i128, which the backend splits into two
            // i64 parameters, or returns through a hidden pointer.
            if (_int128ByValue && _tryGetMultiSegmentLayout(type, out WasmValueType slotType, out int slotCount) &&
                slotType == WasmValueType.I64 && slotCount == 2)
            {
                return LlvmValueType.I128;
            }

            return GetScalarType(type) is TypeDesc scalar ? LlvmAbi.GetTypeForTypeDesc(scalar) : LlvmValueType.Void;
        }
    }
}
