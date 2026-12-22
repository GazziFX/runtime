// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;

using ILCompiler.DependencyAnalysis;
using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysisFramework;

using Internal.JitInterface;
using Internal.TypeSystem;

namespace ILCompiler
{
    public sealed class LLVMCodegenCompilationBuilder : RyuJitCompilationBuilder
    {
        private readonly LLVMCodegenConfigProvider _config;

        public LLVMCodegenCompilationBuilder(CompilerTypeSystemContext context, CompilationModuleGroup group)
            : base(context, group, new LLVMNameMangler(new LLVMNodeMangler()))
        {
            _config = new LLVMCodegenConfigProvider(context.Target);
        }

        public override CompilationBuilder UseBackendOptions(IEnumerable<string> options)
        {
            base.UseBackendOptions(options);

            _config.SetOptions(GetBackendOptions());

            return this;
        }

        public LLVMCodegenCompilationBuilder UseNativeDebugInfo(bool emit)
        {
            _config.EmitNativeDebugInfo = emit;
            return this;
        }

        protected override RyuJitCompilation CreateCompilation(RyuJitCompilationOptions options, CorJitFlag[] jitFlags)
        {
            ObjectDataInterner interner = _metadataManager.CreateObjectInternerForAddressExposureTracking() ?? ObjectDataInterner.Null;

            var factory = new LLVMCodegenNodeFactory(_config, _context, _compilationGroup, _metadataManager, _interopStubManager, _nameMangler, _vtableSliceProvider, _dictionaryLayoutProvider, _inlinedThreadStatics, GetPreinitializationManager(), _devirtualizationManager, interner, _typeMapManager);
            // Native LLVM threads suspend cooperatively. Both standalone ILC and MSBuild
            // need the same loop polls and memory ordering, even with no codegen options.
            if (!_context.Target.IsWasm)
            {
                _ryujitOptions = [.. _ryujitOptions, new("JitGcPollLoops", "1"), new("JitOrderedVolatile", "1")];
            }
            if (_config.NativeGcMaps)
            {
                _ryujitOptions = [.. _ryujitOptions, new("JitLlvmNativeGcMaps", "1")];
            }
            if (_config.IsExecutable)
            {
                _ryujitOptions = [.. _ryujitOptions, new("JitLlvmExecutable", "1")];
            }
            _ryujitOptions = [.. _ryujitOptions, new("JitFatPointerMask", (_context.Target.Architecture == TargetArchitecture.Wasm32 ? 1 << 31 : 2).ToString("X"))];
            // TODO-LLVM: tells the JIT the byte order through a run-time switch; remove once the JIT supports a target
            // byte order that differs from the host. See issue #394.
            // The Jit runs on a little-endian host: constants it builds from bytes must be read in target order.
            if (!_context.Target.IsLittleEndian)
            {
                _ryujitOptions = [.. _ryujitOptions, new("JitBigEndian", "1")];
            }
            // Derive the allocator layout from CoreLib, never from a second user option.
            bool compact = _context.SystemModule.GetType("System.Threading"u8, "CompactObjectHeaders"u8, throwIfNotFound: false) != null;
            _config.CompactObjectHeaders = compact;
            if (compact && !_config.IsConsole)
                throw new ArgumentException("Compact object headers require a 32-bit embedded console profile.");
            _ryujitOptions = [.. _ryujitOptions, new("JitCompactObjectHeaders", compact ? "1" : "0")];
            JitConfigProvider.Initialize(_context.Target, jitFlags, _ryujitOptions, _jitPath);
            _config.ValidateTarget(_context.Target);
            DependencyAnalyzerBase<NodeFactory> graph = CreateDependencyGraph(factory, new ObjectNode.ObjectNodeComparer(new CompilerComparer()));

            return new LLVMCodegenCompilation(graph, factory, [.._compilationRoots, _typeMapManager], GetILProvider(), _debugInformationProvider, _logger, _config, _inliningPolicy, _instructionSetSupport, _profileDataManager, _methodImportationErrorProvider, _readOnlyFieldPolicy, _methodLayoutAlgorithm, _fileLayoutAlgorithm, options, _parallelism, _orderFile);
        }
    }

    internal sealed class LLVMCodegenConfigProvider
    {
        private readonly string _defaultTriple;
        private readonly TargetDetails _targetDetails;
        private string _consoleTriple;
        private bool _explicitTarget;
        public bool CompactObjectHeaders { get; set; }
        public bool IsConsole => _consoleTriple != null;
        public bool EmitNativeObjects { get; private set; }
        public string ModuleExtension => EmitNativeObjects ? ".o" : ".bc";

        private void SelectConsole(string name)
        {
            (TargetArchitecture architecture, string triple) = name switch
            {
                "wii" or "gamecube" or "wiiu" => (TargetArchitecture.PowerPC, "powerpc-unknown-unknown-eabi"),
                "psp" => (TargetArchitecture.Mipsel, "mipsel-unknown-unknown-elf"),
                "nds" => (TargetArchitecture.ARM, "armv5te-unknown-none-eabi"),
                "horizon" => (TargetArchitecture.ARM, "armv6k-unknown-none-eabihf"),
                "vita" => (TargetArchitecture.ARM, "thumbv7-unknown-none-eabihf"),
                _ => throw new ArgumentException($"Unsupported LLVM console '{name}'.")
            };
            if (_targetDetails.Architecture != architecture || _targetDetails.OperatingSystem != TargetOS.Linux ||
                _targetDetails.Abi != TargetAbi.NativeAot || _targetDetails.IsLittleEndian != (architecture != TargetArchitecture.PowerPC))
                throw new ArgumentException($"LLVM console '{name}' requires the {architecture} target and linux managed libraries.");
            if (_explicitTarget && Target != triple)
                throw new ArgumentException($"LLVM console '{name}' requires target '{triple}'.");
            Target = _consoleTriple = triple;
        }

        internal LLVMCodegenConfigProvider(TargetDetails target)
        {
            _targetDetails = target;
            string arch = target.Architecture switch
            {
                TargetArchitecture.PowerPC => "powerpc",
                TargetArchitecture.Mipsel => "mipsel",
                TargetArchitecture.X86 => "i686",
                TargetArchitecture.X64 => "x86_64",
                TargetArchitecture.ARM => target.IsWindows ? "thumbv7" : target.IsLittleEndian ? "armv7" : "armebv7",
                TargetArchitecture.ARM64 => target.IsApplePlatform ? "arm64" : "aarch64",
                TargetArchitecture.RiscV64 => "riscv64",
                TargetArchitecture.LoongArch64 => "loongarch64",
                TargetArchitecture.Wasm32 => "wasm32",
                TargetArchitecture.Wasm64 => "wasm64",
                _ => throw new PlatformNotSupportedException($"Unsupported LLVM architecture {target.Architecture}.")
            };
            string platform = target.OperatingSystem switch
            {
                TargetOS.Linux when target.Architecture == TargetArchitecture.PowerPC => "unknown-unknown-eabi",
                TargetOS.Linux when target.Architecture == TargetArchitecture.Mipsel => "unknown-unknown-elf",
                TargetOS.Windows => "pc-windows-msvc",
                TargetOS.Linux when target.Abi == TargetAbi.NativeAotArmel => "unknown-linux-gnueabi",
                TargetOS.Linux when target.Architecture == TargetArchitecture.ARM => "unknown-linux-gnueabihf",
                TargetOS.Linux => "unknown-linux-gnu",
                TargetOS.OSX => "apple-macosx",
                TargetOS.MacCatalyst => "apple-ios-macabi",
                TargetOS.iOS => "apple-ios",
                TargetOS.iOSSimulator => "apple-ios-simulator",
                TargetOS.tvOS => "apple-tvos",
                TargetOS.tvOSSimulator => "apple-tvos-simulator",
                TargetOS.FreeBSD => "unknown-freebsd",
                TargetOS.NetBSD => "unknown-netbsd",
                TargetOS.OpenBSD => "unknown-openbsd",
                TargetOS.SunOS => "sun-solaris",
                TargetOS.Browser => "unknown-emscripten",
                TargetOS.Wasi => "unknown-wasip2",
                _ => throw new PlatformNotSupportedException($"Unsupported LLVM operating system {target.OperatingSystem}.")
            };
            if (target.IsWasm != (target.OperatingSystem is TargetOS.Browser or TargetOS.Wasi))
                throw new ArgumentException($"Incompatible LLVM architecture and OS: {arch}-{platform}.");

            Target = _defaultTriple = $"{arch}-{platform}";
            if (target.Architecture is TargetArchitecture.PowerPC or TargetArchitecture.Mipsel)
                _consoleTriple = Target;
            ExceptionHandlingModel = target.IsWasm
                ? CorInfoLlvmEHModel.CORINFO_LLVM_EH_WASM
                : CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED;
        }

        // https://llvm.org/docs/LangRef.html#langref-datalayout
        // e litte endian, mangled names
        // m:e ELF mangling
        // p:32:32 pointer size 32, abi 32
        // i64:64 64 ints aligned 64
        // n:32:64 native widths
        // S128 natural alignment of stack
        private const string WasmDefaultDataLayout = "e-m:e-p:32:32-i64:64-n32:64-S128";
        // WASI threads use wasi-threads, which is only defined for WASI preview 1.
        private const string WasiThreadsTarget = "wasm32-unknown-wasip1-threads";

        internal void ValidateTarget(TargetDetails target)
        {
            if (!target.IsWasm && (UseLlvmIrObjectWriter == false || ExceptionHandlingModel is not
                (CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED or CorInfoLlvmEHModel.CORINFO_LLVM_EH_NATIVE)))
                throw new ArgumentException("Native LLVM targets require ObjectWriter=bitcode and LlvmExceptionHandlingModel=emulated or native.");
            if (ExceptionHandlingModel == CorInfoLlvmEHModel.CORINFO_LLVM_EH_NATIVE &&
                (target.IsWasm || (target.IsWindows && target.Architecture is not (TargetArchitecture.X64 or TargetArchitecture.ARM64))))
                throw new ArgumentException("Native LLVM exception handling requires an Itanium ABI target or Windows x64/arm64.");
            if (Target.Length == 0 || !Target.All(c => char.IsAsciiLetterOrDigit(c) || c is '-' or '_' or '.'))
                throw new ArgumentException($"Invalid LLVM target '{Target}'.");

            if (target.IsWasm)
            {
                string expectedOS = target.OperatingSystem == TargetOS.Browser ? "emscripten" : "wasi";
                if (!Target.StartsWith("wasm32-", StringComparison.Ordinal) || !Target.Contains(expectedOS, StringComparison.Ordinal))
                    throw new ArgumentException($"LLVM target '{Target}' does not match the ILC target {target.OperatingSystem} on {target.Architecture}.");
                DataLayout ??= WasmDefaultDataLayout;
                return;
            }

            ValidateDataLayout(target, CorInfoImpl.JitGetDataLayout(Target, _consoleTriple ?? _defaultTriple));
        }

        // Checks the data layout that LLVM reports for "Target" against the options and the ILC target.
        internal void ValidateDataLayout(TargetDetails target, string layout)
        {
            if (DataLayout != null && DataLayout != layout)
                throw new ArgumentException($"Incompatible DataLayout for LLVM target '{Target}'. Expected '{layout}'.");
            // ILC lays out data in the byte order of its target, so LLVM must compile for the same order. This rejects
            // Windows with "armeb" (Windows ARM is little-endian only) and a "Target" option of the other byte order.
            if (IsBigEndianDataLayout(layout) == target.IsLittleEndian)
                throw new ArgumentException($"LLVM target '{Target}' does not match the byte order of the ILC target " +
                    $"({(target.IsLittleEndian ? "little" : "big")}-endian).");
            DataLayout = layout;
        }

        // The "E" specification selects big-endian; without it, a data layout is little-endian.
        internal static bool IsBigEndianDataLayout(string layout) => layout.Split('-').Contains("E");

        internal void SetOptions(IEnumerable<KeyValuePair<string, string>> options)
        {
            bool useMusl = false;
            bool wasmThreads = false;
            foreach ((string name, string value) in options)
            {
                switch (name)
                {
                    case "LlvmConsole":
                        SelectConsole(value);
                        break;
                    case "Target":
                        _explicitTarget = true;
                        Target = value;
                        break;
                    case "Libc":
                        useMusl = value == "musl";
                        break;
                    case "WasmThreads":
                        wasmThreads = value == "true";
                        break;
                    case "DataLayout":
                        DataLayout = value;
                        break;
                    case "LlvmNativeGcMaps":
                        NativeGcMaps = value switch
                        {
                            "1" => true,
                            "0" => false,
                            _ => bool.Parse(value)
                        };
                        break;
                    case "LlvmExceptionHandlingModel":
                        ExceptionHandlingModel = value switch
                        {
                            "cpp" => CorInfoLlvmEHModel.CORINFO_LLVM_EH_CPP,
                            "wasm" => CorInfoLlvmEHModel.CORINFO_LLVM_EH_WASM,
                            "emulated" => CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED,
                            "native" => CorInfoLlvmEHModel.CORINFO_LLVM_EH_NATIVE,
                            _ => throw new ArgumentException("Invalid LlvmExceptionHandlingModel value")
                        };
                        break;
                    case "LlvmExecutable":
                        IsExecutable = value == "true";
                        break;
                    case "LlvmModulePartition":
                        PartitionByMethod = value switch
                        {
                            "type" => false,
                            "method" => true,
                            _ => throw new ArgumentException("LlvmModulePartition must be 'type' or 'method'")
                        };
                        break;
                    case "MaxLlvmModuleCount":
                        MaxLlvmModuleCount = int.Parse(value);
                        if (MaxLlvmModuleCount < 1)
                        {
                            throw new ArgumentException("LLVM module count must be positive");
                        }
                        break;
                    case "LlvmThunkPoolSize":
                        ThunkPoolSize = int.Parse(value, CultureInfo.InvariantCulture);
                        if (ThunkPoolSize < 1)
                        {
                            throw new ArgumentException("The LLVM thunk pool size must be positive");
                        }
                        break;
                    case "ObjectWriter":
                        EmitNativeObjects = value == "native";
                        UseLlvmIrObjectWriter = value switch
                        {
                            "bitcode" or "native" => true,
                            "wasm" => false,
                            _ => throw new ArgumentException("Invalid ObjectWriter value")
                        };
                        break;
                    default:
                        break;
                }
            }
            if (NativeGcMaps && (!_targetDetails.IsWindows || _targetDetails.Architecture != TargetArchitecture.X64 ||
                Target != _defaultTriple || UseLlvmIrObjectWriter == false || EmitNativeObjects))
                throw new ArgumentException("LlvmNativeGcMaps requires Windows x64, the default LLVM triple and bitcode output.");
            if (EmitNativeObjects && _consoleTriple == null)
                throw new ArgumentException("ObjectWriter=native requires a console target.");
            if (_consoleTriple != null && (Target != _consoleTriple || useMusl || UseLlvmIrObjectWriter == false ||
                ExceptionHandlingModel != CorInfoLlvmEHModel.CORINFO_LLVM_EH_EMULATED))
                throw new ArgumentException($"Console code generation requires '{_consoleTriple}' and emulated exceptions.");
            if (wasmThreads && _targetDetails.OperatingSystem == TargetOS.Wasi && Target == _defaultTriple)
                Target = WasiThreadsTarget;
            if (useMusl && Target == _defaultTriple)
                Target = Target.Replace("-linux-gnu", "-linux-musl");
        }

        public string DataLayout { get; private set; }
        public string Target { get; private set; }
        public bool NativeGcMaps { get; private set; }
        public CorInfoLlvmEHModel ExceptionHandlingModel { get; private set; }

        public bool PartitionByMethod { get; private set; }

        // Whether the code is linked into an executable and not into a shared library, which lets the JIT pick the
        // thread local storage model of an executable.
        public bool IsExecutable { get; private set; }

        // The number of thunks in each thunk pool (one pool per thunk target). Pools cannot grow at run time.
        public int ThunkPoolSize { get; private set; } = LlvmThunkPoolNode.DefaultThunkCount;

        // The number of modules (more precisely, the number of groups of types that the methods are split into). Many
        // small modules let the native build recompile only the ones that an edit changed. Zero means that the compilation
        // picks the number from the size of the app.
        public int MaxLlvmModuleCount { get; private set; }

        // Whether to emit the compiler's data and stubs as (target-independent) LLVM bitcode instead of a WASM object file.
        // Always used for non-WASM targets; "null" means "the target's default".
        public bool? UseLlvmIrObjectWriter { get; private set; }

        public bool EmitNativeDebugInfo { get; set; } = true;
    }
}
