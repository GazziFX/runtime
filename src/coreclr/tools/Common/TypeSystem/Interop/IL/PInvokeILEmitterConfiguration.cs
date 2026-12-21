// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Internal.TypeSystem;

namespace Internal.IL
{
    public abstract class PInvokeILEmitterConfiguration
    {
        /// <summary>
        /// Returns linkage metadata for a direct call, or null for a runtime-resolved call.
        /// </summary>
        public abstract LinkageMetadata GetLinkageMetadata(MethodDesc method);

        // NAOT-LLVM: native imports use the same symbol resolution as the object writer.
        public virtual bool GenerateDirectCall(MethodDesc method, out string externName)
        {
            LinkageMetadata linkage = GetLinkageMetadata(method);
            externName = linkage?.Symbol.ToString();
            return linkage != null;
        }

        public virtual bool GenerateWasmImportCall(MethodDesc method, out string externName, out string moduleName)
            => throw new System.NotImplementedException();
    }
}
