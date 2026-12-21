// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

using ILCompiler;
using ILCompiler.DependencyAnalysis;
using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;
using ObjectData = ILCompiler.DependencyAnalysis.ObjectNode.ObjectData;

using Internal.IL;
using Internal.Text;
using Internal.TypeSystem;
using Internal.TypeSystem.Ecma;

[assembly: InternalsVisibleTo("ILCompiler.LLVM")]

namespace Internal.JitInterface
{
    internal sealed unsafe partial class CorInfoImpl
    {
        private static readonly void*[] s_jitExports = new void*[(int)CorJitApiId.CJAI_Count + 1];

        private void* _pNativeContext; // Per-thread context pointer. Used by the Jit; opaque to the EE.
        private LlvmStackTraceCallSites _stackTraceCallSites;

        [UnmanagedCallersOnly]
        public static void addCodeReloc(IntPtr thisHandle, void* handle)
        {
            var _this = GetThis(thisHandle);
            ISymbolNode node = (ISymbolNode)_this.HandleToObject(handle);

            _this._codeRelocs.Add(new Relocation(RelocType.IMAGE_REL_BASED_REL32, 0, node));
        }

        // The offset to add to the symbol's address, like the addend of a relocation to it (e. g. the tag of a fat function pointer).
        [UnmanagedCallersOnly]
        public static int getSymbolOffset(IntPtr thisHandle, void* handle)
        {
            var _this = GetThis(thisHandle);
            return ((ISymbolNode)_this.HandleToObject(handle)).Offset;
        }

        // Only concrete, fixed-size allocations can bypass the runtime EEType load.
        [UnmanagedCallersOnly]
        private static int getCompactAllocationSize(IntPtr thisHandle, void* handle)
        {
            if (GetThis(thisHandle).HandleToObject(handle) is ConstructedEETypeNode node &&
                node.Type is DefType type && !type.IsString && !type.IsInterface &&
                !type.IsCanonicalSubtype(CanonicalFormKind.Any) && !type.HasFinalizer &&
                !type.InstanceByteCount.IsIndeterminate)
            {
                return node.AllocationBaseSize - type.Context.Target.PointerSize;
            }
            return 0;
        }

        // So the char* in cpp is terminated.
        private static byte[] AppendNullByte(ReadOnlySpan<byte> inputArray)
        {
            byte[] nullTerminated = new byte[inputArray.Length + 1];
            inputArray.CopyTo(new Span<byte>(nullTerminated));
            nullTerminated[inputArray.Length] = 0;
            return nullTerminated;
        }

        // The Jit asks for the names of the same methods and symbols many times, and the name of a symbol is built from
        // several lookups in the name mangler, which all compiling threads share. Each module therefore remembers the
        // names it has handed out; one thread at a time compiles the methods of a module, so this needs no lock.
        private Dictionary<object, byte[]> _mangledNames;

        private byte[] GetCachedMangledName(object key, Func<CorInfoImpl, object, byte[]> getName)
        {
            _mangledNames ??= new Dictionary<object, byte[]>();
            if (!_mangledNames.TryGetValue(key, out byte[] name))
            {
                name = getName(this, key);
                _mangledNames.Add(key, name);
            }

            return name;
        }

        [UnmanagedCallersOnly]
        public static byte* getMangledMethodName(IntPtr thisHandle, CORINFO_METHOD_STRUCT_* ftn)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            MethodDesc method = _this.HandleToObject(ftn);
            byte[] mangledName = _this.GetCachedMangledName(method, static (_this, method) =>
                AppendNullByte(_this._compilation.NameMangler.GetMangledMethodName((MethodDesc)method).AsSpan()));

            return (byte*)_this.GetPin(mangledName);
        }

        [UnmanagedCallersOnly]
        public static byte* getMangledSymbolName(IntPtr thisHandle, void* symbolHandle)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            var node = (ISymbolNode)_this.HandleToObject(symbolHandle);
            byte[] mangledName = _this.GetCachedMangledName(node, static (_this, node) =>
            {
                Utf8StringBuilder sb = new Utf8StringBuilder();
                ((ISymbolNode)node).AppendMangledName(_this._compilation.NameMangler, sb);
                return AppendNullByte(sb.AsSpan());
            });

            return (byte*)_this.GetPin(mangledName);
        }

        [UnmanagedCallersOnly]
        public static byte* getMangledFilterFuncletName(IntPtr thisHandle, uint index)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Utf8StringBuilder sb = new Utf8StringBuilder();
            _this.GetMangledFilterFuncletName(sb, index);

            sb.Append("\0");
            return (byte*)_this.GetPin(sb.UnderlyingArray);
        }

        public void GetMangledFilterFuncletName(Utf8StringBuilder builder, uint index)
        {
            builder.Clear();
            _methodCodeNode.AppendMangledName(_compilation.NameMangler, builder);
            builder.Append("$F");
            builder.Append(index.ToStringInvariant());
            builder.Append("_Filter");
        }

        [UnmanagedCallersOnly]
        public static int getSignatureForMethodSymbol(IntPtr thisHandle, void* symbolHandle, CORINFO_SIG_INFO* pSig)
        {
            var _this = GetThis(thisHandle);
            var node = (ISymbolNode)_this.HandleToObject(symbolHandle);

            // Lowering only needs to know whether a direct call targets a native leaf import.
            if (pSig == null)
                return node is RuntimeImportMethodNode import ? GetLeafImportConvention(import.Method) : 0;

            MethodDesc method;
            if (node is IMethodNode { Offset: 0 } methodNode)
            {
                method = methodNode.Method;
            }
            else if (node is not ExternFunctionSymbolNode symbol ||
                     !_this._compilation.NodeFactory.ExternFunctionSignatures.TryGetRuntimeImport(
                         _this._compilation.NodeFactory, symbol.Utf8Name, out method))
            {
                return 0;
            }

            _this.Get_CORINFO_SIG_INFO(method, pSig, scope: null);
            int leaf = GetLeafImportConvention(method);
            if (leaf != 0)
            {
                pSig->callConv = CorInfoCallConv.CORINFO_CALLCONV_UNMANAGED;
                return leaf;
            }
            if (method.IsUnmanagedCallersOnly)
            {
                pSig->callConv = CorInfoCallConv.CORINFO_CALLCONV_UNMANAGED;
                // WASM has one native convention, which still classifies structs differently from managed calls.
                return 1 + (int)(method.Context.Target.IsWasm
                    ? CorInfoCallConvExtension.C
                    : GetUnmanagedCallConv(method, out _));
            }
            return 1;
        }

        // Zero is reserved for a missing signature. Managed calls use one.
        private static int GetLeafImportConvention(MethodDesc method) => LlvmAbi.GetLeafImportConvention(method) switch
        {
            UnmanagedCallingConventions.Cdecl => 1 + (int)CorInfoCallConvExtension.C,
            UnmanagedCallingConventions.Fastcall => 1 + (int)CorInfoCallConvExtension.Fastcall,
            _ => 0,
        };

        private static CorInfoCallConvExtension GetLlvmVectorCallConvention(UnmanagedCallingConventions conventions, out bool suppressGCTransition)
        {
            suppressGCTransition = (conventions & UnmanagedCallingConventions.IsSuppressGcTransition) != 0;
            return (CorInfoCallConvExtension)CorInfoLlvmCallConv.CORINFO_LLVM_VECTORCALL;
        }

        [UnmanagedCallersOnly]
        private static int getNativeCallInfo(IntPtr thisHandle, CORINFO_METHOD_STRUCT_* method, CORINFO_SIG_INFO* signature,
                                             int* isDllImport)
        {
            CorInfoImpl instance = GetThis(thisHandle);
            MethodDesc target = method == null ? null : instance.HandleToObject(method);
            MethodSignature sig = signature == null || signature->methodSignature == null
                ? target?.Signature : instance.HandleToObject(signature->methodSignature);
            *isDllImport = 0;
            if (target is { IsPInvoke: true } && target.Context.Target.IsWindows)
            {
                string name = instance._compilation.PInvokeILProvider.GetDirectCallExternName(target);
                var classifier = (ILlvmAbiClassifier)instance._compilation.NodeFactory;
                *isDllImport = classifier.IsWindowsSdkImport(target.GetPInvokeMethodMetadata().Module, name) ? 1 : 0;
            }
            return sig?.LlvmFixedArgumentCount ?? -1;
        }

        // TODO-LLVM: swapped array data through a fork EE API; remove once the JIT-EE interface or ILC provides array
        // data in the target byte order. See issue #395.
        // The Jit calls this instead of getArrayInitializationData for a big-endian target: IL data is
        // little-endian, so the target gets a copy with the bytes of each element reversed.
        [UnmanagedCallersOnly]
        private static void* getArrayInitializationDataForElements(IntPtr thisHandle, CORINFO_FIELD_STRUCT_* field, uint size, uint elementSize)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            void* data = _this.getArrayInitializationData(field, size);
            if (data != null && _this.HandleToObject(field).GetTypicalFieldDefinition() is EcmaField ecmaField)
            {
                data = (void*)_this.ObjectToHandle(_this._compilation.NodeFactory.FieldRvaData(ecmaField, (int)elementSize));
            }
            return data;
        }

        [UnmanagedCallersOnly]
        public static CorInfoType getPrimitiveTypeForLlvmStruct(IntPtr thisHandle, CORINFO_CLASS_STRUCT_* structHnd,
                                                               CorInfoLlvmStructUse use, CorInfoType* fields)
        {
            var _this = GetThis(thisHandle);
            TypeDesc type = _this.HandleToObject(structHnd);
            CorInfoType GetScalarType() => LlvmMethodAbi.GetPrimitiveTypeForTrivialWasmStruct(type) is TypeDesc scalar
                ? _this.asCorInfoType(scalar) : CorInfoType.CORINFO_TYPE_UNDEF;

            if (use == CorInfoLlvmStructUse.CORINFO_LLVM_MANAGED)
            {
                return GetScalarType();
            }

            static CorInfoType ToCorInfoType(LlvmValueType value) => value switch
            {
                LlvmValueType.Void => CorInfoType.CORINFO_TYPE_UNDEF,
                LlvmValueType.I8 => CorInfoType.CORINFO_TYPE_UBYTE,
                LlvmValueType.I16 => CorInfoType.CORINFO_TYPE_USHORT,
                LlvmValueType.I32 => CorInfoType.CORINFO_TYPE_UINT,
                LlvmValueType.I64 => CorInfoType.CORINFO_TYPE_ULONG,
                LlvmValueType.Float => CorInfoType.CORINFO_TYPE_FLOAT,
                LlvmValueType.Double => CorInfoType.CORINFO_TYPE_DOUBLE,
                LlvmValueType.Ptr => CorInfoType.CORINFO_TYPE_PTR,
                LlvmValueType.I128 => (CorInfoType)CorInfoLlvmStructField.CORINFO_LLVM_FIELD_I128,
                _ => CorInfoType.CORINFO_TYPE_VALUECLASS
            };

            bool isReturn = use is CorInfoLlvmStructUse.CORINFO_LLVM_NATIVE_RETURN or CorInfoLlvmStructUse.CORINFO_LLVM_VECTORCALL_RETURN;
            bool vectorCall = use is CorInfoLlvmStructUse.CORINFO_LLVM_VECTORCALL_ARG or CorInfoLlvmStructUse.CORINFO_LLVM_VECTORCALL_RETURN;
            LlvmValueType nativeType = ((CompilerTypeSystemContext)type.Context).LlvmStructClassifier.ClassifyNativeStruct(type, isReturn, vectorCall);
            if (nativeType == LlvmValueType.I128)
            {
                // NAOT-LLVM: an aggregate whose only field is an LLVM i128.
                if (fields != null)
                {
                    fields[0] = ToCorInfoType(nativeType);
                }
                return CorInfoType.CORINFO_TYPE_VALUECLASS;
            }

            // The WASM C ABI passes the other structs like the managed one.
            if (type.Context.Target.IsWasm)
            {
                return GetScalarType();
            }

            if (fields != null)
            {
                ReadOnlySpan<LlvmValueType> elements = LlvmAbi.GetStructFields(nativeType);
                Debug.Assert(elements.Length <= 4);
                for (int i = 0; i < elements.Length; i++)
                {
                    fields[i] = ToCorInfoType(elements[i]);
                }
            }
            return ToCorInfoType(nativeType);
        }

        [UnmanagedCallersOnly]
        public static byte* getAlternativeFunctionName(IntPtr thisHandle, int* isExported)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            IMethodNode methodNode = _this._methodCodeNode;
            RyuJitCompilation compilation = _this._compilation;

            Utf8String alternativeName = compilation.NodeFactory.GetSymbolAlternateName(methodNode, out bool hidden);
            *isExported = !alternativeName.IsNull && !hidden && methodNode.Method.IsUnmanagedCallersOnly ? 1 : 0;
            return !alternativeName.IsNull ? (byte*)_this.GetPin(AppendNullByte(alternativeName.AsSpan())) : null;
        }

        [UnmanagedCallersOnly]
        public static int getExternalMethodAddress(
            IntPtr thisHandle, CORINFO_METHOD_STRUCT_* methodHandle, CORINFO_CONST_LOOKUP* pLookup)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            MethodDesc method = _this.HandleToObject(methodHandle);
            ISymbolNode cellNode = _this._compilation.GetExternalMethodCell(method, out bool isHostImport);
            *pLookup = _this.CreateConstLookupToSymbol(cellNode);
            return isHostImport ? 1 : 0;
        }

        [UnmanagedCallersOnly]
        private static void* getSingleThreadedCompilationContext(IntPtr thisHandle)
        {
            return GetThis(thisHandle)._pNativeContext;
        }

        [UnmanagedCallersOnly]
        private static CorInfoLlvmEHModel getExceptionHandlingModel(IntPtr thisHandle)
        {
            return GetThis(thisHandle)._compilation.GetLlvmExceptionHandlingModel();
        }

        [UnmanagedCallersOnly]
        private static IntPtr getExceptionThrownVariable(IntPtr thisHandle)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            ISymbolNode node = _this._compilation.NodeFactory.ExternDataSymbol(new Utf8String("RhpExceptionThrown"));
            return _this.ObjectToHandle(node);
        }

        [UnmanagedCallersOnly]
        private static CorInfoLlvmVirtualUnwindModel getVirtualUnwindModel(IntPtr thisHandle)
        {
            return GetThis(thisHandle).GetVirtualUnwindModelImpl();
        }

        private CorInfoLlvmVirtualUnwindModel GetVirtualUnwindModelImpl()
        {
            // Note how we are converting between two **different** notions of a virtual unwinding model.
            // One ("LlvmMethodLevelVirtualUnwindModel") is method-granular, suitable for stack traces,
            // another ("CorInfoLlvmVirtualUnwindModel") is EH-method-granular, suitable for exceptions.
            CompilerTypeSystemContext context = _compilation.TypeSystemContext;
            return context.LlvmMethodLevelVirtualUnwindModel == LlvmMethodLevelVirtualUnwindModel.Precise
                ? CorInfoLlvmVirtualUnwindModel.CILVUM_Precise
                : CorInfoLlvmVirtualUnwindModel.CILVUM_Sparse;
        }

        public struct CORINFO_LLVM_EH_CLAUSE
        {
            public CORINFO_EH_CLAUSE_FLAGS Flags;
            public uint EnclosingIndex;
            public mdToken ClauseTypeToken;
            public uint FilterIndex;
        }

        private ObjectData GetLlvmEHInfo(CORINFO_LLVM_EH_CLAUSE* pClauses, int count, out int symbolDefOffset)
        {
            if (count == 0)
            {
                symbolDefOffset = 0;
                return null;
            }

            uint maxEclosingIndex = 0;
            for (int i = 0; i < count; i++)
            {
                maxEclosingIndex = Math.Max(pClauses[i].EnclosingIndex, maxEclosingIndex);
            }

            const int MetadataLargeFormat = 1;
            const int MetadataFilter = 1 << 1;
            const int MetadataShift = 2;

            NodeFactory factory = _compilation.NodeFactory;
            Utf8StringBuilder sb = new();
            ObjectDataBuilder builder = new(factory, relocsOnly: true);
            // The 3DS loader can only relocate words. A five-byte stride
            // would misalign the next clause even with an aligned first pointer.
            bool isLargeFormat = maxEclosingIndex > (byte.MaxValue >> MetadataShift) ||
                                 (factory.TypeSystemContext.LlvmAlignUnwindPointers && (count > 1 ||
                                  factory.MetadataManager.HasStackTraceIpWithPreciseVirtualUnwind((ILlvmMethodCodeNode)_methodCodeNode)));

            if (factory.TypeSystemContext.LlvmMethodLevelVirtualUnwindModel == LlvmMethodLevelVirtualUnwindModel.Native &&
                factory.Target.OperatingSystem == TargetOS.Browser)
            {
                // EH info is prefixed by the (unbiased) stack trace IP.
                builder.EmitReloc(_methodCodeNode, RelocType.R_WASM_FUNCTION_INDEX_I32);
            }
            symbolDefOffset = builder.CountBytes;

            MethodIL methodIL = (MethodIL)HandleToObject((void*)_methodScope); // Assumes no inlining of EH.
            for (int i = 0; i < count; i++)
            {
                CORINFO_LLVM_EH_CLAUSE* pClause = &pClauses[i];
                uint metadata = pClause->EnclosingIndex << MetadataShift;
                if ((pClause->Flags & CORINFO_EH_CLAUSE_FLAGS.CORINFO_EH_CLAUSE_FILTER) != 0)
                {
                    metadata |= MetadataFilter;
                }

                if (isLargeFormat)
                {
                    if (i == 0)
                    {
                        metadata |= MetadataLargeFormat;
                    }

                    // Note how this is little endian, so the format metadata will always be in the first byte.
                    builder.EmitUInt(metadata);
                }
                else
                {
                    Debug.Assert((byte)metadata == metadata);
                    builder.EmitByte((byte)metadata);
                }

                ISymbolNode symbol;
                if ((pClause->Flags & CORINFO_EH_CLAUSE_FLAGS.CORINFO_EH_CLAUSE_FILTER) != 0)
                {
                    GetMangledFilterFuncletName(sb, pClause->FilterIndex);
                    Utf8String filterName = sb.ToUtf8String();
                    symbol = new ExternFunctionSymbolNode(filterName, null, false, false, false, new Internal.IL.LinkageMetadata(filterName));

                    // The Jit defines filters as "(shadow stack, original shadow stack, exception) -> result".
                    factory.ExternFunctionSignatures.Add(filterName,
                        new LlvmFunctionType(LlvmValueType.I32, [LlvmValueType.Ptr, LlvmValueType.Ptr, LlvmValueType.Ptr]));
                }
                else
                {
                    TypeDesc type = (TypeDesc)methodIL.GetObject((int)pClause->ClauseTypeToken);
                    symbol = _compilation.NecessaryTypeSymbolIfPossible(type);
                }

                builder.EmitPointerReloc(symbol);
            }

            return builder.ToObjectData();
        }

        [UnmanagedCallersOnly]
        private static IntPtr getSparseVirtualUnwindInfo(IntPtr thisHandle, CORINFO_LLVM_EH_CLAUSE* pClauses, int count)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Debug.Assert(_this.GetVirtualUnwindModelImpl() == CorInfoLlvmVirtualUnwindModel.CILVUM_Sparse);

            Debug.Assert(count != 0);
            ObjectData ehInfo = _this.GetLlvmEHInfo(pClauses, count, out int symbolDefOffset);
            ILlvmMethodCodeNode methodNode = (ILlvmMethodCodeNode)_this._methodCodeNode;
            ISymbolNode ehInfoNode = new MethodExceptionHandlingInfoNode(methodNode.Method, ehInfo, symbolDefOffset);

            return _this.ObjectToHandle(ehInfoNode);
        }

        [UnmanagedCallersOnly]
        private static IntPtr getPreciseVirtualUnwindInfo(IntPtr thisHandle, uint* pAbsoluteValue, uint shadowFrameSize, CORINFO_LLVM_EH_CLAUSE* pClauses, int clauseCount, byte* gcMap)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Debug.Assert(_this.GetVirtualUnwindModelImpl() == CorInfoLlvmVirtualUnwindModel.CILVUM_Precise);

            ILlvmMethodCodeNode methodNode = (ILlvmMethodCodeNode)_this._methodCodeNode;
            ObjectData ehInfo = _this.GetLlvmEHInfo(pClauses, clauseCount, out int symbolDefOffset);
            Debug.Assert(symbolDefOffset == 0); // The unwind info format can't handle non-zero offsets.
            LlvmStackTraceCallSites callSites = _this._stackTraceCallSites?.MethodNode == methodNode ? _this._stackTraceCallSites : null;
            LlvmMethodPreciseVirtualUnwindInfoNode unwindInfo = LlvmMethodPreciseVirtualUnwindInfoNode.Create(
                _this._compilation.NodeFactory, methodNode, shadowFrameSize, ehInfo, callSites, gcMap, out *pAbsoluteValue);
            if (unwindInfo != null)
            {
                methodNode.InitializePreciseVirtualUnwindInfo(unwindInfo);
                return _this.ObjectToHandle(unwindInfo);
            }

            Debug.Assert(*pAbsoluteValue != 0);
            return 0;
        }

        [UnmanagedCallersOnly]
        private static int isVirtualUnwindFrameVisible(IntPtr thisHandle)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            MetadataManager mdManager = _this._compilation.NodeFactory.MetadataManager;
            bool isVisible = mdManager.HasStackTraceIpWithPreciseVirtualUnwind((ILlvmMethodCodeNode)_this._methodCodeNode);
            return isVisible ? 1 : 0;
        }

        [UnmanagedCallersOnly]
        private static int isStackTraceCallSiteTrackingEnabled(IntPtr thisHandle)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Debug.Assert(_this.GetVirtualUnwindModelImpl() == CorInfoLlvmVirtualUnwindModel.CILVUM_Precise);

            // Line numbers in stack traces need the frame to record where in the method it is.
            ILlvmMethodCodeNode methodNode = (ILlvmMethodCodeNode)_this._methodCodeNode;
            MetadataManager mdManager = _this._compilation.NodeFactory.MetadataManager;
            _this._stackTraceCallSites = mdManager.HasStackTraceLineNumbersWithPreciseVirtualUnwind(methodNode)
                ? LlvmStackTraceCallSites.Create(methodNode, _this._debugInfo)
                : null;

            return _this._stackTraceCallSites != null ? 1 : 0;
        }

        [UnmanagedCallersOnly]
        private static uint getStackTraceCallSiteIndex(IntPtr thisHandle, uint ilOffset)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Debug.Assert(_this._stackTraceCallSites?.MethodNode == _this._methodCodeNode);

            return (uint)_this._stackTraceCallSites.GetCallSiteIndex((int)ilOffset);
        }

        [UnmanagedCallersOnly]
        private static IntPtr getStackTraceIpForCallSite(IntPtr thisHandle, uint callSiteIndex, uint* pOffset)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            Debug.Assert(_this.GetVirtualUnwindModelImpl() == CorInfoLlvmVirtualUnwindModel.CILVUM_Precise);

            // The stack trace IP of a frame at an unknown call site is the address of its method's unwind info, while
            // that of a frame at a known call site is the address of the call site's entry in the table of call sites
            // (see "LlvmStackTraceCallSites"). Hidden frames do not have stack trace IPs.
            *pOffset = 0;
            ILlvmMethodCodeNode methodNode = (ILlvmMethodCodeNode)_this._methodCodeNode;
            LlvmMethodPreciseVirtualUnwindInfoNode unwindInfo = methodNode.PreciseVirtualUnwindInfo;
            MetadataManager mdManager = _this._compilation.NodeFactory.MetadataManager;
            if (unwindInfo == null || !mdManager.HasStackTraceIpWithPreciseVirtualUnwind(methodNode))
            {
                return 0;
            }

            if (callSiteIndex == 0)
            {
                return _this.ObjectToHandle(unwindInfo);
            }

            Debug.Assert(unwindInfo.CallSites == _this._stackTraceCallSites && callSiteIndex <= unwindInfo.CallSiteCount);
            *pOffset = (callSiteIndex - 1) * (uint)_this._compilation.NodeFactory.Target.PointerSize;
            return _this.ObjectToHandle(unwindInfo.CallSiteTable);
        }

        public struct CORINFO_LLVM_JIT_TEST_INFO
        {
            public byte* ExpectedLssaAllocation;
        }

        [UnmanagedCallersOnly]
        private static void getJitTestInfo(IntPtr thisHandle, CorInfoLlvmJitTestKind kind, CORINFO_LLVM_JIT_TEST_INFO* pInfo)
        {
            *pInfo = default;

            CorInfoImpl _this = GetThis(thisHandle);
            if (_this._isFallbackBodyCompilation)
            {
                // The tests indicate failure by throwing BADCODE. Don't attempt to test anything "on the way out".
                return;
            }

            if ((kind & CorInfoLlvmJitTestKind.CORINFO_LLVM_JIT_TEST_LSSA) != 0)
            {
                string expectedAllocation = null;
                if (_this._methodCodeNode.Method is EcmaMethod ecmaMethod &&
                    ecmaMethod.GetDecodedCustomAttribute("System.Runtime.JitTesting", "LSSATestAttribute") is { } attribute)
                {
                    expectedAllocation = (string)attribute.FixedArguments[0].Value;

                    // The precise virtual unwind frame has to stay live wherever the method may throw, which can
                    // change the allocation. Tests where it does give the precise allocation separately.
                    // NAOT-LLVM: code that polls for a GC in loops also polls on entry to some methods, which spills
                    // the arguments live across the poll. Tests where it does give that allocation separately.
                    string preciseAllocation = null;
                    string gcPollAllocation = null;
                    foreach (var namedArgument in attribute.NamedArguments)
                    {
                        if (namedArgument.Name == "PreciseVirtualUnwindAllocation")
                        {
                            preciseAllocation = (string)namedArgument.Value;
                        }
                        else if (namedArgument.Name == "GcPollAllocation")
                        {
                            gcPollAllocation = (string)namedArgument.Value;
                        }
                    }

                    if (gcPollAllocation != null && JitConfigProvider.Instance.GetIntConfigValue("JitGcPollLoops", 0) != 0)
                    {
                        expectedAllocation = gcPollAllocation;
                    }
                    else if (preciseAllocation != null && _this.GetVirtualUnwindModelImpl() == CorInfoLlvmVirtualUnwindModel.CILVUM_Precise)
                    {
                        expectedAllocation = preciseAllocation;
                    }

                    pInfo->ExpectedLssaAllocation = (byte*)_this.GetPin(StringToUTF8(expectedAllocation));
                }
            }
        }

        public struct TypeDescriptor
        {
            public uint Size;
            public uint ElementCount;
            public uint FieldCount;
            public CORINFO_FIELD_STRUCT_** Fields; // array of CORINFO_FIELD_STRUCT_*
            public uint HasSignificantPadding; // Change to a uint flags if we need more bools
        }

        [UnmanagedCallersOnly]
        public static void getTypeDescriptor(IntPtr thisHandle, CORINFO_CLASS_STRUCT_* inputType, TypeDescriptor* pTypeDescriptor)
        {
            CorInfoImpl _this = GetThis(thisHandle);
            DefType type = (DefType)_this.HandleToObject(inputType);

            uint fieldCount = 0;
            foreach (FieldDesc field in type.GetFields())
            {
                if (!field.IsStatic)
                {
                    fieldCount++;
                }
            }

            CORINFO_FIELD_STRUCT_*[] fields = new CORINFO_FIELD_STRUCT_*[fieldCount];

            fieldCount = 0;
            foreach (FieldDesc field in type.GetFields())
            {
                if (!field.IsStatic)
                {
                    fields[fieldCount] = _this.ObjectToHandle(field);
                    fieldCount++;
                }
            }

            bool hasSignificantPadding = false;
            if (type is EcmaType ecmaType)
            {
                hasSignificantPadding = ecmaType.IsExplicitLayout || (ecmaType.IsSequentialLayout && ecmaType.GetClassLayout().Size != 0);
            };

            pTypeDescriptor->Size = (uint)(type.IsValueType ? type.InstanceFieldSize : type.InstanceByteCount).AsInt;
            if (type is MetadataType { IsInlineArray: true })
            {
                int elementSize = _this.HandleToObject(fields[0]).FieldType.GetElementSize().AsInt;
                pTypeDescriptor->ElementCount = pTypeDescriptor->Size / (uint)elementSize;
            }
            else
            {
                pTypeDescriptor->ElementCount = 0;
            }
            pTypeDescriptor->FieldCount = fieldCount;
            pTypeDescriptor->Fields = (CORINFO_FIELD_STRUCT_**)_this.GetPin(fields);
            pTypeDescriptor->HasSignificantPadding = hasSignificantPadding ? 1u : 0u;
        }

        [UnmanagedCallersOnly]
        private static void getDebugInfoForCurrentMethod(IntPtr thisHandle, CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo)
        {
            GetThis(thisHandle).GetDebugInfoForCurrentMethod(pInfo);
        }

        [UnmanagedCallersOnly]
        private static void getDebugInfoForInlinee(IntPtr thisHandle, CORINFO_METHOD_STRUCT_* inlinee, CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo)
        {
            GetThis(thisHandle).GetDebugInfoForInlinee(inlinee, pInfo);
        }

        [DllImport(JitLibrary)]
        private static extern int registerLlvmCallbacks(void** jitImports, void** jitExports);

        // Called once per process, by "JitConfigProvider.Initialize", before any method is compiled. The Jit
        // keeps the first set of callbacks, which the compilation threads then read without synchronization.
        private static void JitInitializeLlvm()
        {
            Debug.Assert(s_jitExports[(int)CorJitApiId.CJAI_Count] == null, "The LLVM Jit interface is already initialized");

            void** jitImports = stackalloc void*[(int)EEApiId.EEAI_Count + 1];
            jitImports[(int)EEApiId.EEAI_GetMangledMethodName] = (delegate* unmanaged<IntPtr, CORINFO_METHOD_STRUCT_*, byte*>)&getMangledMethodName;
            jitImports[(int)EEApiId.EEAI_GetMangledSymbolName] = (delegate* unmanaged<IntPtr, void*, byte*>)&getMangledSymbolName;
            jitImports[(int)EEApiId.EEAI_GetMangledFilterFuncletName] = (delegate* unmanaged<IntPtr, uint, byte*>)&getMangledFilterFuncletName;
            jitImports[(int)EEApiId.EEAI_GetSignatureForMethodSymbol] = (delegate* unmanaged<IntPtr, void*, CORINFO_SIG_INFO*, int>)&getSignatureForMethodSymbol;
            jitImports[(int)EEApiId.EEAI_AddCodeReloc] = (delegate* unmanaged<IntPtr, void*, void>)&addCodeReloc;
            jitImports[(int)EEApiId.EEAI_GetPrimitiveTypeForLlvmStruct] = (delegate* unmanaged<IntPtr, CORINFO_CLASS_STRUCT_*, CorInfoLlvmStructUse, CorInfoType*, CorInfoType>)&getPrimitiveTypeForLlvmStruct;
            jitImports[(int)EEApiId.EEAI_GetTypeDescriptor] = (delegate* unmanaged<IntPtr, CORINFO_CLASS_STRUCT_*, TypeDescriptor*, void>)&getTypeDescriptor;
            jitImports[(int)EEApiId.EEAI_GetAlternativeFunctionName] = (delegate* unmanaged<IntPtr, int*, byte*>)&getAlternativeFunctionName;
            jitImports[(int)EEApiId.EEAI_GetExternalMethodAddress] = (delegate* unmanaged<IntPtr, CORINFO_METHOD_STRUCT_*, CORINFO_CONST_LOOKUP*, int>)&getExternalMethodAddress;
            jitImports[(int)EEApiId.EEAI_GetDebugInfoForCurrentMethod] = (delegate* unmanaged<IntPtr, CORINFO_LLVM_METHOD_DEBUG_INFO*, void>)&getDebugInfoForCurrentMethod;
            jitImports[(int)EEApiId.EEAI_GetDebugInfoForInlinee] = (delegate* unmanaged<IntPtr, CORINFO_METHOD_STRUCT_*, CORINFO_LLVM_METHOD_DEBUG_INFO*, void>)&getDebugInfoForInlinee;
            jitImports[(int)EEApiId.EEAI_GetSingleThreadedCompilationContext] = (delegate* unmanaged<IntPtr, void*>)&getSingleThreadedCompilationContext;
            jitImports[(int)EEApiId.EEAI_GetExceptionHandlingModel] = (delegate* unmanaged<IntPtr, CorInfoLlvmEHModel>)&getExceptionHandlingModel;
            jitImports[(int)EEApiId.EEAI_GetExceptionThrownVariable] = (delegate* unmanaged<IntPtr, IntPtr>)&getExceptionThrownVariable;
            jitImports[(int)EEApiId.EEAI_GetVirtualUnwindModel] = (delegate* unmanaged<IntPtr, CorInfoLlvmVirtualUnwindModel>)&getVirtualUnwindModel;
            jitImports[(int)EEApiId.EEAI_GetSparseVirtualUnwindInfo] = (delegate* unmanaged<IntPtr, CORINFO_LLVM_EH_CLAUSE*, int, IntPtr>)&getSparseVirtualUnwindInfo;
            jitImports[(int)EEApiId.EEAI_GetPreciseVirtualUnwindInfo] = (delegate* unmanaged<IntPtr, uint*, uint, CORINFO_LLVM_EH_CLAUSE*, int, byte*, IntPtr>)&getPreciseVirtualUnwindInfo;
            jitImports[(int)EEApiId.EEAI_IsVirtualUnwindFrameVisible] = (delegate* unmanaged<IntPtr, int>)&isVirtualUnwindFrameVisible;
            jitImports[(int)EEApiId.EEAI_IsStackTraceCallSiteTrackingEnabled] = (delegate* unmanaged<IntPtr, int>)&isStackTraceCallSiteTrackingEnabled;
            jitImports[(int)EEApiId.EEAI_GetStackTraceCallSiteIndex] = (delegate* unmanaged<IntPtr, uint, uint>)&getStackTraceCallSiteIndex;
            jitImports[(int)EEApiId.EEAI_GetStackTraceIpForCallSite] = (delegate* unmanaged<IntPtr, uint, uint*, IntPtr>)&getStackTraceIpForCallSite;
            jitImports[(int)EEApiId.EEAI_GetJitTestInfo] = (delegate* unmanaged<IntPtr, CorInfoLlvmJitTestKind, CORINFO_LLVM_JIT_TEST_INFO*, void>)&getJitTestInfo;
            jitImports[(int)EEApiId.EEAI_GetNativeCallInfo] = (delegate* unmanaged<IntPtr, CORINFO_METHOD_STRUCT_*, CORINFO_SIG_INFO*, int*, int>)&getNativeCallInfo;
            jitImports[(int)EEApiId.EEAI_GetSymbolOffset] = (delegate* unmanaged<IntPtr, void*, int>)&getSymbolOffset;
            jitImports[(int)EEApiId.EEAI_GetArrayInitializationData] = (delegate* unmanaged<IntPtr, CORINFO_FIELD_STRUCT_*, uint, uint, void*>)&getArrayInitializationDataForElements;
            jitImports[(int)EEApiId.EEAI_GetCompactAllocationSize] = (delegate* unmanaged<IntPtr, void*, int>)&getCompactAllocationSize;
            jitImports[(int)EEApiId.EEAI_Count] = (void*)0x1234;

#if DEBUG
            for (int i = 0; i < (int)EEApiId.EEAI_Count; i++)
            {
                Debug.Assert(jitImports[i] != null);
            }
#endif

            fixed (void** jitExports = s_jitExports)
            {
                // "registerLlvmCallbacks" returning zero means the Jit was built without LLVM support.
                if (registerLlvmCallbacks(jitImports, jitExports) != 0)
                {
                    Debug.Assert(jitExports[(int)CorJitApiId.CJAI_Count] == (void*)0x1234);
                    s_jitHasLlvmSupport = true;
                }
            }
        }

        internal void JitStartSingleThreadedCompilation(
            CorInfoLlvmSingleThreadedCompilationContextFlags flags, string outputFileName, string triple, string dataLayout,
            string targetCpu, string targetFeatures)
        {
            fixed (byte* pOutputFileName = StringToUTF8(outputFileName), pTriple = StringToUTF8(triple), pDataLayout = StringToUTF8(dataLayout),
                   pTargetCpu = targetCpu == null ? null : StringToUTF8(targetCpu), pTargetFeatures = targetFeatures == null ? null : StringToUTF8(targetFeatures))
            {
                var pExport = (delegate* unmanaged<CorInfoLlvmSingleThreadedCompilationContextFlags, byte*, byte*, byte*, byte*, byte*, void*>)
                    GetJitExport(CorJitApiId.CJAI_StartSingleThreadedCompilation);
                _pNativeContext = pExport(flags, pOutputFileName, pTriple, pDataLayout, pTargetCpu, pTargetFeatures);
            }
        }

        internal static void JitSelectManagedCallingConvention(IEnumerable<CorInfoImpl> modules, ReadOnlySpan<byte> methodNames)
        {
            IntPtr[] contexts = modules.Select(module => (IntPtr)module._pNativeContext).ToArray();
            fixed (IntPtr* pContexts = contexts)
            fixed (byte* pNames = methodNames)
            {
                var select = (delegate* unmanaged<IntPtr*, int, byte*, nuint, void>)GetJitExport(CorJitApiId.CJAI_SelectManagedCallingConvention);
                select(pContexts, contexts.Length, pNames, (nuint)methodNames.Length);
            }
        }

        internal void JitFinishSingleThreadedCompilation(string methodOrder = null)
        {
            const int ErrorBufferSize = 4096;
            byte* errorBuffer = stackalloc byte[ErrorBufferSize];
            errorBuffer[0] = 0;

            fixed (byte* pMethodOrder = methodOrder == null ? null : StringToUTF8(methodOrder))
            {
                var pExport = (delegate* unmanaged<void*, byte*, byte*, int, byte>)GetJitExport(CorJitApiId.CJAI_FinishSingleThreadedCompilation);
                if (pExport(_pNativeContext, pMethodOrder, errorBuffer, ErrorBufferSize) == 0)
                {
                    string message = Marshal.PtrToStringUTF8((IntPtr)errorBuffer);
                    throw new InternalCompilerErrorException(string.IsNullOrEmpty(message) ? "Failed to finish the LLVM module" : message);
                }
            }
        }

        internal static string JitGetDataLayout(string triple, string expectedTriple)
        {
            Span<byte> layout = stackalloc byte[512];
            fixed (byte* pTriple = StringToUTF8(triple), pExpected = StringToUTF8(expectedTriple), pLayout = layout)
            {
                var getLayout = (delegate* unmanaged<byte*, byte*, byte*, int, int>)GetJitExport(CorJitApiId.CJAI_GetDataLayout);
                int length = getLayout(pTriple, pExpected, pLayout, layout.Length);
                if (length <= 0)
                    throw new ArgumentException($"LLVM target '{triple}' is incompatible with '{expectedTriple}'.");
                return System.Text.Encoding.UTF8.GetString(layout[..length]);
            }
        }

        internal static void JitWriteBitcode(string path, ReadOnlySpan<byte> nullTerminatedIr, bool debugInfo)
        {
            Debug.Assert(nullTerminatedIr[^1] == 0);
            fixed (byte* pPath = StringToUTF8(path), pIr = nullTerminatedIr)
            {
                var write = (delegate* unmanaged<byte*, byte*, nuint, int, int>)GetJitExport(CorJitApiId.CJAI_WriteBitcode);
                if (write(pPath, pIr, (nuint)(nullTerminatedIr.Length - 1), debugInfo ? 1 : 0) == 0)
                    throw new IOException($"Failed to assemble LLVM bitcode for '{path}'.");
            }
        }

        internal CORINFO_LLVM_DEBUG_TYPE_HANDLE JitEmitDebugTypeInfo(CORINFO_LLVM_TYPE_DEBUG_INFO* pInfo)
        {
            void* pExport = GetJitExport(CorJitApiId.CJAI_EmitDebugTypeInfo);
            return ((delegate* unmanaged<void*, CORINFO_LLVM_TYPE_DEBUG_INFO*, CORINFO_LLVM_DEBUG_TYPE_HANDLE>)pExport)(_pNativeContext, pInfo);
        }

        internal CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE JitEmitDebugMethodDecl(CORINFO_LLVM_METHOD_DECL_DEBUG_INFO* pInfo)
        {
            void* pExport = GetJitExport(CorJitApiId.CJAI_EmitDebugMethodDecl);
            return ((delegate* unmanaged<void*, CORINFO_LLVM_METHOD_DECL_DEBUG_INFO*, CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE>)pExport)(_pNativeContext, pInfo);
        }

        // NAOT-LLVM: set when the Jit registered its exports. Otherwise (e. g. a "--jitpath" to a Jit without LLVM support) they are null.
        private static bool s_jitHasLlvmSupport;

        private static void* GetJitExport(CorJitApiId id)
        {
            if (!s_jitHasLlvmSupport)
            {
                throw new InvalidOperationException("The Jit was built without LLVM support. Use the Jit that ships with the NativeAOT-LLVM compiler, not a '--jitpath' to another one.");
            }

            return s_jitExports[(int)id];
        }
    }
}
