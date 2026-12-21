// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Collections.Generic;
using System.Linq;
using Internal.IL;
using Internal.IL.Stubs;
using Internal.JitInterface;
using Internal.TypeSystem;

namespace ILCompiler
{
    public sealed partial class LlvmIntrinsicILProvider(ILProvider nestedProvider, InstructionSetSupport instructionSets) : ILProvider
    {
        private readonly Dictionary<string, InstructionSet> _instructionSetMap =
            InstructionSetFlags.ArchitectureToValidInstructionSets(instructionSets.Architecture)
                .Where(info => info.ManagedName != "")
                .ToDictionary(info => info.ManagedName, info => info.InstructionSet);

        public override MethodIL GetMethodIL(MethodDesc method)
        {
            if (method.Context is CompilerTypeSystemContext { InlineTypeCache: true } context &&
                method.Name == "get_WritableData"u8 && method.OwningType is MetadataType table &&
                table.Module == context.SystemModule && table.Namespace == "Internal.Runtime"u8 && table.Name == "MethodTable"u8)
            {
                // Return the address of the cache slot, without following an external cell.
                var emitter = new ILEmitter();
                ILCodeStream code = emitter.NewCodeStream();
                code.EmitLdArg(0);
                code.Emit(ILOpcode.conv_u);
                code.EmitLdArg(0);
                code.EmitLdc(context.WritableDataField);
                code.Emit(ILOpcode.call, emitter.NewToken(table.GetMethod("GetFieldOffset"u8, null)));
                code.Emit(ILOpcode.add);
                code.Emit(ILOpcode.ret);
                return emitter.Link(method);
            }

            if (method.OwningType is MetadataType type && type.Module == method.Context.SystemModule && method.Signature.IsStatic)
            {
                if (type.Name == "Interlocked"u8 && type.Namespace == "System.Threading"u8 &&
                    method.IsIntrinsic && !method.HasInstantiation && IsAtomic(method))
                {
                    // A self-call forces expansion even when the method is compiled out of line.
                    // Keep the object header overload as an unmanaged pointer throughout.
                    return EmitCall(method, method);
                }

                TargetArchitecture arch = method.Context.Target.Architecture;
                // A paired single holds two floats. Keep the general Vector64
                // acceleration flag false for integer and double algorithms.
                if (arch == TargetArchitecture.PowerPC && type.Name == "Vector64`1"u8 &&
                    type.Namespace == "System.Runtime.Intrinsics"u8 && type.HasInstantiation &&
                    type.Instantiation[0].Category == TypeFlags.Single &&
                    method.Context is CompilerTypeSystemContext { LlvmPairedSingles: true } && IsVectorOperator(method, type))
                    return EmitIntrinsic(method, null);

                if (method.Context.Target.MaximumSimdVectorLength > SimdVectorLength.Vector128Bit &&
                    type.Namespace == "System.Numerics"u8 && (type.Name == "Vector"u8 || type.Name == "Vector`1"u8))
                {
                    if (method.Name == "get_IsHardwareAccelerated"u8)
                        return EmitBoolean(method, true);
                    // The count is a constant. As a call it stays one in the loops over the lanes of Vector<T>, which the
                    // libraries use when Vector<T> is accelerated, and each call also costs a "vzeroupper".
                    if (type.HasInstantiation && method.Name == "get_Count"u8 && type.Instantiation[0] is { IsPrimitive: true } lane)
                    {
                        int vectorSize = instructionSets.GetVectorTSimdVector() switch { SimdVectorLength.Vector512Bit => 64, SimdVectorLength.Vector256Bit => 32, _ => 16 };
                        return EmitInt32(method, vectorSize / lane.GetElementSize().AsInt);
                    }
                    if (type.HasInstantiation && IsVectorOperator(method, type))
                        return EmitIntrinsic(method, null);
                }

                if (arch is TargetArchitecture.X86 or TargetArchitecture.X64 or TargetArchitecture.ARM64 &&
                    type.Namespace == "System.Runtime.Intrinsics"u8)
                {
                    bool accelerated;
                    if (type.Name == "Vector64"u8 || type.Name == "Vector64`1"u8)
                        accelerated = arch == TargetArchitecture.ARM64;
                    else if (type.Name == "Vector256"u8 || type.Name == "Vector256`1"u8)
                        accelerated = arch != TargetArchitecture.ARM64 && instructionSets.IsInstructionSetSupported(InstructionSet.X64_AVX2);
                    else if (type.Name == "Vector512"u8 || type.Name == "Vector512`1"u8)
                        accelerated = arch != TargetArchitecture.ARM64 && instructionSets.IsInstructionSetSupported(InstructionSet.X64_AVX512);
                    else
                        return nestedProvider.GetMethodIL(method);

                    if (method.Name == "get_IsHardwareAccelerated"u8)
                        return EmitBoolean(method, accelerated);
                    if (accelerated && type.HasInstantiation && IsVectorOperator(method, type))
                        return EmitIntrinsic(method, null);
                }

                if (type.IsIntrinsic && !method.Context.Target.IsWasm)
                {
                    // ISA subsets can be nested more than once, for example Avx10v1.V512.X64.
                    MetadataType family = type;
                    while (family.ContainingType is MetadataType parent)
                        family = parent;

                    if ((arch is TargetArchitecture.X86 or TargetArchitecture.X64 && family.Namespace == "System.Runtime.Intrinsics.X86"u8) ||
                        (arch == TargetArchitecture.ARM64 && family.Namespace == "System.Runtime.Intrinsics.Arm"u8))
                    {
                        return TryEmitHardwareIntrinsic(method, type, family) ?? EmitUnsupported(method);
                    }
                }
            }

            return nestedProvider.GetMethodIL(method);
        }

        private static bool IsVectorOperator(MethodDesc method, MetadataType type)
        {
            MethodSignature sig = method.Signature;
            if (sig.Length != 2 || sig[0] != type || sig[1] != type || sig.ReturnType != type)
                return false;

            TypeFlags lane = type.Instantiation[0].Category;
            if (lane is not (TypeFlags.Byte or TypeFlags.SByte or TypeFlags.Int16 or TypeFlags.UInt16 or
                             TypeFlags.Int32 or TypeFlags.UInt32 or TypeFlags.Int64 or TypeFlags.UInt64 or
                             TypeFlags.IntPtr or TypeFlags.UIntPtr or TypeFlags.Single or TypeFlags.Double))
                return false;

            // Integer division needs the managed overflow and divide-by-zero checks.
            return method.GetName() switch
            {
                "op_Addition" or "op_Subtraction" or "op_Multiply" or
                "op_BitwiseAnd" or "op_BitwiseOr" or "op_ExclusiveOr" => true,
                "op_Division" => lane is TypeFlags.Single or TypeFlags.Double,
                _ => false
            };
        }

        private static ILStubMethodIL EmitBoolean(MethodDesc method, bool value) =>
            new ILStubMethodIL(method, [(byte)(value ? ILOpcode.ldc_i4_1 : ILOpcode.ldc_i4_0), (byte)ILOpcode.ret], [], null);

        private static ILStubMethodIL EmitInt32(MethodDesc method, int value) =>
            new ILStubMethodIL(method, [(byte)ILOpcode.ldc_i4, (byte)value, (byte)(value >> 8), (byte)(value >> 16), (byte)(value >> 24), (byte)ILOpcode.ret], [], null);

        private static MethodIL EmitUnsupported(MethodDesc method)
        {
            // The upstream ISA bodies call themselves. Never fall back to them on unsupported targets.
            if (method.Name == "get_IsSupported"u8)
                return EmitBoolean(method, false);

            var emitter = new ILEmitter();
            EmitPlatformNotSupported(emitter, emitter.NewCodeStream(), method.Context);
            return emitter.Link(method);
        }

        private static void EmitPlatformNotSupported(ILEmitter emitter, ILCodeStream code, TypeSystemContext context)
        {
            code.EmitCallThrowHelper(emitter, context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowPlatformNotSupportedException"u8));
        }

        private MethodIL TryEmitHardwareIntrinsic(MethodDesc method, MetadataType type, MetadataType family)
        {
            string id = InstructionSetSupport.GetHardwareIntrinsicId(method.Context.Target.Architecture, type);
            if (!_instructionSetMap.TryGetValue(id, out InstructionSet isa))
                return null;

            bool required = instructionSets.IsInstructionSetSupported(isa);
            if (!required && !instructionSets.IsInstructionSetOptimisticallySupported(isa))
                return null;

            if (HardwareIntrinsicHelpers.IsIsSupportedMethod(method))
            {
                // Even a required SVE ISA does not guarantee a compatible per-thread vector length.
                if (required && method.Context.Target.Architecture == TargetArchitecture.ARM64 &&
                    family.GetName().StartsWith("Sve", System.StringComparison.Ordinal))
                    return EmitSveIsSupported(method);

                return nestedProvider.GetMethodIL(method);
            }

            MethodDesc probe = required ? null : type.GetKnownMethod("get_IsSupported"u8, null);
            if (family.Name == "Popcnt"u8 && method.Name == "PopCount"u8 ||
                family.Name == "X86Base"u8 && (method.Name == "BitScanForward"u8 || method.Name == "BitScanReverse"u8) ||
                family.Name == "Lzcnt"u8 && method.Name == "LeadingZeroCount"u8 ||
                family.Name == "ArmBase"u8 && (method.Name == "LeadingZeroCount"u8 || method.Name == "LeadingSignCount"u8))
                return EmitBitCount(method, probe);

            return EmitIntrinsic(method, probe);
        }

        private static ILCodeStream StartBody(ILEmitter emitter, MethodDesc probe)
        {
            ILCodeStream code = emitter.NewCodeStream();
            if (probe != null)
            {
                // Direct calls must throw on unsupported processors even without a caller-side check.
                ILCodeLabel supported = emitter.NewCodeLabel();
                code.Emit(ILOpcode.call, emitter.NewToken(probe));
                code.Emit(ILOpcode.brtrue, supported);
                EmitPlatformNotSupported(emitter, code, probe.Context);
                code.EmitLabel(supported);
            }
            return code;
        }

        private static MethodIL EmitBitCount(MethodDesc method, MethodDesc probe)
        {
            var emitter = new ILEmitter();
            ILCodeStream code = StartBody(emitter, probe);

            TypeSystemContext context = method.Context;
            bool wide = method.Signature[0].Category is TypeFlags.UInt64 or TypeFlags.Int64 or TypeFlags.IntPtr or TypeFlags.UIntPtr;
            bool sign = method.Name == "LeadingSignCount"u8;
            code.EmitLdArg(0);
            if (method.Signature[0].Category is TypeFlags.IntPtr or TypeFlags.UIntPtr)
                code.Emit(ILOpcode.conv_u8);
            if (sign)
            {
                // Invert negative values so the leading sign bits become zeroes.
                code.Emit(ILOpcode.dup);
                code.EmitLdc(wide ? 63 : 31);
                code.Emit(ILOpcode.shr);
                code.Emit(ILOpcode.xor);
            }

            var signature = new MethodSignature(MethodSignatureFlags.Static, 0,
                context.GetWellKnownType(WellKnownType.Int32),
                [context.GetWellKnownType(wide ? WellKnownType.UInt64 : WellKnownType.UInt32)]);
            MetadataType bits = context.SystemModule.GetKnownType("System.Numerics"u8, "BitOperations"u8);
            MethodDesc operation = bits.GetKnownMethod(method.Name == "PopCount"u8 ? "PopCount"u8 :
                method.Name == "BitScanForward"u8 ? "TrailingZeroCount"u8 : "LeadingZeroCount"u8, signature);
            code.Emit(ILOpcode.call, emitter.NewToken(operation));
            if (sign)
            {
                code.EmitLdc(1);
                code.Emit(ILOpcode.sub);
            }
            else if (method.Name == "BitScanReverse"u8)
            {
                code.EmitLdc(wide ? 63 : 31);
                code.Emit(ILOpcode.xor);
            }
            if (method.Signature.ReturnType.Category == TypeFlags.UInt64)
                code.Emit(ILOpcode.conv_u8);
            code.Emit(ILOpcode.ret);
            return emitter.Link(method);
        }

        private static bool IsAtomic(MethodDesc method)
        {
            MethodSignature sig = method.Signature;
            if (!(method.Name == "Exchange"u8 && sig.Length == 2 ||
                  method.Name == "CompareExchange"u8 && sig.Length == 3))
                return false;

            TypeDesc value = sig.ReturnType;
            return value.Category is TypeFlags.Byte or TypeFlags.UInt16 or TypeFlags.Int32 or TypeFlags.Int64 &&
                (sig[0] == value.MakeByRefType() || (value.Category == TypeFlags.Int32 && sig[0] == value.MakePointerType())) &&
                sig[1] == value && (sig.Length == 2 || sig[2] == value);
        }

        private static MethodIL EmitCall(MethodDesc method, MethodDesc target, MethodDesc probe = null)
        {
            var emitter = new ILEmitter();
            ILCodeStream code = StartBody(emitter, probe);
            for (int i = 0; i < method.Signature.Length; i++)
                code.EmitLdArg(i);
            code.Emit(ILOpcode.call, emitter.NewToken(target));
            code.Emit(ILOpcode.ret);
            return emitter.Link(method);
        }
    }
}
