// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Collections.Concurrent;

using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler
{
    // The LLVM Jit asks for the names of symbols while methods are compiled on many threads, and the base mangler serves
    // every lookup under one lock. The base mangler never changes a name once it has handed it out, so the names can be
    // remembered here and looked up without the lock.
    public sealed class LLVMNameMangler : NativeAotNameMangler
    {
        private readonly ConcurrentDictionary<TypeDesc, Utf8String> _typeNames = new();
        private readonly ConcurrentDictionary<MethodDesc, Utf8String> _methodNames = new();
        private readonly ConcurrentDictionary<FieldDesc, Utf8String> _fieldNames = new();
        private readonly ConcurrentDictionary<string, Utf8String> _stringNames = new();

        public LLVMNameMangler(NodeMangler nodeMangler) : base(nodeMangler)
        {
        }

        public override Utf8String GetMangledTypeName(TypeDesc type) =>
            _typeNames.TryGetValue(type, out Utf8String name) ? name : _typeNames.GetOrAdd(type, base.GetMangledTypeName(type));

        public override Utf8String GetMangledMethodName(MethodDesc method) =>
            method is LlvmIntrinsicILProvider.IntrinsicMarker marker ? marker.Symbol :
            _methodNames.TryGetValue(method, out Utf8String name) ? name : _methodNames.GetOrAdd(method, MangleMethod);

        private Utf8String MangleMethod(MethodDesc method)
        {
            Utf8String name = base.GetMangledMethodName(method);
            if (method.Context.Target.Architecture == TargetArchitecture.ARM64 &&
                method.OwningType is MetadataType type && type.Name == "Sve"u8 && type.IsIntrinsic &&
                type.Namespace == "System.Runtime.Intrinsics.Arm"u8)
            {
                string operation = method.GetName();
                if (operation.Contains("Ffr") || operation.Contains("FirstFaulting") || operation.Contains("NonFaulting"))
                    return new Utf8String("__naot_ffr_" + name.ToString());
            }
            return name;
        }

        public override Utf8String GetMangledFieldName(FieldDesc field) =>
            _fieldNames.TryGetValue(field, out Utf8String name) ? name : _fieldNames.GetOrAdd(field, base.GetMangledFieldName(field));

        public override Utf8String GetMangledStringName(string literal) =>
            _stringNames.TryGetValue(literal, out Utf8String name) ? name : _stringNames.GetOrAdd(literal, base.GetMangledStringName(literal));
    }
}
