// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;
using Internal.TypeSystem;

namespace Internal.JitInterface
{
    public static class LlvmNativeAbi
    {
        // Void denotes an indirect argument or result. Scalar wrappers keep the WASM
        // representation in managed calls and local storage, regardless of the native ABI.
        public static LlvmValueType ClassifyStruct(TypeDesc type, bool isReturn, bool vectorCall = false)
        {
            TargetDetails target = type.Context.Target;
            int size = type.GetElementSize().AsInt;
            // Some ABIs use a whole register for an odd-sized struct. Leave
            // the managed layout unchanged and pad only the native value.
            static LlvmValueType Integer(int size, bool pad = false) => size switch
            {
                1 => LlvmValueType.I8,
                2 => LlvmValueType.I16,
                3 when pad => LlvmValueType.I32,
                4 => LlvmValueType.I32,
                5 or 6 or 7 when pad => LlvmValueType.I64,
                8 => LlvmValueType.I64,
                _ => LlvmValueType.Void
            };

            if (vectorCall && target.IsWindows && target.Architecture is TargetArchitecture.X86 or TargetArchitecture.X64)
            {
                LlvmValueType aggregate = ClassifyHomogeneous(GetVectorCallShape((DefType)type), size);
                if (aggregate != LlvmValueType.Void)
                    return aggregate;
            }

            switch (target.Architecture)
            {
                case TargetArchitecture.X86:
                    return isReturn && (target.IsWindows || target.IsApplePlatform) ? Integer(size) : LlvmValueType.Void;

                case TargetArchitecture.X64 when target.IsWindows:
                    // The Windows x64 C ABI passes even single-float structs in integer registers.
                    return Integer(size);

                case TargetArchitecture.X64:
                    SystemVStructClassificator.GetSystemVAmd64PassStructInRegisterDescriptor(type, out var descriptor);
                    if (!descriptor.passedInRegisters)
                    {
                        return LlvmValueType.Void;
                    }
                    // Each SSE eightbyte occupies a single XMM register. A pair of
                    // floats has the same register representation as a double.
                    bool firstSse = descriptor.eightByteClassifications0 == SystemVClassificationType.SystemVClassificationTypeSSE;
                    bool secondSse = descriptor.eightByteClassifications1 == SystemVClassificationType.SystemVClassificationTypeSSE;
                    return size switch
                    {
                        4 when firstSse => LlvmValueType.Float,
                        8 when firstSse => LlvmValueType.Double,
                        9 => firstSse ? LlvmValueType.DoubleI8 : LlvmValueType.I64I8,
                        10 => firstSse ? LlvmValueType.DoubleI16 : LlvmValueType.I64I16,
                        11 => firstSse ? LlvmValueType.DoubleI32 : LlvmValueType.I64I32,
                        12 when firstSse => secondSse ? LlvmValueType.DoubleFloat : LlvmValueType.DoubleI32,
                        12 => secondSse ? LlvmValueType.I64Float : LlvmValueType.I64I32,
                        >= 13 and <= 16 when firstSse => secondSse ? LlvmValueType.DoubleDouble : LlvmValueType.DoubleI64,
                        >= 13 and <= 16 => secondSse ? LlvmValueType.I64Double : LlvmValueType.I64I64,
                        _ => Integer(size, pad: true)
                    };

                case TargetArchitecture.PowerPC:
                    // PowerPC EABI passes aggregates by address and returns up to two words in r3:r4.
                    // reinterpretStructValue right-justifies odd sizes in the return registers.
                    return isReturn ? Integer(size, pad: true) : LlvmValueType.Void;

                case TargetArchitecture.Mipsel:
                    // LLVM's MIPS byval lowering splits o32 arguments between a0-a3 and the stack.
                    // Even single-field aggregate results use a hidden return buffer.
                    return LlvmValueType.Void;

                case TargetArchitecture.ARM:
                case TargetArchitecture.ARM64:
                    // Homogeneous aggregates can use up to four FP/SIMD registers,
                    // even when the total size exceeds the two general-register limit.
                    var shape = target.Abi == TargetAbi.NativeAotArmel ? 0 :
                        ((DefType)type).ValueTypeShapeCharacteristics & ValueTypeShapeCharacteristics.AggregateMask;
                    LlvmValueType homogeneous = ClassifyHomogeneous(shape, size);
                    if (homogeneous != LlvmValueType.Void)
                        return homogeneous;
                    if (target.Architecture == TargetArchitecture.ARM)
                    {
                        // LLVM's ARM byval lowering handles the AAPCS split across r0-r3
                        // and the stack. Non-HFA results larger than a word use sret.
                        return isReturn && size <= 4 ? Integer(size, pad: true) : LlvmValueType.Void;
                    }
                    // AAPCS64 rounds composite arguments up to a whole register. This
                    // matters on Darwin, where narrower stack arguments are packed.
                    if (!isReturn && size <= 8)
                        return LlvmValueType.I64;
                    return size is > 8 and <= 16 ? LlvmValueType.I64I64 : Integer(size, pad: true);

                default:
                    // TODO-LLVM: Add native classifiers for the remaining architectures.
                    return LlvmMethodAbi.GetPrimitiveTypeForTrivialStruct(type) is TypeDesc scalar
                        ? LlvmAbi.GetTypeForTypeDesc(scalar) : LlvmValueType.Void;
            }
        }

        private static LlvmValueType ClassifyHomogeneous(ValueTypeShapeCharacteristics shape, int size) =>
            (shape, size) switch
            {
                (ValueTypeShapeCharacteristics.Float32Aggregate, 4) => LlvmValueType.Float,
                (ValueTypeShapeCharacteristics.Float32Aggregate, 8) => LlvmValueType.FloatFloat,
                (ValueTypeShapeCharacteristics.Float32Aggregate, 12) => LlvmValueType.FloatFloatFloat,
                (ValueTypeShapeCharacteristics.Float32Aggregate, 16) => LlvmValueType.FloatFloatFloatFloat,
                (ValueTypeShapeCharacteristics.Float64Aggregate, 8) => LlvmValueType.Double,
                (ValueTypeShapeCharacteristics.Float64Aggregate, 16) => LlvmValueType.DoubleDouble,
                (ValueTypeShapeCharacteristics.Float64Aggregate, 24) => LlvmValueType.DoubleDoubleDouble,
                (ValueTypeShapeCharacteristics.Float64Aggregate, 32) => LlvmValueType.DoubleDoubleDoubleDouble,
                (ValueTypeShapeCharacteristics.Vector64Aggregate, 8) => LlvmValueType.Vector64,
                (ValueTypeShapeCharacteristics.Vector64Aggregate, 16) => LlvmValueType.Vector64x2,
                (ValueTypeShapeCharacteristics.Vector64Aggregate, 24) => LlvmValueType.Vector64x3,
                (ValueTypeShapeCharacteristics.Vector64Aggregate, 32) => LlvmValueType.Vector64x4,
                (ValueTypeShapeCharacteristics.Vector128Aggregate, 16) => LlvmValueType.Vector128,
                (ValueTypeShapeCharacteristics.Vector128Aggregate, 32) => LlvmValueType.Vector128x2,
                (ValueTypeShapeCharacteristics.Vector128Aggregate, 48) => LlvmValueType.Vector128x3,
                (ValueTypeShapeCharacteristics.Vector128Aggregate, 64) => LlvmValueType.Vector128x4,
                _ => LlvmValueType.Void
            };

        // The type system computes homogeneous aggregate characteristics only for
        // ARM. For Windows vectorcall, flatten nested homogeneous fields and reject
        // holes, overlaps, mixed types and non-vector integer fields.
        private static ValueTypeShapeCharacteristics GetVectorCallShape(DefType type)
        {
            if (type.Category == TypeFlags.Single)
                return ValueTypeShapeCharacteristics.Float32Aggregate;
            if (type.Category == TypeFlags.Double)
                return ValueTypeShapeCharacteristics.Float64Aggregate;
            if (type.Category != TypeFlags.ValueType || type.GetElementSize().AsInt > 64)
                return ValueTypeShapeCharacteristics.None;
            if (type.IsIntrinsic && type.Namespace == "System.Runtime.Intrinsics"u8 && type.Name == "Vector128`1"u8)
                return ValueTypeShapeCharacteristics.Vector128Aggregate;

            ValueTypeShapeCharacteristics result = ValueTypeShapeCharacteristics.None;
            int offset = 0;
            foreach (FieldDesc field in type.GetFields())
            {
                if (field.IsStatic)
                    continue;
                if (field.Offset.AsInt != offset || field.FieldType is not DefType fieldType)
                    return ValueTypeShapeCharacteristics.None;
                ValueTypeShapeCharacteristics shape = GetVectorCallShape(fieldType);
                if (shape == ValueTypeShapeCharacteristics.None || (offset != 0 && result != shape))
                    return ValueTypeShapeCharacteristics.None;
                result = shape;
                offset += fieldType.GetElementSize().AsInt;
            }
            return offset == type.GetElementSize().AsInt ? result : ValueTypeShapeCharacteristics.None;
        }
    }
}
