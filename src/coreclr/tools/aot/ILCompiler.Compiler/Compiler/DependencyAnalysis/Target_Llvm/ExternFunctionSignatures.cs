// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Threading;

using Internal.Text;
using Internal.TypeSystem;
using Internal.TypeSystem.Ecma;

using ILCompiler.DependencyAnalysis.Wasm;

namespace ILCompiler.DependencyAnalysis.Llvm
{
    //
    // The signatures of the functions that "ExternFunctionSymbolNode"s name. These nodes only carry a name, but
    // the LLVM targets need the function type of every function symbol: WASM object files declare it for each
    // import, the linker checks it against the definition, and LLVM IR can only call through a typed declaration.
    //
    // The functions are either runtime functions, whose signatures come from their "RuntimeImport" declarations
    // in the core library (e. g. the allocators that generic dictionaries point to), or functions that the
    // compiler itself creates and registers here with their type (e. g. the filter funclets in the EH tables).
    //
    public sealed class ExternFunctionSignatures
    {
        private readonly ConcurrentDictionary<Utf8String, LlvmFunctionType> _knownTypes = new();
        private Dictionary<Utf8String, MethodDesc> _runtimeImports;

        // Registers a function that the compiler defines with a fixed LLVM type.
        public void Add(Utf8String name, LlvmFunctionType type)
        {
            LlvmFunctionType existingType = _knownTypes.GetOrAdd(name, type);
            Debug.Assert(existingType.Result == type.Result && existingType.Parameters.SequenceEqual(type.Parameters),
                $"Conflicting signatures for {name}");
        }

        // Gets the "RuntimeImport" method that declares the runtime function with the given name.
        public bool TryGetRuntimeImport(NodeFactory factory, Utf8String name, out MethodDesc method)
        {
            Dictionary<Utf8String, MethodDesc> runtimeImports = Volatile.Read(ref _runtimeImports);
            if (runtimeImports == null)
            {
                runtimeImports = FindRuntimeImports(factory.TypeSystemContext);
                runtimeImports = Interlocked.CompareExchange(ref _runtimeImports, runtimeImports, null) ?? runtimeImports;
            }

            return runtimeImports.TryGetValue(name, out method);
        }

        public bool TryGetLlvmFunctionType(NodeFactory factory, Utf8String name, out LlvmFunctionType type)
        {
            if (_knownTypes.TryGetValue(name, out type))
            {
                return true;
            }

            if (TryGetRuntimeImport(factory, name, out MethodDesc method))
            {
                type = LlvmAbi.GetFunctionType(factory, method);
                return true;
            }

            return false;
        }

        public bool TryGetWasmFunctionType(NodeFactory factory, Utf8String name, out WasmFunctionType type)
        {
            if (_knownTypes.TryGetValue(name, out LlvmFunctionType llvmType))
            {
                type = llvmType.ToWasm(factory.Target);
                return true;
            }

            if (TryGetRuntimeImport(factory, name, out MethodDesc method))
            {
                type = LlvmMethodAbi.GetWasmFunctionType(method);
                return true;
            }

            type = default;
            return false;
        }

        private static Dictionary<Utf8String, MethodDesc> FindRuntimeImports(TypeSystemContext context)
        {
            Dictionary<Utf8String, MethodDesc> runtimeImports = [];
            foreach (MetadataType type in context.SystemModule.GetAllTypes())
            {
                foreach (MethodDesc method in type.GetMethods())
                {
                    if (method is EcmaMethod ecmaMethod && ecmaMethod.GetRuntimeImportName() is Utf8String name)
                    {
                        // The same function may be declared more than once; the first declaration wins.
                        runtimeImports.TryAdd(name, method);
                    }
                }
            }

            return runtimeImports;
        }
    }
}
