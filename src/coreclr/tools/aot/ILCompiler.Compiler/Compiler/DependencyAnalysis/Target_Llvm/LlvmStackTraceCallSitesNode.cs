// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysisFramework;

using Internal.IL;
using Internal.Text;
using Internal.TypeSystem;

namespace ILCompiler.DependencyAnalysis
{
    // With precise virtual unwinding, the "IP" of a frame is the address of its method's unwind info, which does not
    // say where in the method the frame is. To support line numbers in stack traces, the frames of methods with line
    // numbers record the index of the current "call site" (a distinct source line) in a dedicated slot, and the
    // runtime turns this index into an address in the table of call sites of this method. All the tables are emitted
    // into one blob, so the runtime can tell these "call site IPs" apart from the plain unwind info ones:
    //
    //  [unwind info of method 1] x call site count of method 1, [unwind info of method 2] x ..., ...
    //
    // The stack trace IP of call site K (K >= 1) of a method is the address of its K-1th table entry. Call site index
    // zero means "unknown", in which case the IP of the frame is the address of the unwind info. The line number
    // tables use the call site index as the "native offset".
    //
    public sealed class LlvmStackTraceCallSites
    {
        private readonly ILlvmMethodCodeNode _methodNode;
        private readonly int[] _sequencePointOffsets;
        private readonly (string Document, int LineNumber)[] _sequencePoints;
        private readonly Dictionary<(string Document, int LineNumber), int> _callSiteIndices = new();
        private readonly List<(string Document, int LineNumber)> _callSites = new();

        private LlvmStackTraceCallSites(ILlvmMethodCodeNode methodNode, int[] offsets, (string, int)[] sequencePoints)
        {
            _methodNode = methodNode;
            _sequencePointOffsets = offsets;
            _sequencePoints = sequencePoints;
        }

        public ILlvmMethodCodeNode MethodNode => _methodNode;
        public int Count => _callSites.Count;

        public static LlvmStackTraceCallSites Create(ILlvmMethodCodeNode methodNode, MethodDebugInformation debugInfo)
        {
            if (debugInfo == null)
            {
                return null;
            }

            List<ILSequencePoint> sequencePoints = new();
            try
            {
                foreach (ILSequencePoint sequencePoint in debugInfo.GetSequencePoints())
                {
                    if (sequencePoint.Document != null &&
                        sequencePoint.LineNumber != WellKnownLineNumber.DebuggerStepThrough &&
                        sequencePoint.LineNumber != WellKnownLineNumber.DebuggerStepIn)
                    {
                        sequencePoints.Add(sequencePoint);
                    }
                }
            }
            catch (BadImageFormatException)
            {
                // Roslyn had a bug where it was generating bad sequence points:
                // https://github.com/dotnet/roslyn/issues/20118. Do not crash the compiler.
                return null;
            }

            if (sequencePoints.Count == 0)
            {
                return null;
            }

            sequencePoints.Sort(static (x, y) => x.Offset.CompareTo(y.Offset));
            int[] offsets = new int[sequencePoints.Count];
            var points = new (string, int)[sequencePoints.Count];
            for (int i = 0; i < offsets.Length; i++)
            {
                offsets[i] = sequencePoints[i].Offset;
                points[i] = (sequencePoints[i].Document, sequencePoints[i].LineNumber);
            }

            return new LlvmStackTraceCallSites(methodNode, offsets, points);
        }

        public int GetCallSiteIndex(int ilOffset)
        {
            // Find the last sequence point at or before this IL offset.
            int index = Array.BinarySearch(_sequencePointOffsets, ilOffset);
            if (index < 0)
            {
                index = ~index - 1;
                if (index < 0)
                {
                    return 0;
                }
            }

            (string, int) sequencePoint = _sequencePoints[index];
            if (!_callSiteIndices.TryGetValue(sequencePoint, out int callSiteIndex))
            {
                _callSites.Add(sequencePoint);
                callSiteIndex = _callSites.Count;
                _callSiteIndices.Add(sequencePoint, callSiteIndex);
            }

            return callSiteIndex;
        }

        public IEnumerable<NativeSequencePoint> GetNativeSequencePoints()
        {
            // The "unknown" call site is attributed to the first line of the method.
            yield return new NativeSequencePoint(0, _sequencePoints[0].Document, _sequencePoints[0].LineNumber);

            for (int i = 0; i < _callSites.Count; i++)
            {
                yield return new NativeSequencePoint(i + 1, _callSites[i].Document, _callSites[i].LineNumber);
            }
        }
    }

    public sealed class LlvmStackTraceCallSiteTableNode(LlvmMethodPreciseVirtualUnwindInfoNode unwindInfo) : DependencyNodeCore<NodeFactory>, ISymbolDefinitionNode
    {
        private readonly LlvmMethodPreciseVirtualUnwindInfoNode _unwindInfo = unwindInfo;
        private int? _offset;

        int ISymbolNode.Offset => 0;
        int ISymbolDefinitionNode.Offset => _offset.Value;
        public bool RepresentsIndirectionCell => false;

        public override bool InterestingForDynamicDependencyAnalysis => false;
        public override bool HasDynamicDependencies => false;
        public override bool HasConditionalStaticDependencies => false;
        public override bool StaticDependenciesAreComputed => true;

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append("__stacktrace_call_sites_"u8);
            sb.Append(nameMangler.GetMangledMethodName(_unwindInfo.MethodNode.Method));
        }

        public void Emit(ref ObjectDataBuilder builder, int callSiteCount)
        {
            Debug.Assert(!_offset.HasValue);
            _offset = builder.CountBytes;
            builder.AddSymbol(this);
            for (int i = 0; i < callSiteCount; i++)
            {
                builder.EmitPointerReloc(_unwindInfo);
            }
        }

        public override void AddStaticDependencies(DependencySink sink, NodeFactory factory) { }
        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);
    }

    internal sealed class LlvmStackTraceCallSitesNode : ObjectNode, ISymbolDefinitionNode
    {
        public override bool IsShareable => false;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.ReadOnlyDataSection;

        public override bool StaticDependenciesAreComputed => true;
        public int Offset => 0;

        protected internal override int Phase => (int)ObjectNodePhase.Ordered;
        public override int ClassCode => (int)ObjectNodeOrder.LlvmStackTraceCallSitesNode;

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.CompilationUnitPrefix).Append("__StackTraceCallSites"u8);
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly)
        {
            if (relocsOnly)
            {
                return new ObjectData([], [], 1, [this]); // This is a summary node that has no dependencies of its own.
            }

            ObjectDataBuilder builder = new ObjectDataBuilder(factory, relocsOnly);
            builder.RequireInitialPointerAlignment();
            builder.AddSymbol(this);

            foreach (IMethodBodyNode methodNode in factory.MetadataManager.GetCompiledMethodBodies())
            {
                if (methodNode is ILlvmMethodCodeNode { PreciseVirtualUnwindInfo: { CallSiteTable: { } table } unwindInfo })
                {
                    table.Emit(ref builder, unwindInfo.CallSiteCount);
                }
            }

            return builder.ToObjectData();
        }
    }
}
