// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace ILCompiler.DependencyAnalysis
{
    public partial class EETypeNode
    {
        /// <summary>
        /// On an embedded target whose type data is writable ("InlineTypeCache"), the writable data slot holds the
        /// RuntimeType cache itself instead of a pointer to a separate writable cell.
        /// </summary>
        private bool TryOutputInlineTypeCache(NodeFactory factory, ref ObjectDataBuilder objData, bool relocsOnly)
        {
            if (!factory.TypeSystemContext.InlineTypeCache)
                return false;

            if (!relocsOnly && _writableDataNode != null && GetFrozenRuntimeTypeNode(factory) is { Marked: true } cached)
                objData.EmitPointerReloc(cached);
            else
                objData.EmitZeroPointer();
            return true;
        }
    }
}
