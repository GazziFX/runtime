// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Reflection.Runtime.Assemblies;
using System.Reflection.Runtime.Dispensers;
using System.Reflection.Runtime.General;

using Internal.Metadata.NativeFormat;
using Internal.Reflection.Core;

namespace System.Reflection.Runtime.TypeInfos.NativeFormat
{
    // NAOT-LLVM: Type.Assembly looks up the assembly by the name of the type's defining scope, since an assembly
    // can be split across metadata blobs. Building that name from metadata (the name, the version, a copy of the
    // public key) on each call allocates; System.Text.Json calls it in the constructor of each converter, about
    // fifty times at the startup of a Blazor app. The assembly of a defining scope does not change, so it is
    // looked up once per scope.
    internal sealed partial class NativeFormatRuntimeNamedTypeInfo
    {
        private static RuntimeAssembly GetAssemblyOfDefiningScope(MetadataReader reader, ScopeDefinitionHandle scopeDefinitionHandle)
            => s_definingScopeToAssemblyDispenser.GetOrAdd(new QScopeDefinition(reader, scopeDefinitionHandle));

        private static readonly Dispenser<QScopeDefinition, RuntimeAssembly> s_definingScopeToAssemblyDispenser =
            DispenserFactory.CreateDispenserV<QScopeDefinition, RuntimeAssembly>(
                DispenserScenario.Scope_Assembly,
                static scope => RuntimeAssemblyInfo.GetRuntimeAssembly(scope.Handle.ToRuntimeAssemblyName(scope.Reader)));
    }
}
