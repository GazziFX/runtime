// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Immutable;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Text;
using Internal.IL.Stubs;
using Internal.Text;
using Internal.TypeSystem.Ecma;

namespace Internal.TypeSystem
{
    public sealed partial class MethodSignature
    {
        // Keep the fixed argument count in flags so it participates in signature identity,
        // including the interning of calli marshalling stubs. Zero denotes a fixed signature.
        // The ECMA calling convention and instance bits occupy the low byte.
        private const MethodSignatureFlags LlvmVarArgMask = (MethodSignatureFlags)0x01FFFF00;
        private const MethodSignatureFlags LlvmVectorCall = (MethodSignatureFlags)0x02000000;

        public int LlvmFixedArgumentCount => ((int)(Flags & LlvmVarArgMask) >> 8) - 1;

        public MethodSignatureFlags GetLlvmCallFlags(MethodDesc method = null) =>
            (Flags & LlvmVarArgMask) | (IsLlvmVectorCall(method) ? LlvmVectorCall : 0);

        // The vectorcall marker can live in the consumer's assembly. Preserve the
        // convention through calli normalization without requiring a CoreLib marker.
        public bool IsLlvmVectorCall(MethodDesc method = null)
        {
            if (Context.Target is not { IsLlvmCodegen: true, IsWindows: true, Architecture: TargetArchitecture.X86 or TargetArchitecture.X64 })
                return false;
            if ((Flags & LlvmVectorCall) != 0)
                return true;

            static bool IsMarker(object type) => type is MetadataType marker &&
                marker.Namespace == "System.Runtime.CompilerServices"u8 && marker.Name == "CallConvVectorcall"u8;

            if (HasEmbeddedSignatureData)
            {
                foreach (EmbeddedSignatureData data in GetEmbeddedSignatureData())
                    if (data.kind == EmbeddedSignatureDataKind.OptionalCustomModifier &&
                        data.index == IndexOfCustomModifiersOnReturnType && IsMarker(data.type))
                        return true;
            }

            if (method is PInvokeTargetNativeMethod target)
                method = target.Target;
            if (method is EcmaMethod ecma)
            {
                string attribute = method.IsPInvoke ? "UnmanagedCallConvAttribute" : "UnmanagedCallersOnlyAttribute";
                if (ecma.GetDecodedCustomAttribute("System.Runtime.InteropServices", attribute) is { } callConv)
                {
                    foreach (var argument in callConv.NamedArguments)
                        if (argument.Name == "CallConvs" && argument.Value is ImmutableArray<CustomAttributeTypedArgument<TypeDesc>> types)
                            foreach (var type in types)
                                if (IsMarker(type.Value))
                                    return true;
                }
            }

            return false;
        }
    }
}

namespace Internal.TypeSystem.Ecma
{
    public partial class EcmaModule
    {
        partial void ResolveLlvmVarArgs(BlobReader reader, object parent, MemberReferenceHandle handle, ref object result)
        {
            if (!Context.Target.IsLlvmCodegen || Context.Target.IsWasm)
                return;

            SignatureHeader header = reader.ReadSignatureHeader();
            if (header.IsGeneric || header.IsInstance)
                return;

            bool cdecl = header.CallingConvention == SignatureCallingConvention.CDecl;
            if (parent == null)
            {
                // Native calli can use IMAGE_CEE_CS_CALLCONV_NATIVEVARARG or a
                // cdecl signature with an explicit sentinel. Avoid parsing ordinary
                // cdecl signatures twice, even if they contain custom modifiers.
                if ((header.RawValue & 0x0F) != 0x0B && !(cdecl && MayContainSentinel(reader)))
                    return;
            }
            else if (header.CallingConvention != SignatureCallingConvention.VarArgs)
            {
                return;
            }

            var parser = new EcmaSignatureParser(this, reader, NotFoundBehavior.Throw);
            MethodSignature signature = parser.ParseLlvmVarArgs(parent == null);
            int fixedCount = signature.LlvmFixedArgumentCount;
            if (parent == null)
            {
                if (!cdecl || fixedCount != signature.Length)
                    result = signature;
                return;
            }

            ReadOnlySpan<byte> name = _metadataReader.GetStringBytes(_metadataReader.GetMemberReference(handle).Name);
            MethodDesc declaration = parent as MethodDesc;
            if (parent is TypeDesc type)
            {
                TypeDesc[] fixedTypes = new TypeDesc[fixedCount];
                for (int i = 0; i < fixedCount; i++)
                    fixedTypes[i] = signature[i];
                var flags = MethodSignatureFlags.Static | MethodSignatureFlags.CallingConventionVarargs;
                declaration = type.GetMethod(name, new MethodSignature(flags, 0, signature.ReturnType, fixedTypes));
            }

            if (declaration == null || !declaration.IsPInvoke || !declaration.Signature.IsStatic ||
                (declaration.Signature.Flags & MethodSignatureFlags.UnmanagedCallingConventionMask) != MethodSignatureFlags.CallingConventionVarargs ||
                declaration.GetPInvokeMethodMetadata().Flags.UnmanagedCallingConvention != MethodSignatureFlags.UnmanagedCallingConventionCdecl ||
                !name.SequenceEqual(declaration.Name.AsSpan()))
                return;

            if (fixedCount != declaration.Signature.Length || signature.ReturnType != declaration.Signature.ReturnType)
                ThrowHelper.ThrowInvalidProgramException();
            for (int i = 0; i < fixedCount; i++)
                if (signature[i] != declaration.Signature[i])
                    ThrowHelper.ThrowInvalidProgramException();

            result = new LlvmVarArgMethod(declaration, signature, this, handle);

            static bool MayContainSentinel(BlobReader reader)
            {
                while (reader.RemainingBytes != 0)
                    if (reader.ReadByte() == (byte)SignatureTypeCode.Sentinel)
                        return true;
                return false;
            }
        }
    }

    public partial struct EcmaSignatureParser
    {
        internal MethodSignature ParseLlvmVarArgs(bool indirect)
        {
            int count = _reader.ReadCompressedInteger();
            if ((uint)count > ushort.MaxValue || count > _reader.RemainingBytes)
                ThrowHelper.ThrowBadImageFormatException();

            TypeDesc returnType = ParseType();
            int fixedCount = count;
            var parameters = new TypeDesc[count];
            for (int i = 0; i < count; i++)
            {
                BlobReader lookahead = _reader;
                if (lookahead.ReadByte() == (byte)SignatureTypeCode.Sentinel)
                {
                    if (fixedCount != count)
                        ThrowHelper.ThrowBadImageFormatException();
                    fixedCount = i;
                    _reader = lookahead;
                }
                parameters[i] = ParseType();
            }
            if (_reader.RemainingBytes != 0)
                ThrowHelper.ThrowBadImageFormatException();

            MethodSignatureFlags flags = MethodSignatureFlags.Static | (MethodSignatureFlags)((fixedCount + 1) << 8);
            if (indirect)
                flags |= MethodSignatureFlags.UnmanagedCallingConventionCdecl;
            return new MethodSignature(flags, 0, returnType, parameters);
        }
    }

    // Managed callers and the marshaller see a fixed signature with all actual arguments.
    // Only the final unmanaged call has a variadic LLVM function type.
    internal sealed class LlvmVarArgMethod(MethodDesc parent, MethodSignature signature, EcmaModule caller, MemberReferenceHandle handle)
        : MethodDesc, IPrefixMangledMethod
    {
        private readonly int _token = MetadataTokens.GetToken(handle);
        private readonly EcmaModule _caller = caller;
        public override TypeSystemContext Context => parent.Context;
        public override TypeDesc OwningType => parent.OwningType;
        public override MethodSignature Signature => signature;
        public override Utf8Span Name => parent.Name;
        public override string DiagnosticName => parent.DiagnosticName;
        public override bool IsPInvoke => true;
        public override bool HasCustomAttribute(string ns, string name) => parent.HasCustomAttribute(ns, name);
        public override PInvokeMetadata GetPInvokeMethodMetadata() => parent.GetPInvokeMethodMetadata();
        public override ParameterMetadata[] GetParameterMetadata() => parent.GetParameterMetadata();
        MethodDesc IPrefixMangledMethod.BaseMethod => parent;
        ReadOnlySpan<byte> IPrefixMangledMethod.Prefix => Encoding.UTF8.GetBytes($"vararg_{_caller.Assembly.GetName().Name}_{_token:X8}");
        protected internal override int ClassCode => 641224307;

        protected internal override int CompareToImpl(MethodDesc other, TypeSystemComparer comparer)
        {
            var site = (LlvmVarArgMethod)other;
            int order = comparer.Compare(_caller, site._caller);
            return order != 0 ? order : _token.CompareTo(site._token);
        }
    }
}
