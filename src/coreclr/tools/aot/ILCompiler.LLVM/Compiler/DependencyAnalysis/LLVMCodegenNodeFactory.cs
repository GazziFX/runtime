// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;

using ILCompiler.DependencyAnalysis.Llvm;

using Internal.JitInterface;
using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler.DependencyAnalysis
{
    internal sealed class LLVMCodegenNodeFactory : NodeFactory, ILlvmAbiClassifier
    {
        private readonly CorInfoLlvmEHModel _ehModel;
        private readonly int _thunkPoolSize;

        private readonly Dictionary<string, ExternMethodCellNode> _externMethodCells = new();
        private readonly NodeCache<ExternMethodCellNode, ExternWasmMethodNode> _externWasmMethods =
            new(methodCell => new ExternWasmMethodNode(methodCell));
        private readonly ConcurrentDictionary<MethodDesc, LlvmThunkPoolNode> _llvmThunkPools = new();

        public LLVMCodegenNodeFactory(
            LLVMCodegenConfigProvider options,
            CompilerTypeSystemContext context,
            CompilationModuleGroup compilationModuleGroup,
            MetadataManager metadataManager,
            InteropStubManager interopStubManager,
            NameMangler nameMangler,
            VTableSliceProvider vtableSliceProvider,
            DictionaryLayoutProvider dictionaryLayoutProvider,
            InlinedThreadStatics inlinedThreadStatics,
            PreinitializationManager preinitializationManager,
            DevirtualizationManager devirtualizationManager,
            ObjectDataInterner dataInterner,
            TypeMapManager typeMapManager)
            : base(context,
                  compilationModuleGroup,
                  metadataManager,
                  interopStubManager,
                  nameMangler,
                  new LazyGenericsDisabledPolicy(),
                  vtableSliceProvider,
                  dictionaryLayoutProvider,
                  inlinedThreadStatics,
                  new ImportedNodeProviderThrowing(),
                  preinitializationManager,
                  devirtualizationManager,
                  dataInterner,
                  typeMapManager)
        {
            _ehModel = options.ExceptionHandlingModel;
            _thunkPoolSize = options.ThunkPoolSize;
        }

        public override bool TargetsEmulatedEH() => _ehModel is CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED;

        // A direct P/Invoke can target a static archive. Only use dllimport for
        // exact SDK exports, excluding the CRT which can also be linked statically.
        public bool IsWindowsSdkImport(string module, string entryPoint)
        {
            if (module.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
                module = module[..^4];
            return s_windowsImports.Value.TryGetValue(module, out var names) && names.Contains(entryPoint);
        }

        private static readonly Lazy<Dictionary<string, HashSet<string>>> s_windowsImports = new(() =>
        {
            var imports = new Dictionary<string, HashSet<string>>(StringComparer.OrdinalIgnoreCase);
            using var reader = new StreamReader(typeof(LLVMCodegenNodeFactory).Assembly.GetManifestResourceStream("WindowsAPIs.txt"));
            while (reader.ReadLine() is string line)
            {
                int separator = line.IndexOf('!');
                if (separator <= 0 || line.StartsWith('#') || line.StartsWith("ucrtbase!", StringComparison.OrdinalIgnoreCase))
                    continue;
                string module = line[..separator];
                if (!imports.TryGetValue(module, out var names))
                    imports[module] = names = new HashSet<string>(StringComparer.Ordinal);
                names.Add(line[(separator + 1)..]);
            }
            return imports;
        });

        internal ExternMethodCellNode ExternMethodCell(Utf8String name, MethodDesc method, bool isHostImport)
        {
            Dictionary<string, ExternMethodCellNode> map = _externMethodCells;

            // Not lockless since we mutate the node. Contention on this path is not expected.
            //
            lock (map)
            {
                ref ExternMethodCellNode node = ref CollectionsMarshal.GetValueRefOrAddDefault(map, name.ToString(), out bool exists);
                if (!exists)
                {
                    node = new ExternMethodCellNode(name);
                }
                node.AddMethod(method, isHostImport);
                return node;
            }
        }

        internal ExternWasmMethodNode ExternWasmMethod(ExternMethodCellNode methodCell) => _externWasmMethods.GetOrAdd(methodCell);

        internal ISymbolNode WasmSetThunkContextHelper { get; } = new WasmSetThunkContextHelperNode();

        /// <summary>
        /// Gets the pool of statically compiled thunks for a thunk target. See <see cref="LlvmThunkPoolNode"/>.
        /// </summary>
        internal LlvmThunkPoolNode LlvmThunkPool(MethodDesc target) =>
            _llvmThunkPools.GetOrAdd(target, (target, size) => new LlvmThunkPoolNode(target, size), _thunkPoolSize);

        internal List<LlvmThunkPoolNode> GetMarkedLlvmThunkPools()
        {
            List<LlvmThunkPoolNode> pools = new();
            foreach (LlvmThunkPoolNode pool in _llvmThunkPools.Values)
            {
                if (pool.Marked)
                {
                    pools.Add(pool);
                }
            }

            return pools;
        }

        protected override LlvmThunkPoolDirectoryNodeBase CreateLlvmThunkPoolDirectoryNode() =>
            Target.IsWasm ? new LlvmThunkPoolDirectoryNode() : null;

        protected override IMethodNode CreateMethodEntrypointNode(MethodDesc method)
        {
            if (method is LlvmIntrinsicILProvider.IntrinsicMarker)
                return new ExternMethodSymbolNode(this, method);

            if (method.IsInternalCall)
            {
                if (method.IsArrayAddressMethod())
                {
                    return MethodEntrypoint(((ArrayType)method.OwningType).GetArrayMethod(ArrayMethodKind.AddressWithHiddenArg));
                }
                else if (method.GetRuntimeImportName() is Utf8String importName)
                {
                    return new RuntimeImportMethodNode(method, importName, NameMangler);
                }
            }
            if (CompilationModuleGroup.ContainsMethodBody(method, false))
            {
                return new LLVMMethodCodeNode(method);
            }
            else
            {
                return new ExternMethodSymbolNode(this, method);
            }
        }

        protected override IMethodNode CreateUnboxingStubNode(MethodDesc method)
        {
            if (method.IsCanonicalMethod(CanonicalFormKind.Specific) && !method.HasInstantiation)
            {
                // Unboxing stubs to canonical instance methods need a special unboxing stub that unboxes
                // 'this' and also provides an instantiation argument (we do a calling convention conversion).
                // We don't do this for generic instance methods though because they don't use the MethodTable
                // for the generic context anyway.
                return new LLVMMethodCodeNode(TypeSystemContext.GetSpecialUnboxingThunk(method, TypeSystemContext.GeneratedAssembly));
            }
            else
            {
                // Otherwise we just unbox 'this' and don't touch anything else.
                return new UnboxingStubNode(method);
            }
        }

        protected override ISymbolNode CreateReadyToRunHelperNode(ReadyToRunHelperKey helperCall)
        {
            return new ReadyToRunHelperNode(helperCall.HelperId, helperCall.Target);
        }
    }
}
