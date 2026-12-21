// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using ILCompiler;

namespace Internal.TypeSystem.Interop
{
    public static partial class MarshalHelpers
    {
        // NAOT-LLVM: with "LlvmInt128ByValue", Int128 and UInt128 are passed as an LLVM i128, which follows the C ABI of
        // "__int128". Structs that contain them are still rejected.
        static partial void AllowInt128ByValue(TypeDesc type, ref bool allowed)
        {
            allowed = type.Context is CompilerTypeSystemContext { LlvmInt128ByValue: true } &&
                type is DefType defType && defType.GetTypeDefinition() is MetadataType definition &&
                definition.Module == type.Context.SystemModule && Int128FieldLayoutAlgorithm.IsIntegerType(defType);
        }
    }
}
