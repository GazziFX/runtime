// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;

using Internal.Text;
using Internal.TypeSystem;
using Internal.TypeSystem.Ecma;

using Debug = System.Diagnostics.Debug;

namespace ILCompiler.DependencyAnalysis
{
    // TODO-LLVM: a swapped copy of RVA data; remove once the JIT-EE interface or ILC provides array data in the target
    // byte order. See issue #395.
    /// <summary>
    /// The RVA data of a field that initializes an array or a span on a big-endian target. IL data of primitive
    /// arrays and spans is little-endian, so this copy has the bytes of each element reversed.
    /// </summary>
    public sealed class SwappedFieldRvaDataNode : ObjectNode, ISymbolDefinitionNode, IObjectNodeWithAlignment
    {
        private readonly EcmaField _field;
        private readonly int _elementSize;

        public SwappedFieldRvaDataNode(EcmaField field, int elementSize)
        {
            Debug.Assert(field.HasRva);
            Debug.Assert(elementSize > 1);
            _field = field;
            _elementSize = elementSize;
        }

        public EcmaField Field => _field;
        public int ElementSize => _elementSize;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.ReadOnlyDataSection;
        public override bool StaticDependenciesAreComputed => true;

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.GetMangledFieldName(_field));
            sb.Append("__Swapped"u8).Append(_elementSize.ToStringInvariant());
        }
        public int Offset => 0;
        public override bool IsShareable => true;

        // Keep this in sync with the alignment reported from GetData. Same as FieldRvaDataNode.
        public int GetAlignment(NodeFactory factory)
        {
            int fieldTypePack = (_field.FieldType as MetadataType)?.GetClassLayout().PackingSize ?? 1;
            return Math.Max(factory.Target.PointerSize, fieldTypePack);
        }

        public static byte[] SwapElements(byte[] data, int elementSize)
        {
            byte[] result = (byte[])data.Clone();
            for (int i = 0; i + elementSize <= result.Length; i += elementSize)
                Array.Reverse(result, i, elementSize);
            return result;
        }

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly = false)
        {
            byte[] data = relocsOnly ? Array.Empty<byte>() : SwapElements(_field.GetFieldRvaData(), _elementSize);
            return new ObjectData(
                data,
                Array.Empty<Relocation>(),
                GetAlignment(factory),
                new ISymbolDefinitionNode[] { this });
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        public override int ClassCode => -456127;

        public override int CompareToImpl(ISortableNode other, CompilerComparer comparer)
        {
            var otherNode = (SwappedFieldRvaDataNode)other;
            int result = comparer.Compare(_field, otherNode._field);
            return result != 0 ? result : _elementSize.CompareTo(otherNode._elementSize);
        }
    }
}
