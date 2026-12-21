// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;

using Internal.IL;
using Internal.IL.Stubs;
using Internal.TypeSystem;
using Internal.TypeSystem.Ecma;

namespace ILCompiler
{
    // NAOT-LLVM: "--resourcekeys:<assembly>[,<type>[,<keys>]]" makes the classes generated from .resx files in an
    // assembly return resource keys instead of messages, like UseSystemResourceKeys does for the framework's SR
    // classes. That keeps ResourceManager, the resource readers and the resources out of the app. A generated
    // class has a static "string GetResourceString(string key[, string defaultValue])" and a static
    // "ResourceManager ResourceManager { get; }". The assembly name may contain "*" wildcards. The type limits an
    // entry to one class (its full name). The keys, separated by ";" and with "*" suffix wildcards, limit it to
    // those keys: the other keys still get their messages. The build integration decides which entries to pass.
    public partial class SubstitutionProvider
    {
        private readonly List<ResourceKeyRule> _resourceKeyRules = new List<ResourceKeyRule>();

        public void AddResourceKeyRules(IEnumerable<string> values)
        {
            foreach (string value in values)
                _resourceKeyRules.Add(ResourceKeyRule.Parse(value));
        }

        private BodySubstitution GetResourceKeySubstitution(EcmaMethod method)
        {
            if (_resourceKeyRules.Count == 0 || method.Name != "GetResourceString"u8 || !IsResourceStringLookup(method))
                return null;

            var owningType = (EcmaType)method.OwningType;
            string assemblyName = owningType.Module.Assembly.GetName().Name;
            string typeName = GetFullName(owningType);

            List<string> keys = null;
            foreach (ResourceKeyRule rule in _resourceKeyRules)
            {
                if (!ResourceKeyRule.Matches(rule.Assembly, assemblyName) || (rule.Type != null && rule.Type != typeName))
                    continue;

                // An entry without keys covers every key of the class.
                if (rule.Keys == null)
                    return BodySubstitution.Create(new ResourceKeyBody(null));

                (keys ??= new List<string>()).AddRange(rule.Keys);
            }

            return keys != null ? BodySubstitution.Create(new ResourceKeyBody(keys.ToArray())) : null;
        }

        private static bool IsResourceStringLookup(EcmaMethod method)
        {
            MethodSignature signature = method.Signature;
            if (!signature.IsStatic || signature.Length is < 1 or > 2 || !signature.ReturnType.IsString)
                return false;

            for (int i = 0; i < signature.Length; i++)
            {
                if (!signature[i].IsString)
                    return false;
            }

            MethodDesc resourceManagerGetter = ((EcmaType)method.OwningType).GetMethod("get_ResourceManager"u8, null);
            return resourceManagerGetter != null
                && resourceManagerGetter.Signature is { IsStatic: true, Length: 0 } getterSignature
                && getterSignature.ReturnType is MetadataType resourceManagerType
                && resourceManagerType.Name == "ResourceManager"u8
                && resourceManagerType.Namespace == "System.Resources"u8;
        }

        private static string GetFullName(MetadataType type)
        {
            if (type.ContainingType is MetadataType containingType)
                return GetFullName(containingType) + "+" + type.GetName();

            string ns = type.GetNamespace();
            return ns.Length > 0 ? ns + "." + type.GetName() : type.GetName();
        }

        private sealed class ResourceKeyRule
        {
            public string Assembly;
            public string Type;
            public string[] Keys;

            public static ResourceKeyRule Parse(string value)
            {
                string[] parts = value.Split(',');
                string Part(int i) => i < parts.Length && parts[i].Trim().Length > 0 ? parts[i].Trim() : null;
                return new ResourceKeyRule
                {
                    Assembly = Part(0) ?? throw new ArgumentException($"--resourcekeys: no assembly in '{value}'"),
                    Type = Part(1),
                    Keys = Part(2)?.Split(';', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries),
                };
            }

            // "*" matches any run of characters.
            public static bool Matches(string pattern, string value)
            {
                int star = pattern.IndexOf('*');
                if (star < 0)
                    return pattern == value;

                if (!value.StartsWith(pattern.AsSpan(0, star), StringComparison.Ordinal))
                    return false;

                string rest = pattern.Substring(star + 1);
                for (int i = star; i <= value.Length; i++)
                {
                    if (Matches(rest, value.Substring(i)))
                        return true;
                }
                return false;
            }
        }
    }

    // The body of a resource string lookup that returns its key: for every key, or only for the given ones (exact,
    // or a prefix when they end with "*"), in front of the original body.
    internal sealed class ResourceKeyBody
    {
        private readonly string[] _keys;

        public ResourceKeyBody(string[] keys) => _keys = keys;

        public MethodIL EmitIL(MethodDesc method)
        {
            if (_keys == null)
            {
                ILEmitter emit = new ILEmitter();
                ILCodeStream codestream = emit.NewCodeStream();
                codestream.EmitLdArg(0);
                codestream.Emit(ILOpcode.ret);
                return emit.Link(method);
            }

            return new KeyCheckMethodIL(EcmaMethodIL.Create((EcmaMethod)method), _keys);
        }

        // The original IL with a key check in front. The check only adds tokens of its own, which the original
        // tokens can't collide with (user string and member reference rows near 2^24).
        private sealed class KeyCheckMethodIL : MethodIL
        {
            private const int TokenBase = 0xFFF000;

            private readonly MethodIL _original;
            private readonly byte[] _il;
            private readonly List<object> _objects = new List<object>();
            private readonly int _prefixLength;

            public KeyCheckMethodIL(MethodIL original, string[] keys)
            {
                _original = original;
                TypeSystemContext context = original.OwningMethod.Context;
                MetadataType stringType = (MetadataType)context.GetWellKnownType(WellKnownType.String);
                TypeDesc intType = context.GetWellKnownType(WellKnownType.Int32);
                MethodDesc equals = stringType.GetMethod("op_Equality"u8, null);
                MethodDesc compareOrdinal = stringType.GetMethod("CompareOrdinal"u8,
                    new MethodSignature(MethodSignatureFlags.Static, 0, intType, [stringType, intType, stringType, intType, intType]));

                var il = new List<byte>();
                var branchesToKey = new List<int>();
                foreach (string key in keys)
                {
                    bool isPrefix = key.EndsWith('*');
                    string text = isPrefix ? key.Substring(0, key.Length - 1) : key;
                    il.Add(0x02); // ldarg.0
                    if (isPrefix)
                    {
                        // string.CompareOrdinal(key, 0, prefix, 0, prefix.Length) == 0
                        il.Add(0x16); // ldc.i4.0
                        EmitToken(il, 0x72, 0x70000000, text); // ldstr
                        il.Add(0x16); // ldc.i4.0
                        il.Add(0x20); EmitInt(il, text.Length); // ldc.i4
                        EmitToken(il, 0x28, 0x0A000000, compareOrdinal); // call
                        il.Add(0x39); // brfalse
                    }
                    else
                    {
                        EmitToken(il, 0x72, 0x70000000, text); // ldstr
                        EmitToken(il, 0x28, 0x0A000000, equals); // call
                        il.Add(0x3A); // brtrue
                    }
                    branchesToKey.Add(il.Count);
                    EmitInt(il, 0);
                }
                il.Add(0x38); // br to the original body
                int branchToOriginal = il.Count;
                EmitInt(il, 0);
                int returnKey = il.Count;
                il.Add(0x02); // ldarg.0
                il.Add(0x2A); // ret
                _prefixLength = il.Count;

                foreach (int at in branchesToKey)
                    Patch(il, at, returnKey - (at + 4));
                Patch(il, branchToOriginal, _prefixLength - (branchToOriginal + 4));

                il.AddRange(original.GetILBytes());
                _il = il.ToArray();
            }

            private void EmitToken(List<byte> il, byte opcode, int tokenType, object value)
            {
                il.Add(opcode);
                EmitInt(il, tokenType | (TokenBase + _objects.Count));
                _objects.Add(value);
            }

            private static void EmitInt(List<byte> il, int value)
            {
                for (int i = 0; i < 4; i++)
                    il.Add((byte)(value >> (8 * i)));
            }

            private static void Patch(List<byte> il, int at, int value)
            {
                for (int i = 0; i < 4; i++)
                    il[at + i] = (byte)(value >> (8 * i));
            }

            public override MethodDesc OwningMethod => _original.OwningMethod;
            public override int MaxStack => Math.Max(_original.MaxStack, 5);
            public override bool IsInitLocals => _original.IsInitLocals;
            public override byte[] GetILBytes() => _il;
            public override LocalVariableDefinition[] GetLocals() => _original.GetLocals();

            public override ILExceptionRegion[] GetExceptionRegions()
            {
                ILExceptionRegion[] regions = _original.GetExceptionRegions();
                var shifted = new ILExceptionRegion[regions.Length];
                for (int i = 0; i < regions.Length; i++)
                {
                    ILExceptionRegion r = regions[i];
                    shifted[i] = new ILExceptionRegion(r.Kind, r.TryOffset + _prefixLength, r.TryLength, r.HandlerOffset + _prefixLength, r.HandlerLength,
                        r.ClassToken, r.Kind == ILExceptionRegionKind.Filter ? r.FilterOffset + _prefixLength : r.FilterOffset);
                }
                return shifted;
            }

            public override object GetObject(int token, NotFoundBehavior notFoundBehavior = NotFoundBehavior.Throw)
            {
                int index = (token & 0xFFFFFF) - TokenBase;
                if (index >= 0 && index < _objects.Count)
                    return _objects[index];
                return _original.GetObject(token, notFoundBehavior);
            }
        }
    }
}
