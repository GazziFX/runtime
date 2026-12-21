// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Diagnostics;

using ILCompiler.DependencyAnalysis.Llvm;
using ILCompiler.DependencyAnalysis.Wasm;

using Internal.TypeSystem;

// NAOT LLVM: Upstream methods throw in all methods so this assumes they are never called.
#if !READYTORUN
using WasmEmitter = ILCompiler.DependencyAnalysis.Wasm.LlvmWasmEmitter;
#endif

namespace ILCompiler.DependencyAnalysis
{
    public partial class ReadyToRunGenericHelperNode : IWasmFunctionNode, ILlvmFunctionNode
    {
        public WasmFunctionType GetWasmFunctionType(NodeFactory factory)
        {
            WasmValueType wasmPointerType = LlvmMethodAbi.GetNaturalIntType(factory.Target);
            switch (_id)
            {
                case ReadyToRunHelperId.GetNonGCStaticBase:
                case ReadyToRunHelperId.GetGCStaticBase:
                case ReadyToRunHelperId.GetThreadStaticBase:
                case ReadyToRunHelperId.TypeHandle:
                case ReadyToRunHelperId.MethodHandle:
                case ReadyToRunHelperId.FieldHandle:
                case ReadyToRunHelperId.MethodDictionary:
                case ReadyToRunHelperId.MethodEntry:
                case ReadyToRunHelperId.DispatchCell:
                case ReadyToRunHelperId.DefaultConstructor:
                case ReadyToRunHelperId.ObjectAllocator:
                case ReadyToRunHelperId.TypeHandleForCasting:
                case ReadyToRunHelperId.ConstrainedDirectCall:
                case ReadyToRunHelperId.NecessaryTypeHandle:
                case ReadyToRunHelperId.MetadataTypeHandle:
                    return new WasmFunctionType(wasmPointerType, [wasmPointerType, wasmPointerType]);
                case ReadyToRunHelperId.DelegateCtor:
                    // (Shadow stack, this, targetObj, GenericContext).
                    return new WasmFunctionType(WasmValueType.Invalid, [wasmPointerType, wasmPointerType, wasmPointerType, wasmPointerType]);
                default:
                    throw new NotImplementedException();
            }
        }

        public LlvmFunctionType GetLlvmFunctionType(NodeFactory factory)
        {
            // The types of the arguments and results match the corresponding "CORINFO_HELP_READYTORUN_*" helpers in the Jit.
            switch (_id)
            {
                case ReadyToRunHelperId.GetNonGCStaticBase:
                case ReadyToRunHelperId.GetGCStaticBase:
                case ReadyToRunHelperId.GetThreadStaticBase:
                case ReadyToRunHelperId.TypeHandle:
                case ReadyToRunHelperId.MethodHandle:
                case ReadyToRunHelperId.FieldHandle:
                case ReadyToRunHelperId.MethodDictionary:
                case ReadyToRunHelperId.MethodEntry:
                case ReadyToRunHelperId.DispatchCell:
                case ReadyToRunHelperId.DefaultConstructor:
                case ReadyToRunHelperId.ObjectAllocator:
                case ReadyToRunHelperId.TypeHandleForCasting:
                case ReadyToRunHelperId.ConstrainedDirectCall:
                case ReadyToRunHelperId.NecessaryTypeHandle:
                case ReadyToRunHelperId.MetadataTypeHandle:
                    return new LlvmFunctionType(LlvmValueType.Ptr, [LlvmValueType.Ptr, LlvmValueType.Ptr]);
                case ReadyToRunHelperId.DelegateCtor:
                    // (Shadow stack, this, targetObj, GenericContext).
                    return new LlvmFunctionType(LlvmValueType.Void, [LlvmValueType.Ptr, LlvmValueType.Ptr, LlvmValueType.Ptr, LlvmValueType.Ptr]);
                default:
                    throw new NotImplementedException();
            }
        }

        protected sealed override void EmitCode(NodeFactory factory, ref WasmEmitter encoder, bool relocsOnly) =>
            EmitStubCode<WasmEmitter>(factory, ref encoder, relocsOnly);

        protected sealed override void EmitCode(NodeFactory factory, ref LlvmIrEmitter encoder, bool relocsOnly) =>
            EmitStubCode<LlvmIrEmitter>(factory, ref encoder, relocsOnly);

        private unsafe void EmitStubCode<TEmitter>(NodeFactory factory, ref TEmitter encoder, bool relocsOnly) where TEmitter : IStubEmitter
        {
            uint InitializeLocals(uint argCount, uint* pHandlesInvalidEntriesLocal, uint* pNonGcStaticBaseLocal = null, uint* pCctorContextLocal = null)
            {
                uint localIndex = argCount;
                if (HandlesInvalidEntries(relocsOnly))
                {
                    *pHandlesInvalidEntriesLocal = localIndex++;
                }
                if ((pNonGcStaticBaseLocal != null) && TriggersLazyStaticConstructor(factory))
                {
                    *pNonGcStaticBaseLocal = localIndex++;
                    *pCctorContextLocal = localIndex++;
                }
                return localIndex - argCount;
            }

            const uint ContextArg = 1;

            uint localCount = 0;
            uint handlesInvalidEntriesLocal = WasmEmitter.InvalidIndex;
            uint nonGcStaticBaseLocal = WasmEmitter.InvalidIndex;
            uint cctorContextLocal = WasmEmitter.InvalidIndex;
            switch (_id)
            {
                case ReadyToRunHelperId.GetNonGCStaticBase:
                {
                    localCount = InitializeLocals(argCount: 2, &handlesInvalidEntriesLocal, &nonGcStaticBaseLocal, &cctorContextLocal);
                    encoder.DefineNaturalLocals(localCount);
                    bool hasLazyStaticConstructor = cctorContextLocal != WasmEmitter.InvalidIndex;

                    EmitLoadGenericContext(factory, ref encoder, ContextArg, hasLazyStaticConstructor, relocsOnly);
                    EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, _lookupSignature, relocsOnly);
                    if (hasLazyStaticConstructor)
                    {
                        StubEmitterHelpers.EmitCctorCheck(ref encoder, factory, nonGcStaticBaseLocal, cctorContextLocal);
                        encoder.EmitLocalGet(nonGcStaticBaseLocal);
                    }
                    encoder.EmitEnd();
                }
                break;

                case ReadyToRunHelperId.GetGCStaticBase:
                {
                    MetadataType target = (MetadataType)_target;
                    localCount = InitializeLocals(argCount: 2, &handlesInvalidEntriesLocal, &nonGcStaticBaseLocal, &cctorContextLocal);
                    encoder.DefineNaturalLocals(localCount);
                    bool hasLazyStaticConstructor = cctorContextLocal != WasmEmitter.InvalidIndex;

                    EmitLoadGenericContext(factory, ref encoder, ContextArg, hasLazyStaticConstructor, relocsOnly);
                    if (hasLazyStaticConstructor)
                    {
                        GenericLookupResult nonGcBaseLookup = factory.GenericLookup.TypeNonGCStaticBase(target);
                        EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, nonGcBaseLookup, relocsOnly);
                        StubEmitterHelpers.EmitCctorCheck(ref encoder, factory, nonGcStaticBaseLocal, cctorContextLocal);
                        encoder.EmitLocalGet(ContextArg);
                    }
                    EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, _lookupSignature, relocsOnly);
                    encoder.EmitLoadNatural();
                    encoder.EmitEnd();
                }
                break;

                case ReadyToRunHelperId.GetThreadStaticBase:
                {
                    localCount = InitializeLocals(argCount: 2, &handlesInvalidEntriesLocal, &nonGcStaticBaseLocal, &cctorContextLocal);
                    uint typeTlsInfoLocal = 2 + localCount++;
                    encoder.DefineNaturalLocals(localCount);
                    bool hasLazyStaticConstructor = cctorContextLocal != WasmEmitter.InvalidIndex;

                    encoder.EmitLocalGet(0);
                    EmitLoadGenericContext(factory, ref encoder, ContextArg, hasLazyStaticConstructor, relocsOnly);
                    EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, _lookupSignature, relocsOnly);
                    encoder.EmitLocalTee(typeTlsInfoLocal);
                    encoder.EmitLoadNatural(); // Address of the TypeManager slot.
                    encoder.EmitLocalGet(typeTlsInfoLocal);
                    encoder.EmitLoadInt32((uint)factory.Target.PointerSize); // Index of the type in the ThreadStatic section.

                    if (hasLazyStaticConstructor)
                    {
                        GenericLookupResult nonGcRegionLookup = factory.GenericLookup.TypeNonGCStaticBase((MetadataType)_target);
                        encoder.EmitLocalGet(ContextArg);
                        EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, nonGcRegionLookup, relocsOnly);
                        encoder.EmitNaturalAddConst(-NonGCStaticsNode.GetClassConstructorContextSize(factory.Target));
                        encoder.EmitCall(factory.HelperEntrypoint(HelperEntrypoint.EnsureClassConstructorRunAndReturnThreadStaticBase));
                    }
                    else
                    {
                        encoder.EmitCall(factory.HelperEntrypoint(HelperEntrypoint.GetThreadStaticBaseForType));
                    }
                    encoder.EmitEnd();
                }
                break;

                case ReadyToRunHelperId.DelegateCtor:
                {
                    // This is a weird helper. Codegen populated Arg0 and Arg1 with the values that the constructor
                    // method expects. Codegen also passed us the generic context in Arg2.
                    // We now need to load the delegate target method into Arg2 (using a dictionary lookup)
                    // and the optional 4th parameter, and call the ctor.
                    DelegateCreationInfo target = (DelegateCreationInfo)_target;
                    localCount = InitializeLocals(argCount: 4, &handlesInvalidEntriesLocal);
                    encoder.DefineNaturalLocals(localCount);

                    const uint DelContextArg = 3;
                    encoder.EmitLocalGet(0); // Shadow stack.
                    encoder.EmitLocalGet(1); // Delegate "this".
                    encoder.EmitLocalGet(2); // Target object.
                    EmitLoadGenericContext(factory, ref encoder, DelContextArg, saveIntoContextLocal: false, relocsOnly);
                    EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, _lookupSignature, relocsOnly);
                    if (target.Thunk != null)
                    {
                        Debug.Assert(target.Constructor.Method.Signature.Length == 3);
                        encoder.EmitNaturalConst(target.Thunk);
                    }
                    else
                    {
                        Debug.Assert(target.Constructor.Method.Signature.Length == 2);
                    }
                    encoder.EmitCall(target.Constructor);
                    encoder.EmitEnd();
                }
                break;

                case ReadyToRunHelperId.TypeHandle:
                case ReadyToRunHelperId.MethodHandle:
                case ReadyToRunHelperId.FieldHandle:
                case ReadyToRunHelperId.MethodDictionary:
                case ReadyToRunHelperId.MethodEntry:
                case ReadyToRunHelperId.DispatchCell:
                case ReadyToRunHelperId.DefaultConstructor:
                case ReadyToRunHelperId.ObjectAllocator:
                case ReadyToRunHelperId.TypeHandleForCasting:
                case ReadyToRunHelperId.ConstrainedDirectCall:
                case ReadyToRunHelperId.MetadataTypeHandle:
                case ReadyToRunHelperId.NecessaryTypeHandle:
                    localCount = InitializeLocals(argCount: 2, &handlesInvalidEntriesLocal);
                    encoder.DefineNaturalLocals(localCount);
                    EmitLoadGenericContext(factory, ref encoder, ContextArg, saveIntoContextLocal: false, relocsOnly);
                    EmitDictionaryLookup(factory, ref encoder, handlesInvalidEntriesLocal, _lookupSignature, relocsOnly);
                    encoder.EmitEnd();
                    break;

                default:
                    throw new NotImplementedException(_id.ToString());
            }
        }

        protected virtual void EmitLoadGenericContext<TEmitter>(
            NodeFactory factory, ref TEmitter encoder, uint contextLocal, bool saveIntoContextLocal, bool relocsOnly) where TEmitter : IStubEmitter
        {
            encoder.EmitLocalGet(contextLocal); // The context local is already a dictionary.
        }

        private void EmitDictionaryLookup<TEmitter>(
            NodeFactory factory, ref TEmitter encoder, uint handlesBadEntriesLocal, GenericLookupResult lookup, bool relocsOnly) where TEmitter : IStubEmitter
        {
            // Find the generic dictionary slot
            int dictionarySlot = 0;
            if (!relocsOnly)
            {
                // The concrete slot won't be known until we're emitting data - don't ask for it in relocsOnly.
                if (!factory.GenericDictionaryLayout(_dictionaryOwner).TryGetSlotForEntry(lookup, out dictionarySlot))
                {
                    encoder.EmitNaturalConst(0);
                    return;
                }
            }

            // Load the generic dictionary cell. The caller passed the dictionary on the operand stack.
            encoder.EmitLoadNatural((uint)(dictionarySlot * factory.Target.PointerSize));

            // If there's any invalid entries, we need to test for them
            //
            // Skip this in relocsOnly to make it easier to weed out bugs - the _hasInvalidEntries
            // flag can change over the course of compilation and the bad slot helper dependency
            // should be reported by someone else - the system should not rely on it coming from here.
            if (HandlesInvalidEntries(relocsOnly))
            {
                encoder.EmitLocalTee(handlesBadEntriesLocal); // If only we had dup...
                encoder.EmitNaturalEQZ();
                encoder.EmitIf();
                {
                    encoder.EmitLocalGet(0);
                    encoder.EmitCall(GetBadSlotHelper(factory));
                    encoder.EmitReturnAfterAlwaysThrowCall(this, isEnd: false);
                }
                encoder.EmitEnd();
                encoder.EmitLocalGet(handlesBadEntriesLocal);
            }
        }

        private bool HandlesInvalidEntries(bool relocsOnly) => !relocsOnly && _hasInvalidEntries;
    }

    public partial class ReadyToRunGenericLookupFromTypeNode
    {
        protected override void EmitLoadGenericContext<TEmitter>(
            NodeFactory factory, ref TEmitter encoder, uint contextLocal, bool saveIntoContextLocal, bool relocsOnly)
        {
            if (relocsOnly)
            {
                return;
            }

            // Locate the VTable slot that points to the dictionary and load it from the VTable.
            int pointerSize = factory.Target.PointerSize;
            int vtableSlot = VirtualMethodSlotHelper.GetGenericDictionarySlot(factory, (TypeDesc)_dictionaryOwner);
            int slotOffset = EETypeNode.GetVTableOffset(pointerSize) + (vtableSlot * pointerSize);
            encoder.EmitLocalGet(contextLocal);
            encoder.EmitLoadNatural(checked((uint)slotOffset));
            if (saveIntoContextLocal)
            {
                encoder.EmitLocalTee(contextLocal);
            }
        }
    }
}
