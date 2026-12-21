// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading.Tasks;

using ILCompiler.DependencyAnalysis;
using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;
using ILCompiler.DependencyAnalysisFramework;
using ObjectData = ILCompiler.DependencyAnalysis.ObjectNode.ObjectData;

using Internal.JitInterface;
using Internal.Text;
using Internal.TypeSystem;

//
// A target-independent object writer that assembles the compiler's data and stubs into LLVM bitcode.
// The resulting module is compiled to a native object file by a stock LLVM toolchain (e. g. clang),
// for whatever target triple the compilation was configured with. This allows NativeAOT-LLVM to
// target any architecture and object file format that LLVM supports, without a per-target writer.
//
// - Data nodes become (packed struct) global variables, with relocations expressed as constant
//   pointer expressions. A relative pointer is measured from the address of the field itself.
// - Code nodes are the compiler-generated stubs (unboxing stubs, ReadyToRun helpers, etc.). They are written
//   once, against "IStubEmitter", and emitted as LLVM IR functions by "LlvmIrEmitter" (the same code produces
//   WASM bytecode via "LlvmWasmEmitter" for the WASM object writer). The function types come from "LlvmAbi", which
//   mirrors what the LLVM Jit uses for the same functions, so the (cross-module) calls and definitions match.
// - The LLVM Jit attaches debug information to the assembled stubs and globals before writing bitcode.
//
namespace ILCompiler.ObjectWriter
{
    internal sealed class LlvmIrObjectWriter : ILlvmIrModule
    {
        private readonly LLVMCodegenCompilation _compilation;
        private readonly NodeFactory _factory;
        private readonly int _pointerSize;
        private readonly Dictionary<ISymbolNode, int> _symbolDataSizes;
        private readonly string _intPtrType;

        private readonly StringBuilder _body = new();
        private readonly Dictionary<ISymbolNode, string> _symbolNames = [];
        private readonly HashSet<string> _definedNames = [];
        private readonly Dictionary<string, ISymbolNode> _referencedNames = [];
        private readonly HashSet<string> _addressTaken = [];
        private bool _emittingStackTrace;
        private readonly Utf8StringBuilder _utf8StringBuilder = new();
        private readonly List<string> _usedGlobals = [];
        private bool _referencesImageBase;
        private int _nextGlobalIndex;
        // The private global and offset of each data symbol defined in this module (the symbols are aliases into them).
        private readonly Dictionary<ISymbolNode, (string Global, int Offset)> _dataSymbolLocations = [];

        private LlvmIrObjectWriter(LLVMCodegenCompilation compilation, Dictionary<ISymbolNode, int> sizes)
        {
            _compilation = compilation;
            _symbolDataSizes = sizes;
            _factory = compilation.NodeFactory;
            _pointerSize = _factory.Target.PointerSize;
            _intPtrType = _pointerSize == 8 ? "i64" : "i32";
        }

        public static void EmitObject(string objectFilePath, IEnumerable<DependencyNode> nodes, LLVMCodegenCompilation compilation,
            IObjectDumper dumper, ParallelOptions parallelOptions)
        {
            NodeFactory factory = compilation.NodeFactory;

            // The data of all nodes is computed up front: "IMAGE_REL_SYMBOL_SIZE" needs the size of nodes emitted later.
            Dictionary<ISymbolNode, int> sizes = [];
            HashSet<ISymbolNode> imageRelativeTargets = [];
            Dictionary<string, Utf8String> candidates = [];
            List<(ObjectNode Node, ObjectData Contents)> emittedNodes = [];
            foreach (DependencyNode depNode in nodes)
            {
                ObjectNode node = depNode as ObjectNode;
                if (node == null)
                {
                    if (depNode is LLVMMethodCodeNode methodCodeNode)
                    {
                        dumper?.DumpExternalObjectNode(factory, methodCodeNode);
                        if (!factory.Target.IsWasm && !methodCodeNode.Method.IsUnmanagedCallersOnly &&
                            factory.GetSymbolAlternateName(methodCodeNode, out _).IsNull)
                        {
                            Utf8String name = factory.NameMangler.GetMangledMethodName(methodCodeNode.Method);
                            candidates.TryAdd(QuoteName(name.ToString()), name);
                        }
                    }
                    continue;
                }

                if (node.ShouldSkipEmittingObjectNode(factory))
                    continue;

                ObjectData nodeContents = node.GetData(factory);
                dumper?.DumpObjectNode(factory, node, nodeContents);
                if (node is ISymbolNode symbol)
                    sizes[symbol] = nodeContents.Data.Length;
                if (node is ExternMethodCellNode methodCell)
                    methodCell.EmitWarnings(compilation);
                foreach (Relocation reloc in nodeContents.Relocs)
                    if (reloc.RelocType == RelocType.IMAGE_REL_BASED_ABSOLUTE)
                        imageRelativeTargets.Add(reloc.Target);
                emittedNodes.Add((node, nodeContents));
            }

            // Amortize clang startup on small programs. Partition deterministically regardless of worker count.
            // Keep ordered sections and image-relative references together. A COFF RVA needs the underlying
            // private global, whereas ordinary cross-module references can use the public symbol directly.
            int count = factory.Target.IsWasm ? 1 : Math.Min(compilation.ModuleCount, 1 + emittedNodes.Count / 4096);
            var partitions = new List<(ObjectNode Node, ObjectData Contents)>[count];
            for (int i = 0; i < count; i++)
                partitions[i] = [];
            int next = 0;
            foreach ((ObjectNode node, ObjectData contents) in emittedNodes)
            {
                bool keepTogether = count == 1 || !IsStandardSection(node.GetSection(factory)) ||
                    contents.DefinedSymbols.Any(imageRelativeTargets.Contains) ||
                    contents.Relocs.Any(r => r.RelocType == RelocType.IMAGE_REL_BASED_ABSOLUTE);
                partitions[keepTogether ? 0 : next++ % count].Add((node, contents));
            }

            string basePath = Path.ChangeExtension(Path.ChangeExtension(objectFilePath, null), ".data");
            Parallel.For(0, count, parallelOptions, index =>
            {
                if (index != 0 && partitions[index].Count == 0)
                    return;
                var writer = new LlvmIrObjectWriter(compilation, sizes);
                if (index == 0 && compilation.Options.IsConsole)
                {
                    // Retain a relocation even with --gc-sections. A mixed SDK must fail
                    // at link time before two allocators can disagree on the heap stride.
                    string layout = compilation.Options.CompactObjectHeaders ? "Compact" : "Standard";
                    writer._body.AppendLine($"@Rhp{layout}ObjectHeaders = external constant i8");
                    writer._body.AppendLine($"@__object_header_layout = private constant ptr @Rhp{layout}ObjectHeaders");
                    writer._usedGlobals.Add("@__object_header_layout");
                }
                string path = (index == 0 ? basePath : $"{basePath}.{index}") + compilation.Options.ModuleExtension;
                writer.EmitPartition(partitions[index], path);
                lock (candidates)
                {
                    foreach (string name in writer._addressTaken)
                        candidates.Remove(name);
                }
                compilation.GetCompilationResults().Add(path);
            });

            if (candidates.Count != 0)
            {
                Utf8StringBuilder names = new();
                foreach (Utf8String name in candidates.Values)
                    names.Append(name).Append("\0"u8);
                compilation.SelectManagedCallingConvention(names.AsSpan());
            }

            // Keep an (empty) file at the requested object path so that incremental build logic is satisfied.
            File.WriteAllBytes(objectFilePath, []);
        }

        private void EmitPartition(List<(ObjectNode Node, ObjectData Contents)> nodes, string bitcodePath)
        {
            string[] globals = new string[nodes.Count];
            for (int i = 0; i < nodes.Count; i++)
            {
                (ObjectNode node, ObjectData data) = nodes[i];
                if (node.GetSection(_factory).Type == SectionType.Executable)
                    continue;

                // Give a standalone definition its actual name so it can also serve as the COFF COMDAT key.
                string global = !_factory.Target.IsWasm && data.DefinedSymbols.Length == 1 && data.DefinedSymbols[0].Offset == 0
                    ? GetSymbolName(data.DefinedSymbols[0]) : $"@__ilc_data_{_nextGlobalIndex++}";
                globals[i] = global;
                foreach (ISymbolDefinitionNode symbol in data.DefinedSymbols)
                    _dataSymbolLocations[symbol] = (global, symbol.Offset);
            }

            for (int i = 0; i < nodes.Count; i++)
            {
                (ObjectNode node, ObjectData nodeContents) = nodes[i];
                ObjectNodeSection section = node.GetSection(_factory);
                if (section.Type == SectionType.Executable)
                {
                    EmitFunction(node, nodeContents);
                }
                else
                {
                    // Stack trace mappings are diagnostic addresses. Actual callable entries also
                    // have a relocation in the invoke map, a vtable, a stub or a JIT module.
                    _emittingStackTrace = node is StackTraceMethodMappingNode;
                    EmitData(section, nodeContents, globals[i]);
                    _emittingStackTrace = false;
                }
            }

            using MemoryStream ir = new();
            using (StreamWriter output = new StreamWriter(ir, new UTF8Encoding(false), leaveOpen: true))
                WriteModule(output);
            // LLVM's assembly parser requires a trailing null outside the input range.
            ir.WriteByte(0);
            CorInfoImpl.JitWriteBitcode(bitcodePath, ir.GetBuffer().AsSpan(0, checked((int)ir.Length)), _compilation.EmitsNativeDebugInfo);
        }

        private void WriteModule(StreamWriter output)
        {
            output.Write("source_filename = \"ILC data\"\n");
            output.Write($"target datalayout = \"{_compilation.Options.DataLayout}\"\n");
            output.Write($"target triple = \"{_compilation.Options.Target}\"\n\n");

            List<string> attributeGroups = [];
            foreach ((string name, ISymbolNode symbol) in _referencedNames)
            {
                if (_definedNames.Contains(name))
                    continue;

                if (!WasmFunctionType.IsFunction(symbol))
                {
                    output.Write($"{name} = external global i8\n");
                    continue;
                }

                // Declare functions with their real signatures: some linkers (e. g. wasm-ld) check them, and the
                // definitions (e. g. in the code compiled by the Jit) have to match the declarations.
                string declaration;
                if (TryGetFunctionType(symbol, out LlvmFunctionType type))
                {
                    declaration = $"declare {type.ReturnSignature} {name}({string.Join(", ", GetLlvmParameterTypes(type))})";
                }
                else if (!_factory.Target.IsWasm)
                {
                    // NAOT-LLVM: native linkers do not check the signatures of external functions.
                    declaration = $"declare void {name}()";
                }
                else
                {
                    throw new NotSupportedException($"Unknown signature for function symbol: {symbol}");
                }
                if (_factory.Target.IsWasm && symbol is ExternWasmMethodNode wasmImport &&
                    wasmImport.GetImportModuleAndName(_compilation, out string importModule, out string importName))
                {
                    declaration += $" #{attributeGroups.Count}";
                    attributeGroups.Add($"\"wasm-import-module\"=\"{importModule}\" \"wasm-import-name\"=\"{importName}\"");
                }
                output.Write(declaration);
                output.Write('\n');
            }
            if (_referencesImageBase)
            {
                output.Write("@__ImageBase = external dso_local constant i8\n");
            }
            output.Write('\n');
            output.Write(_body);

            if (_usedGlobals.Count != 0)
            {
                string usedList = string.Join(", ", _usedGlobals.Select(g => "ptr " + g));
                output.Write($"@llvm.used = appending global [{_usedGlobals.Count} x ptr] [{usedList}], section \"llvm.metadata\"\n");
            }

            for (int i = 0; i < attributeGroups.Count; i++)
            {
                output.Write($"attributes #{i} = {{ {attributeGroups[i]} }}\n");
            }
        }

        //
        // Symbols.
        //

        private string GetSymbolName(ISymbolNode symbol)
        {
            if (!_symbolNames.TryGetValue(symbol, out string name))
            {
                symbol.AppendMangledName(_compilation.NameMangler, _utf8StringBuilder.Clear());
                name = QuoteName(_utf8StringBuilder.ToString());
                _symbolNames.Add(symbol, name);
            }
            return name;
        }

        private string ReferenceSymbol(ISymbolNode symbol)
        {
            string name = GetSymbolName(symbol);
            _referencedNames.TryAdd(name, symbol);
            if (!_factory.Target.IsWasm && !_emittingStackTrace && WasmFunctionType.IsFunction(symbol))
                _addressTaken.Add(name);
            return name;
        }

        // LLVM lowers "symbol - __ImageBase" to an image-relative relocation only for global objects, not for aliases.
        private string ImageRelativeTargetExpression(ISymbolNode target, long addend)
        {
            if (!_dataSymbolLocations.TryGetValue(target, out (string Global, int Offset) location))
            {
                return SymbolAddressExpression(target, addend);
            }

            ReferenceSymbol(target); // Keeps the target from being declared as external.
            addend += location.Offset + target.Offset;
            return addend == 0 ? location.Global : $"getelementptr (i8, ptr {location.Global}, {_intPtrType} {addend})";
        }

        // The linker-defined start of the Windows image, for image-relative addresses.
        private string ReferenceImageBase()
        {
            _referencesImageBase = true;
            return "@__ImageBase";
        }

        private void DefineName(string name)
        {
            if (!_definedNames.Add(name))
            {
                throw new InvalidOperationException($"Duplicate symbol definition: {name}");
            }
        }

        private static string QuoteName(string name)
        {
            StringBuilder sb = new StringBuilder(name.Length + 3);
            sb.Append("@\"");
            foreach (byte b in Encoding.UTF8.GetBytes(name))
            {
                if (b < 0x20 || b >= 0x7F || b == '"' || b == '\\')
                {
                    sb.Append('\\').Append(b.ToString("X2"));
                }
                else
                {
                    sb.Append((char)b);
                }
            }
            sb.Append('"');
            return sb.ToString();
        }

        // A constant expression for "symbol + offset" of pointer type.
        private string SymbolAddressExpression(ISymbolNode target, long addend)
        {
            string name = ReferenceSymbol(target);
            addend += target.Offset;
            return addend == 0 ? name : $"getelementptr (i8, ptr {name}, {_intPtrType} {addend})";
        }

        //
        // Data.
        //

        private int GetSymbolDataSize(ISymbolNode target)
        {
            return _symbolDataSizes.TryGetValue(target, out int size) ? size :
                throw new NotSupportedException($"Size of a symbol that is not emitted: {target}");
        }

        private void EmitData(ObjectNodeSection section, ObjectData data, string globalName)
        {
            byte[] bytes = (byte[])data.Data.Clone();

            // Build the initializer as a packed struct of byte arrays and pointers.
            List<string> types = [];
            List<string> values = [];
            Relocation[] relocs = (Relocation[])data.Relocs.Clone();
            Array.Sort(relocs, (x, y) => x.Offset.CompareTo(y.Offset));

            int position = 0;
            foreach (Relocation reloc in relocs)
            {
                if (reloc.RelocType == RelocType.IMAGE_REL_SYMBOL_SIZE)
                {
                    // Not a real relocation: the size of the target's data, known at compile time.
                    Span<byte> location = bytes.AsSpan(reloc.Offset, sizeof(int));
                    WriteInt32(location, GetSymbolDataSize(reloc.Target) + ReadInt32(location));
                    continue;
                }

                int size;
                switch (reloc.RelocType)
                {
                    case RelocType.IMAGE_REL_BASED_DIR64 when _pointerSize == 8:
                    case RelocType.IMAGE_REL_BASED_HIGHLOW when _pointerSize == 4:
                        size = _pointerSize;
                        break;
                    case RelocType.IMAGE_REL_BASED_ABSOLUTE when _factory.Target.IsWindows:
                        size = 4; // Image-relative (RVA), e. g. in the Win32 resources.
                        break;
                    case RelocType.IMAGE_REL_BASED_RELPTR32 when _pointerSize == 8:
                        size = 4;
                        break;
                    default:
                        throw new NotSupportedException($"Unsupported data relocation type: {reloc.RelocType}");
                }

                AppendBytes(types, values, bytes, position, reloc.Offset - position);

                // TODO-LLVM: reads addends in the target byte order; remove once ILC and the type system support big-
                // endian targets. See issue #395.
                // ObjectDataBuilder wrote the addend in the byte order of the target.
                long addend = size == 8 ? ReadInt64(bytes.AsSpan(reloc.Offset, size)) : ReadInt32(bytes.AsSpan(reloc.Offset, size));

                if (reloc.RelocType == RelocType.IMAGE_REL_BASED_RELPTR32)
                {
                    // Use the containing global (not an alias) as the base so LLVM can
                    // fold the subtraction into a PC-relative relocation even on COFF.
                    string target = SymbolAddressExpression(reloc.Target, addend);
                    string field = $"getelementptr (i8, ptr {globalName}, i64 {reloc.Offset})";
                    types.Add("i32");
                    values.Add($"i32 trunc (i64 sub (i64 ptrtoint (ptr {target} to i64), i64 ptrtoint (ptr {field} to i64)) to i32)");
                }
                else if (reloc.RelocType == RelocType.IMAGE_REL_BASED_ABSOLUTE)
                {
                    // The form clang uses for image-relative addresses, which LLVM emits as an "ADDR32NB" relocation.
                    types.Add("i32");
                    values.Add($"i32 trunc (i64 sub (i64 ptrtoint (ptr {ImageRelativeTargetExpression(reloc.Target, addend)} to i64), " +
                        $"i64 ptrtoint (ptr {ReferenceImageBase()} to i64)) to i32)");
                }
                else
                {
                    types.Add("ptr");
                    values.Add("ptr " + SymbolAddressExpression(reloc.Target, addend));
                }
                position = reloc.Offset + size;
            }
            AppendBytes(types, values, bytes, position, bytes.Length - position);

            bool isReadOnly = section.Type == SectionType.ReadOnly;
            bool isZeroInit = relocs.Length == 0 && Array.TrueForAll(bytes, b => b == 0);
            // Thread-local data, e. g. the root of the inlined thread statics, is a "thread_local" global: LLVM places
            // it into the target's TLS section and emits the target's TLS access sequence for it.
            bool isThreadLocal = section == ObjectNodeSection.TLSSection;
            string sectionAttribute = isThreadLocal ? null : GetSectionAttribute(section);

            bool named = data.DefinedSymbols.Length == 1 && globalName == GetSymbolName(data.DefinedSymbols[0]);
            bool comdat = named && section == ObjectNodeSection.FoldableReadOnlyDataSection && !_factory.Target.IsApplePlatform;
            if (comdat)
                _body.Append('$').Append(globalName.AsSpan(1)).Append(" = comdat any\n");
            if (named)
                DefineName(globalName);
            _body.Append(globalName).Append(" = ");
            if (comdat)
                _body.Append("weak_odr ");
            _body.Append(named ? "hidden " : "private ");
            if (isThreadLocal)
                _body.Append("thread_local ");
            _body.Append(isReadOnly ? "constant " : "global ");
            if (isZeroInit)
            {
                _body.Append($"[{bytes.Length} x i8] zeroinitializer");
            }
            else
            {
                _body.Append("<{ ").Append(string.Join(", ", types)).Append(" }> <{ ");
                _body.Append(string.Join(", ", values)).Append(" }>");
            }
            if (sectionAttribute != null)
            {
                _body.Append(", section \"").Append(sectionAttribute).Append('"');
            }
            if (comdat)
                _body.Append(", comdat");
            _body.Append($", align {Math.Max(1, data.Alignment)}\n");

            foreach (ISymbolDefinitionNode definedSymbol in data.DefinedSymbols)
            {
                if (!named)
                    EmitDataAlias(GetSymbolName(definedSymbol), globalName, definedSymbol.Offset, !_factory.Target.IsWasm);
                if (_factory.GetSymbolAlternateName(definedSymbol, out bool hidden) is { IsNull: false } alternateNameUtf8 && alternateNameUtf8.ToString() is string alternateName)
                {
                    EmitDataAlias(QuoteName(alternateName), globalName, definedSymbol.Offset, hidden);
                }
            }

            // The modules section is referenced by start/stop symbols only, keep it alive.
            if (data.DefinedSymbols.Any(s => s is ModulesSectionNode))
            {
                _usedGlobals.Add(globalName);
            }
        }

        private void EmitDataAlias(string name, string globalName, int offset, bool hidden)
        {
            DefineName(name);
            _body.Append(name).Append(hidden ? " = hidden alias i8, " : " = alias i8, ");
            _body.Append(offset == 0 ? $"ptr {globalName}" : $"getelementptr (i8, ptr {globalName}, {_intPtrType} {offset})");
            _body.Append('\n');
        }

        // TODO-LLVM: reads and writes in the target byte order; remove once ILC and the type system support big-endian
        // targets. See issue #395.
        private int ReadInt32(ReadOnlySpan<byte> source) =>
            _factory.Target.IsLittleEndian ? BinaryPrimitives.ReadInt32LittleEndian(source) : BinaryPrimitives.ReadInt32BigEndian(source);

        private long ReadInt64(ReadOnlySpan<byte> source) =>
            _factory.Target.IsLittleEndian ? BinaryPrimitives.ReadInt64LittleEndian(source) : BinaryPrimitives.ReadInt64BigEndian(source);

        private void WriteInt32(Span<byte> destination, int value)
        {
            if (_factory.Target.IsLittleEndian)
                BinaryPrimitives.WriteInt32LittleEndian(destination, value);
            else
                BinaryPrimitives.WriteInt32BigEndian(destination, value);
        }

        private static void AppendBytes(List<string> types, List<string> values, byte[] bytes, int start, int length)
        {
            if (length <= 0)
                return;

            string type = $"[{length} x i8]";
            types.Add(type);

            StringBuilder sb = new StringBuilder(type.Length + length * 2 + 4);
            sb.Append(type).Append(" c\"");
            for (int i = start; i < start + length; i++)
            {
                byte b = bytes[i];
                if (b >= 0x20 && b < 0x7F && b != '"' && b != '\\')
                {
                    sb.Append((char)b);
                }
                else
                {
                    sb.Append('\\').Append(b.ToString("X2"));
                }
            }
            sb.Append('"');
            values.Add(sb.ToString());
        }

        private static bool IsStandardSection(ObjectNodeSection section) =>
            section == ObjectNodeSection.DataSection || section == ObjectNodeSection.ReadOnlyDataSection ||
                section == ObjectNodeSection.FoldableReadOnlyDataSection || section == ObjectNodeSection.BssSection ||
                section == ObjectNodeSection.TextSection;

        private string GetSectionAttribute(ObjectNodeSection section)
        {
            if (IsStandardSection(section))
            {
                return null; // Let LLVM choose the standard section.
            }

            string name = section.Name;
            if (_factory.Target.IsApplePlatform)
            {
                // Bootstrap locates module headers via section$start$__DATA$__modules.
                string machSection = name.StartsWith("__", StringComparison.Ordinal) ? name : "__" + name.TrimStart('.');
                return $"__DATA,{machSection}";
            }
            if (_factory.Target.IsWindows || name.StartsWith('.') || name.StartsWith('_'))
            {
                return name;
            }
            return "." + name;
        }

        //
        // Code: the stubs are emitted into LLVM IR functions by "LlvmIrEmitter".
        //

        // Fat function pointers are tagged with the lowest bits of the address, so functions must not be aligned less than "MinimumFunctionAlignment".
        private int StubAlignment => Math.Max(16, _factory.Target.MinimumFunctionAlignment);

        private static List<string> GetLlvmParameterTypes(LlvmFunctionType type)
        {
            List<string> types = [];
            for (int i = 0; i < type.Parameters.Length; i++)
            {
                types.Add(type.ParameterSignature(i));
            }
            return types;
        }

        private bool TryGetFunctionType(ISymbolNode symbol, out LlvmFunctionType type)
        {
            if (LlvmAbi.TryGetFunctionType(_factory, symbol, out type))
            {
                return true;
            }

            if (symbol is IWasmFunctionNode wasmFunctionNode)
            {
                // Imports from the host environment ("ExternWasmMethodNode") are described by their WASM signature.
                type = LlvmFunctionType.FromWasm(wasmFunctionNode.GetWasmFunctionType(_factory));
                return true;
            }

            return false;
        }

        private void EmitFunction(ObjectNode node, ObjectData data)
        {
            if (node is not ILlvmIrFunctionNode function)
            {
                throw new NotSupportedException($"Unsupported code node: {node}");
            }

            ISymbolDefinitionNode primarySymbol = data.DefinedSymbols[0];
            Debug.Assert(primarySymbol.Offset == 0);
            if (!TryGetFunctionType(primarySymbol, out LlvmFunctionType type))
            {
                throw new NotSupportedException($"Unknown function signature for: {primarySymbol}");
            }

            string name = GetSymbolName(primarySymbol);
            DefineName(name);

            // The native unwinder must also traverse unboxing and lookup stubs. On Windows, it unwinds
            // through them to reach the unhandled exception filter that diagnoses a hardware fault.
            string unwindAttribute = _compilation.Options.ExceptionHandlingModel switch
            {
                CorInfoLlvmEHModel.CORINFO_LLVM_EH_NATIVE => " uwtable(sync)",
                CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED when _factory.Target.IsWindows => " nounwind uwtable(sync)",
                CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED => " nounwind",
                _ => "",
            };
            LlvmIrEmitter emitter = new LlvmIrEmitter(_factory, this, type, name, StubAlignment, unwindAttribute);
            function.EmitLlvmIr(_factory, ref emitter);
            _body.Append(emitter.GetFunctionText());

            foreach (ISymbolDefinitionNode definedSymbol in data.DefinedSymbols)
            {
                if (definedSymbol != primarySymbol)
                {
                    Debug.Assert(definedSymbol.Offset == 0);
                    string aliasName = GetSymbolName(definedSymbol);
                    DefineName(aliasName);
                    _body.Append($"{aliasName} = alias i8, ptr {name}\n");
                }
                if (_factory.GetSymbolAlternateName(definedSymbol, out _) is { IsNull: false } alternateNameUtf8 && alternateNameUtf8.ToString() is string alternateName)
                {
                    string aliasName = QuoteName(alternateName);
                    DefineName(aliasName);
                    _body.Append($"{aliasName} = alias i8, ptr {name}\n");
                }
            }
        }

        string ILlvmIrModule.ReferenceSymbol(ISymbolNode symbol) => ReferenceSymbol(symbol);

        string ILlvmIrModule.GetSymbolAddressExpression(ISymbolNode symbol, long addend) => SymbolAddressExpression(symbol, addend);
    }
}
