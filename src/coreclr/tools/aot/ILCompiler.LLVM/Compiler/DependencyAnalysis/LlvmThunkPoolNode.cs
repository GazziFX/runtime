// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;

using Internal.Text;
using Internal.TypeSystem;

//
// On other targets, the runtime maps thunks from a template at run time (see "ThunkPool.cs"). Each thunk loads
// its own context and jumps to a common stub, which is signature-agnostic. WASM can do neither: code cannot be
// created at run time, and the caller and callee signatures must match. We therefore compile the thunks ahead
// of time, in fixed-size pools. A pool belongs to one thunk target - a method that reads its context with
// "RhGetCurrentThunkContext" - and its thunks have the signature of the target. Thunk N loads the context from
// slot N of its pool, stores it with "RhpSetThunkContext" and calls the target, forwarding all its arguments.
// The runtime (see "ThunkPool.Wasm.cs") finds the pools through the "BlobIdLlvmThunkPools" blob and hands out
// the slots.
//
// The thunk targets are the reverse delegate marshalling stubs ("Marshal.GetFunctionPointerForDelegate") and the
// instantiating stubs of shared default interface methods on IDynamicInterfaceCastable implementations, which
// get their generic context from the runtime.
//
// The pool layout (keep in sync with "ThunkPool.Wasm.cs"):
//   nint Target;           // The function pointer of the target.
//   nint Count;            // The number of thunks in the pool.
//   nint Thunks[Count];    // The function pointers of the thunks.
//   nint Contexts[Count];  // The context slots, written at run time.
//
namespace ILCompiler.DependencyAnalysis
{
    internal sealed class LlvmThunkPoolNode : ObjectNode, ISymbolDefinitionNode
    {
        // Pools cannot grow at run time; allocating a thunk from an exhausted pool throws. The size is set with the
        // "LlvmThunkPoolSize" code generation option ("IlcLlvmThunkPoolSize" in MSBuild).
        public const int DefaultThunkCount = 32;
        private const int HeaderSlotCount = 2;

        private readonly MethodDesc _target;
        private readonly LlvmThunkNode[] _thunks;

        public LlvmThunkPoolNode(MethodDesc target, int thunkCount)
        {
            _target = target;
            _thunks = new LlvmThunkNode[thunkCount];
            for (int i = 0; i < _thunks.Length; i++)
            {
                _thunks[i] = new LlvmThunkNode(this, i);
            }
        }

        public MethodDesc Target => _target;
        public int ThunkCount => _thunks.Length;

        public int Offset => 0;
        public override bool IsShareable => false;
        public override bool StaticDependenciesAreComputed => true;
        public override int ClassCode => 1218417351;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.DataSection;

        public int GetContextSlotOffset(NodeFactory factory, int index) =>
            (HeaderSlotCount + ThunkCount + index) * factory.Target.PointerSize;

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.CompilationUnitPrefix).Append("__LlvmThunkPool_"u8).Append(nameMangler.GetMangledMethodName(_target));
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly)
        {
            ObjectDataBuilder builder = new ObjectDataBuilder(factory, relocsOnly);
            builder.RequireInitialAlignment(factory.Target.PointerSize);
            builder.AddSymbol(this);

            builder.EmitPointerReloc(GetTargetNode(factory));
            builder.EmitNaturalInt(ThunkCount);
            foreach (LlvmThunkNode thunk in _thunks)
            {
                builder.EmitPointerReloc(thunk);
            }
            builder.EmitZeros(ThunkCount * factory.Target.PointerSize);

            Debug.Assert(relocsOnly || builder.CountBytes == GetContextSlotOffset(factory, ThunkCount));
            return builder.ToObjectData();
        }

        public IMethodNode GetTargetNode(NodeFactory factory) => factory.MethodEntrypoint(_target);

        public override int CompareToImpl(ISortableNode other, CompilerComparer comparer)
        {
            return comparer.Compare(_target, ((LlvmThunkPoolNode)other)._target);
        }
    }

    internal sealed class LlvmThunkNode : ObjectNode, ISymbolDefinitionNode, IWasmFunctionNode, ILlvmFunctionNode, ILlvmIrFunctionNode
    {
        private readonly LlvmThunkPoolNode _pool;
        private readonly int _index;

        public LlvmThunkNode(LlvmThunkPoolNode pool, int index)
        {
            _pool = pool;
            _index = index;
        }

        public int Offset => 0;
        public override bool IsShareable => false;
        public override bool StaticDependenciesAreComputed => true;
        public override int ClassCode => -1704394931;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.TextSection;

        public WasmFunctionType GetWasmFunctionType(NodeFactory factory)
        {
            MethodDesc target = _pool.Target;
            return LlvmMethodAbi.GetWasmFunctionType(target, target.IsUnmanagedCallersOnly ? LlvmFunctionAbiOptions.IsNative : 0);
        }

        public void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.CompilationUnitPrefix).Append("__WasmThunk_"u8).Append(_index.ToStringInvariant()).Append("_"u8);
            sb.Append(nameMangler.GetMangledMethodName(_pool.Target));
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        // NAOT-LLVM: the type of the thunk in LLVM IR, which is that of its target.
        public LlvmFunctionType GetLlvmFunctionType(NodeFactory factory) => LlvmAbi.GetFunctionType(factory, _pool.Target);

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly)
        {
            // NAOT-LLVM: on the other LLVM targets, the object writer emits the thunk as LLVM IR ("EmitLlvmIr").
            // Here, we only compute its dependencies.
            if (!factory.Target.IsWasm)
            {
                LlvmIrEmitter llvmEmitter = new LlvmIrEmitter(factory, relocsOnly);
                EmitThunk(factory, ref llvmEmitter, argCount: 0, relocsOnly: true);
                llvmEmitter.Builder.AddSymbol(this);
                return llvmEmitter.Builder.ToObjectData();
            }

            LlvmWasmEmitter encoder = new LlvmWasmEmitter(factory, relocsOnly);
            EmitThunk(factory, ref encoder, GetWasmFunctionType(factory).Parameters.Length, relocsOnly);
            encoder.Builder.AddSymbol(this);
            return encoder.Builder.ToObjectData();
        }

        public void EmitLlvmIr(NodeFactory factory, ref LlvmIrEmitter encoder) =>
            EmitThunk(factory, ref encoder, GetLlvmFunctionType(factory).Parameters.Length, relocsOnly: false);

        private void EmitThunk<TEmitter>(NodeFactory factory, ref TEmitter encoder, int argCount, bool relocsOnly) where TEmitter : IStubEmitter
        {
            IMethodNode target = _pool.GetTargetNode(factory);
            ISymbolNode setThunkContext = ((LLVMCodegenNodeFactory)factory).WasmSetThunkContextHelper;

            if (relocsOnly)
            {
                encoder.EmitPointerReloc(target);
                encoder.EmitPointerReloc(setThunkContext);
                return;
            }

            encoder.DefineNaturalLocals(0);

            // RhpSetThunkContext(Contexts[index]).
            encoder.EmitNaturalConst(_pool, _pool.GetContextSlotOffset(factory, _index));
            encoder.EmitLoadNatural();
            encoder.EmitCall(setThunkContext);

            // return Target(<all arguments>).
            for (uint argIndex = 0; argIndex < argCount; argIndex++)
            {
                encoder.EmitLocalGet(argIndex);
            }
            encoder.EmitCall(target);
            encoder.EmitEnd();
        }

        public override int CompareToImpl(ISortableNode other, CompilerComparer comparer)
        {
            LlvmThunkNode otherThunk = (LlvmThunkNode)other;
            int result = comparer.Compare(_pool.Target, otherThunk._pool.Target);
            return result != 0 ? result : _index.CompareTo(otherThunk._index);
        }
    }

    /// <summary>
    /// The native "void RhpSetThunkContext(intptr_t context)" runtime helper, called by <see cref="LlvmThunkNode"/>.
    /// </summary>
    internal sealed class WasmSetThunkContextHelperNode() : ExternFunctionSymbolNode(new Utf8String("RhpSetThunkContext")), IWasmFunctionNode, ILlvmFunctionNode
    {
        public WasmFunctionType GetWasmFunctionType(NodeFactory factory)
        {
            return new WasmFunctionType(WasmValueType.Invalid, [LlvmMethodAbi.GetNaturalIntType(factory.Target)]);
        }

        public LlvmFunctionType GetLlvmFunctionType(NodeFactory factory)
        {
            return new LlvmFunctionType(LlvmValueType.Void, [LlvmAbi.GetNaturalIntType(factory.Target)]);
        }

        public override int ClassCode => 1001735367;
    }

    /// <summary>
    /// The list of all thunk pools in the image, exposed to the runtime as the "BlobIdLlvmThunkPools" blob.
    /// Format: nint Count; LlvmThunkPool* Pools[Count].
    /// </summary>
    internal sealed class LlvmThunkPoolDirectoryNode : LlvmThunkPoolDirectoryNodeBase
    {
        public override bool IsShareable => false;
        public override bool StaticDependenciesAreComputed => true;

        public override int ClassCode => -1395584121;

        public override ObjectNodeSection GetSection(NodeFactory factory) => ObjectNodeSection.ReadOnlyDataSection;

        public override void AppendMangledName(NameMangler nameMangler, Utf8StringBuilder sb)
        {
            sb.Append(nameMangler.CompilationUnitPrefix).Append("__LlvmThunkPools"u8);
        }

        protected override string GetName(NodeFactory factory) => this.GetMangledName(factory.NameMangler);

        public override ObjectData GetData(NodeFactory factory, bool relocsOnly)
        {
            if (relocsOnly)
            {
                return new ObjectData([], [], 1, [this]); // This is a summary node that has no dependencies of its own.
            }

            List<LlvmThunkPoolNode> pools = ((LLVMCodegenNodeFactory)factory).GetMarkedLlvmThunkPools();
            pools.Sort(CompilerComparer.Instance);

            ObjectDataBuilder builder = new ObjectDataBuilder(factory, relocsOnly);
            builder.RequireInitialAlignment(factory.Target.PointerSize);
            builder.AddSymbol(this);
            builder.EmitNaturalInt(pools.Count);
            foreach (LlvmThunkPoolNode pool in pools)
            {
                builder.EmitPointerReloc(pool);
            }

            return builder.ToObjectData();
        }
    }
}
