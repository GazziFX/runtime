// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The managed signature is retained only at a legacy entry. Native bodies
// have no cursor parameter, publication, token or dependency on thread state.
// The two directions have different thunks. Both are ordinary Win64 frames.
static AttributeList nativeAttrs(LLVMContext& ctx, AttributeList from, unsigned n)
{
    SmallVector<AttributeSet, 8> params;
    for (unsigned i = 1; i < n; ++i)
        params.push_back(from.getParamAttrs(i).removeAttribute(ctx, Attribute::Returned));
    return AttributeList::get(ctx, AttributeSet(), from.getRetAttrs(), params);
}

static FunctionType* nativeType(FunctionType* old)
{
    return FunctionType::get(old->getReturnType(), old->params().drop_front(), false);
}

static void bridgeReturn(IRBuilder<>& b, CallInst* call)
{
    for (unsigned i = 0; i < call->arg_size(); ++i)
        call->removeParamAttr(i, Attribute::Returned);
    call->setTailCallKind(CallInst::TCK_NoTail);
    if (call->getType()->isVoidTy())
        b.CreateRetVoid();
    else
        b.CreateRet(call);
}

// Only the adapter to an old signature asks the runtime to reconstruct
// its legacy caller chain. Its return slot belongs to a verified native site.
static void exitBody(Function* adapter, Function* target, FunctionType* type,
                     AttributeList attrs, CallingConv::ID cc)
{
    auto& m = *adapter->getParent();
    auto& ctx = m.getContext();
    IRBuilder<> b(BasicBlock::Create(ctx, "entry", adapter));
    auto* ptr = b.getPtrTy();
    auto helper = m.getOrInsertFunction("RhpLlvmLegacyTopV3", ptr, ptr);
    auto* slot = b.CreateIntrinsic(Intrinsic::addressofreturnaddress, {ptr}, {});
    auto* top = b.CreateCall(helper, {slot});
    top->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
    SmallVector<Value*, 8> args{top};
    for (auto& arg : adapter->args())
        args.push_back(&arg);
    auto* call = b.CreateCall(type, target, args);
    call->setCallingConv(cc);
    call->setAttributes(attrs);
    bridgeReturn(b, call);
    adapter->setGC("coreclr");
    adapter->addFnAttr(Attribute::NoInline);
    adapter->addFnAttr("dotnet.legacy-exit");
}

static bool directBody(Function& f, PhysicalLocals& locals)
{
    if (!locals.homes.count(&f) && !f.hasFnAttribute("dotnet.forwarding-frame"))
        return false;
    for (auto& i : instructions(f))
    {
        if (auto* cb = dyn_cast<CallBase>(&i))
        {
            auto* target = cb->getCalledFunction();
            if (!target || cb->getFunctionType()->isVarArg() || cb->hasOperandBundles() ||
                cb->getAttributes().hasFnAttr(Attribute::AllocSize) ||
                target->getName().starts_with("RhpPInvoke") || target->getName().starts_with("RhpReversePInvoke"))
                return false;
        }
    }
    return true;
}

// Each adapter just returns the callee's result. Its arguments are dead at
// the return PC. RS4GC can nevertheless project them because it treats call
// operands as live. Do not model these dead copies as legacy shadow roots.
// Retain the statepoint itself (and, later, the entry boundary's deopt slot).
static void trimAdapterRoots(Module& m)
{
    for (auto& f : m)
    {
        if (!f.hasFnAttribute("dotnet.legacy-entry") && !f.hasFnAttribute("dotnet.legacy-exit"))
            continue;
        GCStatepointInst* site = nullptr;
        for (auto& i : make_early_inc_range(instructions(f)))
        {
            if (auto* sp = dyn_cast<GCStatepointInst>(&i))
            {
                if (site)
                    fail("unexpected second statepoint in adapter");
                site = sp;
            }
            if (isa<GCRelocateInst>(i))
            {
                if (!i.use_empty())
                    fail("live relocation in forwarding adapter");
                i.eraseFromParent();
            }
        }
        if (site && site->getOperandBundle(LLVMContext::OB_gc_live))
        {
            auto* call = CallBase::removeOperandBundle(site, LLVMContext::OB_gc_live, site);
            call->takeName(site);
            site->replaceAllUsesWith(call);
            site->eraseFromParent();
        }
    }
}

static void lowerDirectAbi(Module& m, PhysicalLocals& locals)
{
    auto& ctx = m.getContext();
    auto* ptr = PointerType::getUnqual(ctx);
    SmallVector<Function*, 64> definitions;
    DenseMap<Function*, Function*> targets;
    struct Exit
    {
        FunctionType* type;
        AttributeList attrs;
        CallingConv::ID cc;
        Function* fn;
    };
    DenseMap<Function*, SmallVector<Exit, 1>> exits;
    unsigned bodies = 0, adapters = 0, edges = 0;
    for (auto& f : m)
    {
        if (!f.hasFnAttribute("dotnet.direct-abi"))
            continue;
        if (f.arg_empty() || f.getArg(0)->getType() != ptr || f.isVarArg() ||
            f.hasFnAttribute("gc-leaf-function") || f.hasFnAttribute(Attribute::AllocSize) ||
            m.getNamedValue((DirectPrefix + f.getName()).str()))
            fail("unrecognized direct ABI candidate: " + f.getName());
        auto* native = Function::Create(nativeType(f.getFunctionType()), f.getLinkage(),
                                        f.getAddressSpace(), DirectPrefix + f.getName(), &m);
        native->setVisibility(f.getVisibility());
        native->setDSOLocal(f.isDSOLocal());
        native->setCallingConv(CallingConv::C);
        native->setAttributes(nativeAttrs(ctx, f.getAttributes(), f.arg_size()));
        targets[&f] = native;
        if (!f.isDeclaration())
            definitions.push_back(&f);
    }

    for (auto* old : definitions)
    {
        auto* fn = targets.lookup(old);
        old->removeFnAttr("dotnet.direct-abi");
        if (!directBody(*old, locals))
        {
            // Callers in a different module cannot see post-O2 eligibility.
            // Keep the original mixed implementation behind a native exit.
            exitBody(fn, old, old->getFunctionType(), old->getAttributes(), old->getCallingConv());
            ++adapters;
            continue;
        }

        unsigned count;
        if (old->getFnAttribute("dotnet.gc-prefix").getValueAsString().getAsInteger(10, count))
            fail("missing physical prefix");
        fn->copyAttributesFrom(old);
        fn->copyMetadata(old, 0);
        fn->setCallingConv(CallingConv::C);
        auto args = nativeAttrs(ctx, old->getAttributes(), old->arg_size());
        fn->setAttributes(args.addFnAttributes(ctx, AttrBuilder(ctx, old->getAttributes().getFnAttrs())));
        fn->addFnAttr("dotnet.native-body");
        old->setSubprogram(nullptr);
        auto* input = old->getArg(0);

        // PhysicalLocals::analyze proved that the only remaining uses are
        // the compatibility header, a home pointer, and outgoing argument 0.
        SmallVector<Instruction*, 8> remove;
        SmallPtrSet<CallInst*, 16> outgoing;
        SmallPtrSet<PHINode*, 8> phis;
        for (auto* u : input->users())
        {
            auto* gep = dyn_cast<GetElementPtrInst>(u);
            if (!gep)
            {
                if (!isa<StoreInst, MemSetInst>(u))
                    fail("unexpected shadow operand in " + old->getName());
                remove.push_back(cast<Instruction>(u));
                continue;
            }
            APInt offset(64, 0);
            if (!gep->accumulateConstantOffset(m.getDataLayout(), offset))
                fail("nonconstant outgoing address");
            for (auto* use : gep->users())
            {
                if (offset == count * 8 && isa<StoreInst>(use))
                    remove.push_back(cast<Instruction>(use));
                else if (auto* phi = dyn_cast<PHINode>(use))
                {
                    phis.insert(phi);
                    for (auto* edge : phi->users())
                        outgoing.insert(cast<CallInst>(edge));
                }
                else
                    outgoing.insert(cast<CallInst>(use));
            }
        }
        for (auto* inst : remove)
            inst->eraseFromParent();

        // Process in program order for reproducible adapter names and COFF.
        SmallVector<CallInst*, 8> calls;
        for (auto& ins : instructions(old))
            if (auto* c = dyn_cast<CallInst>(&ins); c && outgoing.contains(c))
                calls.push_back(c);
        for (auto* cb : calls)
        {
            auto* dest = cb->getCalledFunction();
            auto* type = nativeType(cb->getFunctionType());
            auto* callee = targets.lookup(dest);
            if (!callee)
            {
                auto& group = exits[dest];
                for (auto& e : group)
                    if (e.type == type && e.cc == cb->getCallingConv() && e.attrs == cb->getAttributes())
                    {
                        callee = e.fn;
                        break;
                    }
                if (!callee)
                {
                    callee = Function::Create(type, GlobalValue::InternalLinkage, "__naot_exit_v3", &m);
                    callee->setAttributes(nativeAttrs(ctx, cb->getAttributes(), cb->arg_size()));
                    exitBody(callee, dest, cb->getFunctionType(), cb->getAttributes(), cb->getCallingConv());
                    group.push_back({type, cb->getAttributes(), cb->getCallingConv(), callee});
                    ++adapters;
                }
            }
            if (callee->getFunctionType() != type)
                fail("inconsistent native signature: " + dest->getName());
            SmallVector<Value*, 8> operands;
            for (unsigned j = 1; j < cb->arg_size(); ++j)
                operands.push_back(cb->getArgOperand(j));
            auto* call = IRBuilder<>(cb).CreateCall(type, callee, operands);
            call->setAttributes(nativeAttrs(ctx, cb->getAttributes(), cb->arg_size()));
            call->setTailCallKind(CallInst::TCK_NoTail);
            call->setDebugLoc(cb->getDebugLoc());
            call->takeName(cb);
            cb->replaceAllUsesWith(call);
            cb->eraseFromParent();
            ++edges;
        }
        for (auto* phi : phis)
            phi->eraseFromParent();
        while (!input->use_empty())
        {
            auto* gep = dyn_cast<GetElementPtrInst>(input->user_back());
            if (!gep || !gep->use_empty())
                fail("residual legacy cursor in " + old->getName());
            gep->eraseFromParent();
        }
        for (unsigned i = 1; i < old->arg_size(); ++i)
            old->getArg(i)->replaceAllUsesWith(fn->getArg(i - 1));
        fn->splice(fn->end(), old);
        if (auto* block = locals.homes.lookup(old))
        {
            locals.homes.erase(old);
            locals.homes[fn] = block;
        }
        // Move only the physical-local descriptor to the new body. Legacy
        // callers (including invokes) keep their original, checked signature.
        SmallVector<ConstantStruct*, 1> records;
        for (auto* u : old->users())
            if (auto* rec = dyn_cast<ConstantStruct>(u))
                if (rec->getOperand(0) == old && rec->hasOneUse())
                    if (auto* desc = dyn_cast<GlobalVariable>(*rec->user_begin()))
                        if (desc->getSection() == ".llvmpf")
                            records.push_back(rec);
        if (records.size() != 1)
            fail("missing unique frame descriptor: " + old->getName());
        auto* record = records.front();
        auto* desc = cast<GlobalVariable>(*record->user_begin());
        desc->setInitializer(ConstantStruct::get(record->getType(), {fn, record->getOperand(1),
                                                            record->getOperand(2), record->getOperand(3)}));
        // Record the old boundary in a normal machine stack alloca, never
        // as a hidden argument or in TLS. The COFF pass resolves its offset.
        old->removeFnAttr("dotnet.physical-locals");
        old->removeFnAttr("dotnet.forwarding-frame");
        old->removeFnAttr("dotnet.gc-prefix");
        old->addFnAttr("dotnet.legacy-entry");
        old->setMemoryEffects(MemoryEffects::unknown());
        IRBuilder<> b(BasicBlock::Create(ctx, "entry", old));
        auto* slot = b.CreateAlloca(ArrayType::get(b.getPtrTy(1), 1), nullptr, "legacy.boundary");
        slot->setAlignment(Align(8));
        b.CreateStore(input, slot, true);
        locals.homes[old] = slot;
        SmallVector<Value*, 8> operands;
        for (unsigned j = 1; j < old->arg_size(); ++j)
            operands.push_back(old->getArg(j));
        auto* call = b.CreateCall(fn, operands);
        call->setAttributes(args);
        bridgeReturn(b, call);
        ++bodies;
    }
    if (!definitions.empty())
        errs() << m.getName() << " direct-methods=" << bodies << " direct-calls=" << edges
               << " legacy-adapters=" << adapters << "\n";
}

// Reserve one fixed-width COFF row per return PC. LLVM owns the two
// relocations. fixObject fills in the final call, RSP and home offsets.
static void emitNativeBoundaries(Module& m)
{
    auto& ctx = m.getContext();
    auto* i32 = Type::getInt32Ty(ctx);
    SmallVector<Constant*, 128> rows;
    for (auto& f : m)
    {
        bool entry = f.hasFnAttribute("dotnet.legacy-entry");
        if (!entry && !f.hasFnAttribute("dotnet.native-body"))
            continue;
        StringRef name = f.getName();
        unsigned count = 0;
        Constant* token = ConstantPointerNull::get(PointerType::getUnqual(ctx));
        if (!entry)
        {
            if (!name.consume_front(DirectPrefix) ||
                f.getFnAttribute("dotnet.gc-prefix").getValueAsString().getAsInteger(10, count) ||
                !(token = m.getNamedGlobal(("__unwind_info_" + name).str())))
                fail("missing native frame metadata in " + name);
        }
        for (auto& i : instructions(f))
            if (auto* sp = dyn_cast<GCStatepointInst>(&i))
                rows.push_back(ConstantStruct::getAnon({&f, token, ConstantInt::get(i32, sp->getID()),
                    ConstantInt::get(i32, 0), ConstantInt::get(i32, 0), ConstantInt::get(i32, count)}));
    }
    if (rows.empty())
        return;
    auto* table = ArrayType::get(rows.front()->getType(), rows.size());
    auto* data = new GlobalVariable(m, table, true, GlobalValue::PrivateLinkage,
                                    ConstantArray::get(table, rows), "native.boundaries");
    data->setSection(".llvmbg");
    data->setAlignment(Align(8));
    appendToCompilerUsed(m, {data});
}
