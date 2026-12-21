// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysisFramework;
using ObjectData = ILCompiler.DependencyAnalysis.ObjectNode.ObjectData;

using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler.DependencyAnalysis
{
    internal sealed class LlvmPreciseVirtualUnwindInfoNode : ObjectNode, ISymbolDefinitionNode
    {
        private int? _size;

        public override bool IsShareable => false;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.ReadOnlyDataSection;

        public override bool StaticDependenciesAreComputed => true;
        public int Offset => 0;

        protected internal override int Phase => (int)ObjectNodePhase.Ordered;
        public override int ClassCode => (int)ObjectNodeOrder.LlvmPreciseVirtualUnwindInfoNode; // Must be after the stack trace mappings.

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.CompilationUnitPrefix).Append("__OutlinedPreciseVirtualUnwindInfoData"u8);
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly)
        {
            if (relocsOnly)
            {
                return new ObjectData([], [], 1, [this]); // This is a summary node that has no dependencies of its own.
            }

            ObjectDataBuilder builder = new ObjectDataBuilder(factory, relocsOnly);
            builder.AddSymbol(this);

            // Most of the unwind data is recorded "inline" in the stack trace info, to save size. Emit the rest.
            foreach (ILlvmMethodCodeNode methodNode in factory.MetadataManager.GetCompiledMethodBodies())
            {
                if (methodNode is not { PreciseVirtualUnwindInfo.Emitted: true })
                {
                    LlvmMethodPreciseVirtualUnwindInfoNode.Emit(methodNode, ref builder, factory);
                }
            }

            _size = builder.CountBytes;
            return builder.ToObjectData();
        }
    }

    public sealed class LlvmMethodPreciseVirtualUnwindInfoNode(
        ILlvmMethodCodeNode methodNode, uint shadowFrameSize, ObjectData ehInfo, bool hasStackTraceIp, LlvmStackTraceCallSites callSites = null, byte[] gcMap = null)
        : DependencyNodeCore<NodeFactory>, ISymbolDefinitionNode
    {
        private readonly ILlvmMethodCodeNode _methodNode = methodNode;
        private readonly uint _shadowFrameSize = shadowFrameSize;
        private readonly ObjectData _ehInfo = ehInfo;
        private readonly bool _hasStackTraceIp = hasStackTraceIp;
        private readonly LlvmStackTraceCallSites _callSites = callSites;
        private LlvmStackTraceCallSiteTableNode _callSiteTable;
        private int? _offset;

        public ILlvmMethodCodeNode MethodNode => _methodNode;

        // Call sites are recorded by codegen and so this must only be called once compilation is complete.
        public int CallSiteCount => _callSites?.Count ?? 0;
        public LlvmStackTraceCallSites CallSites => CallSiteCount != 0 ? _callSites : null;
        public LlvmStackTraceCallSiteTableNode CallSiteTable => CallSiteCount != 0 ? (_callSiteTable ??= new(this)) : null;

        private unsafe void EmitData(ref ObjectDataBuilder builder, NodeFactory factory)
        {
            Debug.Assert(!Emitted);

            const uint HasExtendedInfoFlag = 1 << 7;
            const uint HasFunctionPointerFlag = 1 << 6;
            const uint AllFlags = HasExtendedInfoFlag | HasFunctionPointerFlag;
            const uint SmallShadowFrameSizeInSlotsLimit = byte.MaxValue & ~AllFlags;
            const uint IsHiddenExtendedFlag = 1 << 7;
            const uint HasCallSitesExtendedFlag = 1 << 6;
            const uint AllExtendedFlags = IsHiddenExtendedFlag | HasCallSitesExtendedFlag;
            const uint SmallEHInfoSizeLimit = byte.MaxValue & ~AllExtendedFlags;

            bool alignPointers = factory.TypeSystemContext.LlvmAlignUnwindPointers;
            if (alignPointers && !_hasStackTraceIp && _ehInfo != null)
            {
                // Outlined records are addressed by symbol, so pad before the
                // symbol to preserve the runtime layout. Both headers occupy
                // one byte modulo four, including their optional uint extensions.
                Debug.Assert(!_hasStackTraceIp && CallSiteTable == null);
                builder.RequireInitialPointerAlignment();
                int firstPointer = builder.CountBytes + 2 + (gcMap?.Length ?? 0) + _ehInfo.Relocs[0].Offset;
                builder.EmitZeros((-firstPointer) & 3);
            }

            _offset = builder.CountBytes;
            if (_shadowFrameSize != 0)
            {
                builder.AddSymbol(this); // Only instances used for actual virtual unwinding define symbols.
            }

            Debug.Assert(_shadowFrameSize % builder.TargetPointerSize == 0);
            uint shadowFrameSizeInSlots = _shadowFrameSize / (uint)builder.TargetPointerSize;
            ObjectData ehInfo = _ehInfo;

            // At runtime, we may need to map from a function pointer to "the IP", i. e. the address of this unwind
            // info, as well as vice-versa:
            // 1. To construct the stack trace info from reflection data. Reflection tables are keyed on function
            //    pointers. This is the IP -> function pointer direction. Therefore, we store the function pointer
            //    for all methods that are part of the invoke map.
            // 2. To map a function pointer from a delegate to an IP, and then use that IP to construct stack trace
            //    info (DiagnosticMethodInfo.Create). This is the function pointer -> IP direction. The runtime will
            //    construct a reverse map for this (fairly uncommon) case.
            //
            bool needsCallableEntrypoint =
                _hasStackTraceIp && factory.MetadataManager.IsPossibleDelegateOrReflectionTarget(factory, _methodNode);
            // Native EventPipe samples need executable addresses for symbolication, including methods
            // that cannot be invoked through reflection and therefore have no unboxing stub.
            bool hasFunctionPointer = needsCallableEntrypoint || (_hasStackTraceIp && !factory.Target.IsWasm);

            // [small shadow frame size | flags] [large shadow frame size] [native GC map] [function pointer].
            uint smallShadowFrameSizeAndFlags = 0;
            if (hasFunctionPointer)
            {
                smallShadowFrameSizeAndFlags |= HasFunctionPointerFlag;
            }
            LlvmStackTraceCallSiteTableNode callSiteTable = CallSiteTable;
            Debug.Assert(callSiteTable == null || (_hasStackTraceIp && _shadowFrameSize != 0));
            bool hasExtendedInfo = ehInfo != null || !_hasStackTraceIp || callSiteTable != null;
            if (hasExtendedInfo)
            {
                smallShadowFrameSizeAndFlags |= HasExtendedInfoFlag;
            }
            // Inline stack trace records are consumed sequentially. Signal internal padding
            // with a bit that cannot occur in a 32-bit frame's pointer slot count.
            // Keep the compact encoding when the only pointer already falls on a word.
            bool padded = alignPointers && _hasStackTraceIp &&
                (hasExtendedInfo || ((builder.CountBytes + 1 + (gcMap?.Length ?? 0)) & 3) != 0);
            if (!padded && shadowFrameSizeInSlots < SmallShadowFrameSizeInSlotsLimit)
            {
                smallShadowFrameSizeAndFlags |= shadowFrameSizeInSlots;
            }
            else
            {
                smallShadowFrameSizeAndFlags |= SmallShadowFrameSizeInSlotsLimit;
            }
            Debug.Assert(smallShadowFrameSizeAndFlags == (byte)smallShadowFrameSizeAndFlags);
            builder.EmitByte((byte)smallShadowFrameSizeAndFlags);
            if (padded || shadowFrameSizeInSlots >= SmallShadowFrameSizeInSlotsLimit)
            {
                builder.EmitUInt(padded ? shadowFrameSizeInSlots | 0x80000000u : shadowFrameSizeInSlots);
            }
            if (gcMap != null)
            {
                Debug.Assert(!factory.Target.IsWasm && gcMap.Length == (shadowFrameSizeInSlots + 7) / 8);
                builder.EmitBytes(gcMap);
            }
            if (padded)
            {
                builder.PadAlignment(4);
            }
            if (hasFunctionPointer)
            {
                // For instance methods on value types, we want the unboxing stub as that's what reflection uses.
                // The delegate case ('2') may need to map back both entrypoints; that too requires access to
                // the unboxing version - we can map it to its target at runtime.
                MethodDesc method = _methodNode.Method;
                if (needsCallableEntrypoint && method.OwningType.IsValueType && !method.Signature.IsStatic)
                {
                    builder.EmitPointerReloc(factory.MethodEntrypoint(method, unboxingStub: true));
                }
                else
                {
                    builder.EmitPointerReloc(_methodNode);
                }
            }

            // [small EH info size | is hidden | has call sites] [large EH info size] [EH info] [call site table].
            if (hasExtendedInfo)
            {
                uint smallEHInfoSizeAndExtendedFlags = 0;
                if (!_hasStackTraceIp)
                {
                    smallEHInfoSizeAndExtendedFlags |= IsHiddenExtendedFlag;
                }
                if (callSiteTable != null)
                {
                    smallEHInfoSizeAndExtendedFlags |= HasCallSitesExtendedFlag;
                }
                uint ehInfoSize = ehInfo != null ? (uint)ehInfo.Data.Length : 0;
                if (ehInfoSize < SmallEHInfoSizeLimit)
                {
                    smallEHInfoSizeAndExtendedFlags |= ehInfoSize;
                }
                else
                {
                    smallEHInfoSizeAndExtendedFlags |= SmallEHInfoSizeLimit;
                }
                Debug.Assert(smallEHInfoSizeAndExtendedFlags == (byte)smallEHInfoSizeAndExtendedFlags);
                builder.EmitByte((byte)smallEHInfoSizeAndExtendedFlags);
                if (ehInfoSize >= SmallEHInfoSizeLimit)
                {
                    builder.EmitUInt(ehInfoSize);
                }
                if (padded)
                {
                    // Inline clauses use the wide format so a following call site pointer stays aligned.
                    builder.PadAlignment(4);
                }
                if (ehInfoSize != 0)
                {
                    Debug.Assert(ehInfo.DefinedSymbols.AsSpan().IsEmpty);
                    foreach (ref Relocation reloc in ehInfo.Relocs.AsSpan())
                    {
                        builder.AddReloc(new Relocation(reloc.RelocType, builder.CountBytes + reloc.Offset, reloc.Target));
                    }
                    builder.EmitBytes(ehInfo.Data);
                }
                if (callSiteTable != null)
                {
                    builder.EmitPointerReloc(callSiteTable);
                }
            }
        }

        public int Offset => _offset.Value;
        int ISymbolNode.Offset => 0; // References to this symbol are not relative to the defining node.
        public bool Emitted => _offset.HasValue;
        public bool RepresentsIndirectionCell => false;

        public override bool InterestingForDynamicDependencyAnalysis => false;
        public override bool HasDynamicDependencies => false;
        public override bool HasConditionalStaticDependencies => false;
        public override bool StaticDependenciesAreComputed => true;

        public override void AddStaticDependencies(DependencySink sink, NodeFactory factory)
        {
            if (_ehInfo != null)
            {
                foreach (Relocation reloc in _ehInfo.Relocs)
                {
                    sink.Add(reloc.Target, "Used by EH info");
                }
            }
        }

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append("__unwind_info_"u8);
            sb.Append(nameMangler.GetMangledMethodName(_methodNode.Method));
        }


        public static void Emit(ILlvmMethodCodeNode methodNode, ref ObjectDataBuilder builder, NodeFactory factory)
        {
            Debug.Assert(factory.MarkingComplete);
            LlvmMethodPreciseVirtualUnwindInfoNode unwindInfo = methodNode.PreciseVirtualUnwindInfo;
            if (unwindInfo == null && factory.MetadataManager.RequiresStackTraceIpWithPreciseVirtualUnwind(factory, methodNode))
            {
                unwindInfo = new LlvmMethodPreciseVirtualUnwindInfoNode(methodNode, 0, null, hasStackTraceIp: true);
                methodNode.InitializePreciseVirtualUnwindInfo(unwindInfo);
            }

            unwindInfo?.EmitData(ref builder, factory);
        }

        public static uint GetUnwindInfoViaAbsoluteValueLimit(CompilerTypeSystemContext context)
        {
            // So that it cannot overlap with any valid pointers: below the lowest data address of a WASM module,
            // or within the null page area that operating systems never map (64K on Windows, at least 4K elsewhere).
            if (context.Target.IsWasm)
            {
                return context.WasmGlobalBase;
            }

            return context.Target.IsWindows ? 64 * 1024u : 4 * 1024u;
        }

        public static unsafe LlvmMethodPreciseVirtualUnwindInfoNode Create(
            NodeFactory factory, ILlvmMethodCodeNode methodNode, uint shadowStackSize, ObjectData ehInfo, LlvmStackTraceCallSites callSites, byte* gcMap, out uint absoluteValue)
        {
            // In the precise virtual unwinding model, we don't have anything meaningful (for symbolication) to display
            // in case the stack trace metadata is missing. We also don't want to add precise virtual unwind frames to
            // methods that won't have the aforementioned metadata if we can avoid doing so (an otherwise empty shadow
            // frame). Combined with the fact we don't want the behavior to vary with optimization level, this implies
            // **always** hiding methods without stack trace metadata from the stack trace APIs, which is why we encode
            // visibility into the unwind info.
            bool hasStackTraceIp = factory.MetadataManager.HasStackTraceIpWithPreciseVirtualUnwind(methodNode);
            Debug.Assert(callSites == null || hasStackTraceIp);
            uint shadowStackSizeInSlots = shadowStackSize / (uint)factory.Target.PointerSize;
            Debug.Assert(factory.Target.IsWasm == (gcMap == null));
            ReadOnlySpan<byte> map = gcMap == null ? default : new(gcMap, (int)((shadowStackSizeInSlots + 7) / 8));
            if (!hasStackTraceIp && ehInfo == null && !map.ContainsAnyExcept((byte)0))
            {
                // Only a hidden frame without EH or GC roots can be encoded as just its size.
                if (shadowStackSizeInSlots < GetUnwindInfoViaAbsoluteValueLimit(factory.TypeSystemContext))
                {
                    absoluteValue = shadowStackSizeInSlots;
                    return null;
                }
            }

            absoluteValue = 0;
            return new LlvmMethodPreciseVirtualUnwindInfoNode(methodNode, shadowStackSize, ehInfo, hasStackTraceIp, callSites, map.IsEmpty ? null : map.ToArray());
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);
    }
}
