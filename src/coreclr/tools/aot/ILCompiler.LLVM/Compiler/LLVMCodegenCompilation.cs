// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading.Tasks;

using ILCompiler.DependencyAnalysis;
using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;
using ILCompiler.DependencyAnalysisFramework;
using ILCompiler.ObjectWriter;
using ILLink.Shared;

using Internal.IL;
using Internal.IL.Stubs;
using Internal.JitInterface;
using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler
{
    public sealed partial class LLVMCodegenCompilation : RyuJitCompilation
    {
        private Dictionary<int, CorInfoImpl> _compilationContexts = new();
        private readonly LLVMCompilationResults _compilationResults = new();
        private readonly ParallelOptions _parallelOptions;
        private readonly HashSet<Utf8String> _orderedMethods;
        private readonly string _methodOrder;
        private string _outputFile;
        private readonly string _targetCpu;
        private readonly string _targetFeatures;

        internal LLVMCodegenConfigProvider Options { get; }
        internal new LLVMCodegenNodeFactory NodeFactory { get; }

        internal LLVMCodegenCompilation(DependencyAnalyzerBase<NodeFactory> dependencyGraph,
            LLVMCodegenNodeFactory nodeFactory,
            IEnumerable<ICompilationRootProvider> roots,
            ILProvider ilProvider,
            DebugInformationProvider debugInformationProvider,
            Logger logger,
            LLVMCodegenConfigProvider options,
            IInliningPolicy inliningPolicy,
            InstructionSetSupport instructionSetSupport,
            ProfileDataManager profileDataManager,
            MethodImportationErrorProvider errorProvider,
            ReadOnlyFieldPolicy readOnlyFieldPolicy,
            MethodLayoutAlgorithm methodLayoutAlgorithm,
            FileLayoutAlgorithm fileLayoutAlgorithm,
            RyuJitCompilationOptions baseOptions,
            int parallelism,
            string orderFile)
            : base(dependencyGraph, nodeFactory, roots, ilProvider, debugInformationProvider, logger, inliningPolicy, instructionSetSupport,
                profileDataManager, errorProvider, readOnlyFieldPolicy, baseOptions, methodLayoutAlgorithm, fileLayoutAlgorithm, parallelism, orderFile)
        {
            _parallelOptions = new() { MaxDegreeOfParallelism = parallelism };
            NodeFactory = nodeFactory;
            Options = options;
            (_targetCpu, _targetFeatures) = nodeFactory.Target.IsWasm
                ? (null, null)
                : LlvmTargetFeatures.Get(nodeFactory.Target.Architecture, instructionSetSupport);

            if (!nodeFactory.Target.IsWasm && orderFile != null)
            {
                string[] names = File.ReadAllLines(orderFile);
                _orderedMethods = new HashSet<Utf8String>();
                foreach (string name in names)
                    _orderedMethods.Add(new Utf8String(name));
                _methodOrder = string.Join('\n', names);
            }
        }

        protected override void CompileInternal(string outputFile, ObjectDumper dumper)
        {
            Stopwatch stopwatch = Stopwatch.StartNew();
            StartCompilation(outputFile);

            _dependencyGraph.ComputeMarkedNodes();
            Console.WriteLine($"LLVM compilation to IR finished in {stopwatch.Elapsed.TotalSeconds:0.##} seconds");

            NodeFactory.SetMarkingComplete();
            if (NodeFactory.Target.IsWasm)
                WriteWasmImportStubs();
            if (NodeFactory.Target.IsWasm)
            {
                // NAOT-LLVM: the data does not depend on the modules of the methods, so it is written while they are finished.
                // The metadata is the largest single piece of data: compute it next to the others instead of when the writer asks for it.
                Parallel.ForEach([FinishModules, () => EmitObject(dumper), PrecomputeMetadata], _parallelOptions, action => action());
            }
            else
            {
                // NAOT-LLVM: on native targets, stubs and data can expose method addresses. Finalize the managed calling
                // convention only after the object writer has recorded those uses and before serializing any method.
                EmitObject(dumper);
                FinishModules();
                // The arguments of clang which select the CPU and the features of the compilation.
                File.WriteAllText(Path.ChangeExtension(Path.ChangeExtension(_outputFile, null), "cpu.txt"), GetClangCpuArguments());
            }

            // The triple which the build integration passes to clang, derived from the target of the compilation.
            File.WriteAllText(Path.ChangeExtension(Path.ChangeExtension(_outputFile, null), "target.txt"), Options.Target);

            // The list is complete only now: the module of the debug info is added after the others are finished,
            // and the object writer adds its files. Remove .tmp, then .o.
            _compilationResults.SerializeToFile(Path.ChangeExtension(Path.ChangeExtension(_outputFile, null), "results.txt"));
        }

        // NAOT-LLVM: Emscripten expects every imported function to come from its own JS library, whichever module the import names, and
        // fails the (strict) link for the others. The functions imported with "WasmImportLinkage" are supplied by the host when it
        // instantiates the module, so they get an empty definition in a JS library, which is never used. The build integration passes
        // the file to the linker, for browser applications.
        private void WriteWasmImportStubs()
        {
            SortedSet<string> names = new(StringComparer.Ordinal);
            foreach (DependencyNode node in _dependencyGraph.MarkedNodeList)
            {
                if (node is ExternWasmMethodNode import && import.GetImportModuleAndName(this, out _, out string name))
                    names.Add(name);
            }

            string path = Path.ChangeExtension(Path.ChangeExtension(_outputFile, null), "wasm-imports.lib.js");
            if (names.Count == 0)
            {
                File.Delete(path);
                return;
            }

            File.WriteAllLines(path, ["addToLibrary({", .. names.Select(name => $"  \"{name}\": () => {{}},"), "})"]);
        }

        private void StartCompilation(string outputFile)
        {
            _outputFile = outputFile;
        }

        private void PrecomputeMetadata()
        {
            NodeFactory.MetadataManager.GetMetadataBlob(NodeFactory);
        }

        internal void SelectManagedCallingConvention(ReadOnlySpan<byte> names)
        {
            if (!names.IsEmpty)
                CorInfoImpl.JitSelectManagedCallingConvention(_compilationContexts.Values, names);
        }

        private void FinishModules()
        {
            long start = Stopwatch.GetTimestamp();
            Parallel.ForEach(_compilationContexts, _parallelOptions, context =>
            {
                context.Value.JitFinishSingleThreadedCompilation(context.Key == 0 ? _methodOrder : null);
            });

            _compilationContexts = null;
            Console.WriteLine($"LLVM module emission finished in {Stopwatch.GetElapsedTime(start).TotalSeconds:0.##} seconds");

            EmitTypeDebugInfo();
        }

        public override bool EmitsNativeDebugInfo => Options.EmitNativeDebugInfo;

        private void EmitTypeDebugInfo()
        {
            if (_debugInformationProvider is NullDebugInformationProvider || !EmitsNativeDebugInfo)
            {
                return;
            }

            long start = Stopwatch.GetTimestamp();
            CorInfoImpl diModule = CreateModuleCompilationContext(
                "debug", CorInfoLlvmSingleThreadedCompilationContextFlags.CORINFO_LLVM_STCC_ROOT_DEBUG_TYPES);
            LlvmTypesDebugInfoEmit diEmit = new LlvmTypesDebugInfoEmit(this, diModule);

            // Keep the logic below in sync with "ObjectWriter::EmitObject".
            foreach (DependencyNode node in _dependencyGraph.MarkedNodeList)
            {
                // Ensure any allocated MethodTables have debug info.
                if (node is ConstructedEETypeNode methodTable)
                {
                    diEmit.EmitTypeInfo(methodTable.Type);
                }
                else if (node is LLVMMethodCodeNode { HasDebugInfo: true } methodNode)
                {
                    diEmit.EmitMethodInfo(methodNode.Method, methodNode);
                }
            }

            // Ensure all fields associated with generated static bases have debug info.
            foreach (MetadataType typeWithStaticBase in _nodeFactory.MetadataManager.GetTypesWithStaticBases())
            {
                diEmit.EmitTypeInfo(typeWithStaticBase);
            }

            // Finish up and emit the module.
            diModule.JitFinishSingleThreadedCompilation();

            TimeSpan elapsed = Stopwatch.GetElapsedTime(start);
            Console.WriteLine($"LLVM generation of debug info finished in {elapsed.TotalSeconds:0.##} seconds");
        }

        private void EmitObject(ObjectDumper dumper)
        {
            double allocatedBytes = GC.GetAllocatedBytesForCurrentThread();
            long start = Stopwatch.GetTimestamp();

            // Non-WASM targets emit target-independent LLVM IR that is compiled by the native LLVM toolchain.
            // WASM targets default to writing the object file directly, but can opt into the LLVM IR path too.
            bool isWasm = NodeFactory.Target.IsWasm;
            if (Options.UseLlvmIrObjectWriter ?? !isWasm)
            {
                LlvmIrObjectWriter.EmitObject(_outputFile, _dependencyGraph.MarkedNodeList, this, dumper, _parallelOptions);
            }
            else
            {
                WasmObjectWriter.EmitObject(_outputFile, _dependencyGraph.MarkedNodeList, this, dumper);
            }

            TimeSpan elapsed = Stopwatch.GetElapsedTime(start);
            allocatedBytes = GC.GetAllocatedBytesForCurrentThread() - allocatedBytes;
            Console.WriteLine($"Object writing finished in {elapsed.TotalSeconds:0.##} seconds, allocated {allocatedBytes / 1024 / 1024:0.##} MB");
        }

        protected override void ComputeDependencyNodeDependencies(List<DependencyNodeCore<NodeFactory>> obj)
        {
            // Determine the list of method we actually need to compile
            var methodsToCompile = new List<LLVMMethodCodeNode>();
            var canonicalMethodsToCompile = new HashSet<MethodDesc>();

            foreach (DependencyNodeCore<NodeFactory> dependency in obj)
            {
                var methodCodeNodeNeedingCode = dependency as LLVMMethodCodeNode;
                if (methodCodeNodeNeedingCode == null)
                {
                    // To compute dependencies of the shadow method that tracks dictionary
                    // dependencies we need to ensure there is code for the canonical method body.
                    var dependencyMethod = (ShadowMethodNode)dependency;
                    methodCodeNodeNeedingCode = (LLVMMethodCodeNode)dependencyMethod.CanonicalMethodNode;
                }

                // We might have already queued this method for compilation
                MethodDesc method = methodCodeNodeNeedingCode.Method;
                if (method.IsCanonicalMethod(CanonicalFormKind.Any)
                    && !canonicalMethodsToCompile.Add(method))
                {
                    continue;
                }

                methodsToCompile.Add(methodCodeNodeNeedingCode);
            }

            CompileMethods(methodsToCompile);
        }

        // Compiling the methods of a module is sequential, and a batch of methods waits for its biggest module, so a big app
        // needs smaller modules to use its threads. Small apps keep fewer modules: each one costs the native build some setup.
        private const int DefaultModuleCount = 64;
        private const int LargeAppModuleCount = 256;
        private const int LargeAppMethodCount = 50_000;

        private int _moduleCount;

        // NAOT-LLVM: the number of method modules, which also bounds the data partitions of native targets.
        internal int ModuleCount => _moduleCount != 0 ? _moduleCount : DefaultModuleCount;

        private void CompileMethods(List<LLVMMethodCodeNode> methodsToCompile)
        {
            if (_moduleCount == 0)
            {
                // The first batch holds most of an app. The count must not change within a compilation.
                _moduleCount = Options.MaxLlvmModuleCount != 0
                    ? Options.MaxLlvmModuleCount
                    : (methodsToCompile.Count >= LargeAppMethodCount ? LargeAppModuleCount : DefaultModuleCount);
            }

            if (Logger.IsVerbose)
            {
                Logger.LogMessage($"Compiling {methodsToCompile.Count} methods...");
            }

            // The module of a method depends on nothing but the method, and the methods of a module are compiled in
            // list order. An edit then leaves the other modules unchanged, and the native build can skip them.
            var methodsByModule = new List<LLVMMethodCodeNode>[_moduleCount];
            foreach (LLVMMethodCodeNode methodCodeNode in methodsToCompile)
            {
                (methodsByModule[GetModuleIndex(methodCodeNode.Method)] ??= new()).Add(methodCodeNode);
            }

            var work = new List<(CorInfoImpl Context, List<LLVMMethodCodeNode> Methods)>();
            for (int index = 0; index < methodsByModule.Length; index++)
            {
                if (methodsByModule[index] is List<LLVMMethodCodeNode> methods)
                {
                    if (!_compilationContexts.TryGetValue(index, out CorInfoImpl corInfo))
                    {
                        corInfo = CreateModuleCompilationContext(index.ToString());
                        _compilationContexts.Add(index, corInfo);
                    }

                    work.Add((corInfo, methods));
                }
            }

            // The modules differ in size, so hand them out one at a time, the biggest first.
            work.Sort((x, y) => y.Methods.Count.CompareTo(x.Methods.Count));
            Parallel.ForEach(Partitioner.Create(work, EnumerablePartitionerOptions.NoBuffering), _parallelOptions, item =>
            {
                foreach (LLVMMethodCodeNode methodCodeNode in item.Methods)
                {
                    CompileSingleMethod(item.Context, methodCodeNode);
                }
            });
        }

        private int GetModuleIndex(MethodDesc method)
        {
            // Listed methods must be in the same object so their final layout is independent of
            // both parallel compilation and the order in which the graph discovers them.
            if (_orderedMethods != null && _orderedMethods.Contains(NodeFactory.NameMangler.GetMangledMethodName(method)))
                return 0;

            // With method partitioning a large type no longer serializes codegen and Clang work on
            // one module. The mangled name includes signatures and generic instantiations and is
            // independent of discovery order. Keep type locality by default for debug line changes.
            if (Options.PartitionByMethod)
            {
                return (int)(Hash(2166136261, NodeFactory.NameMangler.GetMangledMethodName(method).AsSpan())
                    % (uint)_moduleCount);
            }

            // Keep the methods of a type together, along with its nested types (lambdas, state machines) and the methods
            // of an instantiation of it. An edit to a source file, which moves the line numbers in the debug info of the
            // methods after it, then changes few modules.
            uint hash = 2166136261;
            if (method.OwningType.GetTypeDefinition() is MetadataType { IsModuleType: false } type)
            {
                while (type.ContainingType is MetadataType containingType)
                {
                    type = containingType;
                }

                hash = Hash(hash, type.Namespace.AsSpan());
                hash = Hash(hash, "."u8);
                hash = Hash(hash, type.Name.AsSpan());

                // The instantiations of a generic type go to modules of their own: a type like Dictionary has thousands of
                // methods over its instantiations, and compiling them on one thread would bound the whole batch.
                Instantiation instantiation = method.OwningType.Instantiation;
                for (int i = 0; i < instantiation.Length; i++)
                {
                    hash = Hash(hash, "<"u8);
                    hash = Hash(hash, NodeFactory.NameMangler.GetMangledTypeName(instantiation[i]).AsSpan());
                }
            }
            else
            {
                // Arrays have no type definition, and the module type collects unrelated stubs.
                hash = Hash(hash, NodeFactory.NameMangler.GetMangledMethodName(method).AsSpan());
            }

            return (int)(hash % (uint)_moduleCount);

            // FNV-1a. "string.GetHashCode" differs between processes.
            static uint Hash(uint hash, ReadOnlySpan<byte> bytes)
            {
                foreach (byte b in bytes)
                {
                    hash = (hash ^ b) * 16777619;
                }

                return hash;
            }
        }

        private void CompileSingleMethod(CorInfoImpl corInfo, LLVMMethodCodeNode methodCodeNodeNeedingCode)
        {
            MethodDesc method = methodCodeNodeNeedingCode.Method;

            if (Logger.IsVerbose)
            {
                Logger.LogMessage($"Compiling {method}...");
            }

            TypeSystemException exception = _methodImportationErrorProvider.GetCompilationError(method);

            // If we previously failed to import the method, do not try to import it again and go
            // directly to the error path.
            if (exception == null)
            {
                try
                {
                    corInfo.CompileMethod(methodCodeNodeNeedingCode, null);
                    methodCodeNodeNeedingCode.CompilationCompleted = true;
                }
                catch (TypeSystemException ex)
                {
                    exception = ex;
                }
            }

            if (exception != null)
            {
                // Try to compile the method again, but with a throwing method body this time.
                MethodIL throwingIL = TypeSystemThrowingILEmitter.EmitIL(method, exception);
                corInfo.CompileMethod(methodCodeNodeNeedingCode, throwingIL);
                methodCodeNodeNeedingCode.CompilationCompleted = true;

                if (exception is TypeSystemException.InvalidProgramException
                    && method.OwningType is MetadataType mdOwningType
                    && mdOwningType.HasCustomAttribute("System.Runtime.InteropServices", "ClassInterfaceAttribute"))
                {
                    Logger.LogWarning(method, DiagnosticId.COMInteropNotSupportedInFullAOT);
                }
                if ((_compilationOptions & RyuJitCompilationOptions.UseResilience) != 0)
                    Logger.LogMessage($"Method '{method}' will always throw because: {exception.Message}");
                else
                    Logger.LogError($"Method will always throw because: {exception.Message}", 1005, method, MessageSubCategory.AotAnalysis);
            }
        }

        private string GetClangCpuArguments()
        {
            var arguments = new List<string>();
            if (_targetCpu != null)
                arguments.Add($"-Xclang -target-cpu -Xclang {_targetCpu}");
            if (_targetFeatures != null)
                arguments.AddRange(_targetFeatures.Split(',').Select(feature => $"-Xclang -target-feature -Xclang {feature}"));
            return string.Join(' ', arguments);
        }

        private CorInfoImpl CreateModuleCompilationContext(string kind, CorInfoLlvmSingleThreadedCompilationContextFlags flags = 0)
        {
            CorInfoImpl corInfo = new CorInfoImpl(this);
            // Remove .tmp, then remove .o
            string outputFilePath = Path.ChangeExtension(Path.ChangeExtension(_outputFile, null), $".{kind}{Options.ModuleExtension}");

            corInfo.JitStartSingleThreadedCompilation(flags, outputFilePath, Options.Target, Options.DataLayout, _targetCpu, _targetFeatures);
            _compilationResults.Add(outputFilePath);
            return corInfo;
        }

        public override ISymbolNode GetExternalMethodCell(MethodDesc method, out bool isHostImport)
        {
            string name = PInvokeILProvider.GetDirectCallExternName(method);
            if (!NodeFactory.Target.IsWasm)
            {
                // Only wasm-ld requires all import signatures for a symbol to agree.
                isHostImport = false;
                return new ExternFunctionSymbolNode(new Utf8String(LlvmAbi.GetNativeImportName(name, method, method.Signature, direct: true)));
            }

            MethodDesc target = method is PInvokeTargetNativeMethod nativeMethod ? nativeMethod.Target : method;
            isHostImport = PInvokeILProvider.GetWasmImportCallInfo(target, out _, out _);
            return NodeFactory.ExternMethodCell(new Utf8String(name), method, isHostImport);
        }

        public override CorInfoLlvmEHModel GetLlvmExceptionHandlingModel() => Options.ExceptionHandlingModel;

        internal LLVMCompilationResults GetCompilationResults() => _compilationResults;
    }
}
