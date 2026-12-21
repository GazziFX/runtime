// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Concurrent;
using System.Text;
using Internal.IL;
using Internal.IL.Stubs;
using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler
{
    public sealed partial class LlvmIntrinsicILProvider
    {
        private readonly ConcurrentDictionary<MethodDesc, IntrinsicMarker> _markers = new();

        // The scanner sees a leaf. LLVM consumes the marker before emitting the call,
        // including when compiling the address-taken version of the original method.
        internal sealed class IntrinsicMarker : ILStubMethod
        {
            private readonly MethodDesc _method;
            public Utf8String Symbol { get; }

            public IntrinsicMarker(MethodDesc method, bool optional)
            {
                _method = method;
                var type = (MetadataType)method.OwningType;
                var name = new StringBuilder("__naot_llvm_");
                MetadataType family = type;
                while (family.ContainingType is MetadataType parent)
                    family = parent;
                if (optional)
                    name.Append("Optional_");
                if (type.ContainingType is MetadataType container)
                {
                    if (container != family)
                        name.Append(family.GetName()).Append('_');
                    name.Append(container.GetName()).Append('_');
                }
                name.Append(type.HasInstantiation ? "Vector" : type.GetName()).Append('_').Append(method.GetName());
                TypeDesc[] parameters = new TypeDesc[method.Signature.Length + (method.Name == "DivRem"u8 ? 2 : 1)];
                Array.Fill(parameters, Context.GetWellKnownType(WellKnownType.IntPtr));
                for (int i = 0; i < method.Signature.Length; i++)
                {
                    name.Append('_');
                    AppendType(name, method.Signature[i]);
                }
                Symbol = new Utf8String(name.ToString());
                Signature = new MethodSignature(MethodSignatureFlags.Static, 0,
                    Context.GetWellKnownType(WellKnownType.Void), parameters);
            }

            private static void AppendType(StringBuilder name, TypeDesc type)
            {
                if (type is PointerType pointer)
                {
                    name.Append('P');
                    AppendType(name, pointer.ParameterType);
                }
                else if (type.IsEnum)
                    name.Append(((MetadataType)type).GetName());
                else if (type.HasInstantiation)
                {
                    string vector = ((MetadataType)type).GetName();
                    if (vector.StartsWith("ValueTuple", StringComparison.Ordinal))
                        name.Append('T').Append(type.Instantiation.Length);
                    else if (vector == "Vector`1")
                        name.Append(type.Context.Target.MaximumSimdVectorLength switch
                        {
                            SimdVectorLength.Vector512Bit => "V512",
                            SimdVectorLength.Vector256Bit => "V256",
                            _ => "V128"
                        });
                    else
                        name.Append('V').Append(vector.AsSpan(6, vector.IndexOf('`') - 6));
                    AppendType(name, type.Instantiation[0]);
                }
                else
                    name.Append(type.Category);
            }

            public override TypeSystemContext Context => _method.Context;
            public override TypeDesc OwningType => Context.GetWellKnownType(WellKnownType.Object);
            public override MethodSignature Signature { get; }
            public override Utf8Span Name => Symbol.AsSpan();
            public override string DiagnosticName => Symbol.ToString();
            public override bool IsNoInlining => true;
            protected override int ClassCode => 1782436251;
            protected override int CompareToImpl(MethodDesc other, TypeSystemComparer comparer) =>
                comparer.Compare(_method, ((IntrinsicMarker)other)._method);

            public override MethodIL EmitIL() =>
                new ILStubMethodIL(this, [(byte)ILOpcode.ret], [], null);
        }

        private MethodIL EmitSveIsSupported(MethodDesc method)
        {
            var emitter = new ILEmitter();
            ILCodeStream code = emitter.NewCodeStream();
            EmitSveLength(emitter, code, method.Context);
            code.EmitLdc(1);
            code.Emit(ILOpcode.ceq);
            code.Emit(ILOpcode.ret);
            return emitter.Link(method);
        }

        // SVE length is thread-local. The ARM64 managed Vector<T> layout uses 16-byte slots.
        private void EmitSveLength(ILEmitter emitter, ILCodeStream code, TypeSystemContext context)
        {
            MetadataType type = context.SystemModule.GetKnownType("System.Runtime.Intrinsics.Arm"u8, "Sve"u8);
            var length = emitter.NewLocal(context.GetWellKnownType(WellKnownType.Int32));
            code.EmitLdLoca(length);
            code.Emit(ILOpcode.conv_u);
            code.Emit(ILOpcode.call, emitter.NewToken(_markers.GetOrAdd(type.GetKnownMethod("get_IsSupported"u8, null),
                static m => new IntrinsicMarker(m, false))));
            code.EmitLdLoc(length);
        }

        private MethodIL EmitIntrinsic(MethodDesc method, MethodDesc probe)
        {
            var emitter = new ILEmitter();
            ILCodeStream code = StartBody(emitter, probe);
            MethodSignature sig = method.Signature;
            IntrinsicMarker marker = _markers.GetOrAdd(method, static (m, optional) => new IntrinsicMarker(m, optional), probe != null);
            if (method.Context.Target.Architecture == TargetArchitecture.ARM64)
            {
                string operation = marker.DiagnosticName.Substring("__naot_llvm_".Length);
                bool sve = operation.StartsWith("Sve", StringComparison.Ordinal);
                if (sve)
                {
                    EmitSveLength(emitter, code, method.Context);
                    code.EmitLdc(1);
                    ILCodeLabel validLength = emitter.NewCodeLabel();
                    code.Emit(ILOpcode.beq, validLength);
                    EmitPlatformNotSupported(emitter, code, method.Context);
                    code.EmitLabel(validLength);
                }
                for (int i = 0; i < sig.Length; i++)
                {
                    if (!sve && sig[i].Category != TypeFlags.Byte)
                        continue;
                    (int min, int max) = sve ? SveBounds(operation, i) : AdvSimdBounds(operation, i);
                    if (i == 3 && method.Name == "DotProductBySelectedQuadruplet"u8)
                        max = ((MetadataType)sig[2]).Name == "Vector64`1"u8 ? 1 : 3;
                    if (i == 3 && operation.Contains("Rdm_", StringComparison.Ordinal))
                    {
                        int size = ((MetadataType)sig[2]).Name == "Vector64`1"u8 ? 8 : 16;
                        max = size / (sig[2].Instantiation[0].Category == TypeFlags.Int16 ? 2 : 4) - 1;
                    }
                    if (!sve && method.Name == "XorRotateRight"u8)
                        max = 63;
                    if (min == 0 && max == 255)
                        continue;
                    ILCodeLabel valid = emitter.NewCodeLabel();
                    code.EmitLdArg(i);
                    code.EmitLdc(min);
                    code.Emit(ILOpcode.sub);
                    code.EmitLdc(max - min);
                    code.Emit(ILOpcode.ble_un, valid);
                    code.EmitCallThrowHelper(emitter, method.Context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowArgumentOutOfRangeException"u8));
                    code.EmitLabel(valid);
                }
            }

            // The comparison and rounding enums have restricted immediate ranges.
            // Rounding values include the suppress-exceptions bit (8 through 11).
            bool minMax = method.Name == "MinMax"u8 || method.Name == "MinMaxScalar"u8;
            if (minMax || (sig.Length != 0 && sig[sig.Length - 1].IsEnum && method.Context.Target.Architecture != TargetArchitecture.ARM64) ||
                method.Name == "GetMantissa"u8 || method.Name == "GetMantissaScalar"u8 ||
                method.Name == "Range"u8 || method.Name == "RangeScalar"u8)
            {
                ILCodeLabel valid = emitter.NewCodeLabel();
                var control = (MetadataType)sig[sig.Length - 1];
                code.EmitLdArg(sig.Length - 1);
                if (control.Name == "FloatRoundingMode"u8)
                {
                    code.EmitLdc(8);
                    code.Emit(ILOpcode.sub);
                    code.EmitLdc(3);
                }
                else
                    code.EmitLdc(minMax || control.Name == "FloatComparisonMode"u8 ? 31 : 15);
                code.Emit(ILOpcode.ble_un, valid);
                code.EmitCallThrowHelper(emitter, method.Context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowArgumentOutOfRangeException"u8));
                code.EmitLabel(valid);
            }

            if (((MetadataType)method.OwningType).Name == "Avx2"u8 && method.GetName().StartsWith("Gather", StringComparison.Ordinal))
            {
                ILCodeLabel valid = emitter.NewCodeLabel();
                for (int scale = 1; scale <= 8; scale *= 2)
                {
                    code.EmitLdArg(sig.Length - 1);
                    code.EmitLdc(scale);
                    code.Emit(ILOpcode.beq, valid);
                }
                code.EmitCallThrowHelper(emitter, method.Context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowArgumentOutOfRangeException"u8));
                code.EmitLabel(valid);
            }

            bool divide = method.Name == "DivRem"u8;
            Internal.IL.Stubs.ILLocalVariable overflow = default;
            if (divide)
            {
                ILCodeLabel nonzero = emitter.NewCodeLabel();
                code.EmitLdArg(2);
                code.Emit(ILOpcode.brtrue, nonzero);
                code.EmitCallThrowHelper(emitter, method.Context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowDivideByZeroException"u8));
                code.EmitLabel(nonzero);
                overflow = emitter.NewLocal(method.Context.GetWellKnownType(WellKnownType.Int32));
            }

            Internal.IL.Stubs.ILLocalVariable result = default;
            if (sig.ReturnType.IsVoid)
                code.EmitLdc(0);
            else
            {
                result = emitter.NewLocal(sig.ReturnType);
                code.EmitLdLoca(result);
            }
            code.Emit(ILOpcode.conv_u);
            for (int i = 0; i < sig.Length; i++)
            {
                code.EmitLdArga(i);
                code.Emit(ILOpcode.conv_u);
            }
            if (divide)
            {
                code.EmitLdLoca(overflow);
                code.Emit(ILOpcode.conv_u);
            }
            code.Emit(ILOpcode.call, emitter.NewToken(marker));
            if (divide)
            {
                ILCodeLabel valid = emitter.NewCodeLabel();
                code.EmitLdLoc(overflow);
                code.Emit(ILOpcode.brfalse, valid);
                code.EmitCallThrowHelper(emitter, method.Context.GetHelperEntryPoint("ThrowHelpers"u8, "ThrowOverflowException"u8));
                code.EmitLabel(valid);
            }
            if (!sig.ReturnType.IsVoid)
                code.EmitLdLoc(result);
            code.Emit(ILOpcode.ret);
            return emitter.Link(method);
        }
    }
}
