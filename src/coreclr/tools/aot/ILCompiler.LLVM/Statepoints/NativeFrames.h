// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Clang may hoist an AS1 -> AS0 cast out of a loop, in particular the
// destination of RhpAssignRef. A raw pointer across a statepoint is not
// relocated. Keep the AS1 operand live up to each use so RS4GC (or the
// explicit reload path below) can relocate the base before the conversion.
static void materializeNativeAddresses(Function& f)
{
    SmallVector<AddrSpaceCastInst*, 16> addresses;
    for (auto& i : instructions(f))
        if (auto* cast = dyn_cast<AddrSpaceCastInst>(&i))
            if (cast->getSrcAddressSpace() == 1 && cast->getDestAddressSpace() == 0)
                addresses.push_back(cast);
    for (auto* address : addresses)
    {
        while (!address->use_empty())
        {
            auto& use = *address->use_begin();
            auto* before = cast<Instruction>(use.getUser());
            if (auto* phi = dyn_cast<PHINode>(before))
                before = phi->getIncomingBlock(use)->getTerminator();
            auto* local = address->clone();
            local->insertBefore(before->getIterator());
            use.set(local);
        }
        address->eraseFromParent();
    }
}

// Methods outside RS4GC can have a moving RSP (localloc, realignment),
// a reverse entry or a musttail edge. In an instrumented method, GC may
// also be initiated by another thread during a poll or a P/Invoke.
static void instrumentFrameStress(Function& f, Value* token)
{
    if (f.hasGC() || f.hasFnAttribute("dotnet.pinned-stress"))
        return;
    auto& m = *f.getParent();
    auto* layout = m.getNamedGlobal(("__unwind_info_" + f.getName()).str());
    if (!layout)
        return;
    SmallVector<CallBase*, 8> calls;
    unsigned stress = 0, polls = 0, native = 0;
    for (auto& i : instructions(f))
        if (auto* cb = dyn_cast<CallBase>(&i))
            // The edge already uses v4, but the declaration may still have the
            // previous signature until the remainder of this pass runs.
            if (auto* callee = dyn_cast<Function>(cb->getCalledOperand()))
            {
                auto n = callee->getName();
                if (n == "RhpGcStressOnce") ++stress;
                else if (n == "RhpGcPoll") ++polls;
                else if (n == "RhpPInvoke") ++native;
                else continue;
                calls.push_back(cb);
            }
    if (!stress)
        return;
    for (auto* cb : calls)
    {
        auto name = cb->getCalledOperand()->getName();
        bool isStress = name == "RhpGcStressOnce";
        if (cb->arg_size() != (isStress ? 2 : 0) || cb->isMustTailCall() || isa<CallBrInst>(cb))
            fail("unsupported stress call in " + f.getName());
        IRBuilder<> b(cb);
        SmallVector<Value*, 4> args(cb->args());
        args.push_back(token);
        args.push_back(layout);
        SmallVector<Type*, 4> types;
        for (auto* arg : args)
            types.push_back(arg->getType());
        auto* ty = FunctionType::get(cb->getType(), types, false);
        auto target = m.getOrInsertFunction(isStress ? "RhpGcStressFrame" :
            name == "RhpGcPoll" ? "RhpGcPollFrame" : "RhpPInvokeFrame", ty);
        SmallVector<OperandBundleDef, 2> bundles;
        cb->getOperandBundlesAsDefs(bundles);
        CallBase* next;
        if (auto* iv = dyn_cast<InvokeInst>(cb))
            next = b.CreateInvoke(target, iv->getNormalDest(), iv->getUnwindDest(), args, bundles);
        else
        {
            auto* c = b.CreateCall(target, args, bundles);
            c->setTailCallKind(CallInst::TCK_NoTail);
            next = c;
        }
        next->setCallingConv(cb->getCallingConv());
        next->setDebugLoc(cb->getDebugLoc());
        next->takeName(cb);
        cb->replaceAllUsesWith(next);
        cb->eraseFromParent();
    }
    PhysicalLocals::reserveCalls(f, stress, ".llvmpv", "dotnet.frame-stress");
    if (polls)
        PhysicalLocals::reserveCalls(f, polls, ".llvmpq", "dotnet.frame-poll");
    if (native)
        PhysicalLocals::reserveCalls(f, native, ".llvmpn", "dotnet.frame-pinvoke");
}

// LSSA can leave a copy of a reference in a nonvolatile register. For
// functions outside RS4GC give long-lived AS1 values an addressable home
// and reload on use. A use on a phi edge belongs to its predecessor.
static SmallVector<AllocaInst*, 16> reloadNativeValues(Function& f)
{
    SmallVector<AllocaInst*, 16> slots;
    if (f.hasGC() || f.hasFnAttribute("dotnet.native-filter"))
        return slots;
    auto* entry = &*f.getEntryBlock().getFirstInsertionPt();
    SmallVector<Value*, 16> live;
    auto consider = [&](Value& value)
    {
        if (!value.getType()->isPointerTy() || value.getType()->getPointerAddressSpace() != 1)
            return;
        auto* def = dyn_cast<Instruction>(&value);
        for (auto& use : value.uses())
        {
            auto* user = cast<Instruction>(use.getUser());
            auto* first = def ? def : entry;
            if (user->getParent() != first->getParent() || isa<PHINode>(user) || isa<InvokeInst>(first))
            {
                live.push_back(&value);
                return;
            }
            for (auto* i = def ? def->getNextNode() : entry; i && i != user; i = i->getNextNode())
                if (isa<CallBase>(i) && !isa<IntrinsicInst>(i))
                {
                    live.push_back(&value);
                    return;
                }
        }
    };
    for (auto& arg : f.args()) consider(arg);
    for (auto& i : instructions(f)) consider(i);
    for (auto* value : live)
    {
        if (auto* i = dyn_cast<Instruction>(value))
        {
            if (auto* slot = DemoteRegToStack(*i, true, entry->getIterator()))
                slots.push_back(slot);
            continue;
        }
        IRBuilder<> b(entry);
        auto* slot = b.CreateAlloca(value->getType());
        slots.push_back(slot);
        while (!value->use_empty())
        {
            auto& use = *value->use_begin();
            auto* user = cast<Instruction>(use.getUser());
            if (auto* phi = dyn_cast<PHINode>(user))
                user = phi->getIncomingBlock(use)->getTerminator();
            use.set(IRBuilder<>(user).CreateLoad(value->getType(), slot, true));
        }
        IRBuilder<>(slot->getNextNode()).CreateStore(value, slot, true);
    }
    return slots;
}

// Win64 v4. LSSA supplies the local layout, not a separate stack. All
// references to an addressable method (including data and aliases) retain
// its original symbol. Only managed edges lose argument zero. An unmanaged
// calli can have the same IR type and must retain its first real parameter.
static void nativeFrames(Module& m, PhysicalLocals& locals)
{
    auto& ctx = m.getContext();
    unsigned edges = 0, indirect = 0, invokes = 0, filters = 0, reverse = 0, parents = 0;
    unsigned bodies = 0, globals = 0;
    SmallVector<Function*, 64> definitions;
    SmallVector<CallBase*, 128> calls;
    SmallPtrSet<Function*, 32> declarations;
    // ILCompiler also emits forwarding thunks into data bitcode (generic
    // lookup, dispatch, delegate constructors, unboxing, static bases).
    // These are not JIT bodies. Prove the private p0 forwarding convention
    // and reject any use as storage or an ordinary argument.
    bool data = m.getSourceFileName() == "ILC data";
    for (auto& f : m)
    {
        if (f.isDeclaration())
            continue;
        if (data)
        {
            if (f.arg_empty() || f.getArg(0)->getName() != "p0" || !f.getArg(0)->getType()->isPointerTy())
                fail("unknown data thunk: " + f.getName());
            for (auto& u : f.getArg(0)->uses())
            {
                auto* cb = dyn_cast<CallBase>(u.getUser());
                if (!cb || !cb->isArgOperand(&u) || cb->getArgOperandNo(&u) != 0)
                    fail("non-forwarding data thunk: " + f.getName());
                cb->addFnAttr(Attribute::get(ctx, "dotnet.managed-edge"));
            }
            f.addFnAttr("dotnet.native-size", "0");
            f.addParamAttr(0, Attribute::get(ctx, "dotnet.shadow"));
        }
        if (f.hasFnAttribute("dotnet.native-size") || f.hasFnAttribute("dotnet.native-filter"))
            definitions.push_back(&f);
        else if (f.hasFnAttribute("dotnet.parent-context"))
            ++parents;
        else if (f.getAttributes().hasParamAttr(0, "dotnet.shadow"))
            fail("unversioned shadow definition: " + f.getName());
        for (auto& i : instructions(f))
        {
            auto* call = dyn_cast<CallBase>(&i);
            if (call && call->getAttributes().hasFnAttr("dotnet.managed-edge"))
                calls.push_back(call);
        }
    }

    for (auto* cb : calls)
    {
        if (cb->arg_empty() || cb->getArgOperand(0)->getType() != PointerType::getUnqual(ctx) ||
            cb->getFunctionType()->isVarArg() || isa<CallBrInst>(cb))
            fail("invalid managed edge in " + cb->getFunction()->getName());
        auto* target = cb->getCalledOperand();
        if (auto* f = dyn_cast<Function>(target))
        {
            if (f->isDeclaration())
                declarations.insert(f);
        }
        else if (!isa<GlobalAlias>(target))
            ++indirect;
        SmallVector<Value*, 8> args;
        for (unsigned j = 1; j < cb->arg_size(); ++j)
            args.push_back(cb->getArgOperand(j));
        auto* ty = nativeType(cb->getFunctionType());
        SmallVector<OperandBundleDef, 2> bundles;
        cb->getOperandBundlesAsDefs(bundles);
        IRBuilder<> b(cb);
        CallBase* next;
        if (auto* iv = dyn_cast<InvokeInst>(cb))
        {
            next = b.CreateInvoke(ty, target, iv->getNormalDest(), iv->getUnwindDest(), args, bundles);
            ++invokes;
        }
        else
        {
            auto* c = b.CreateCall(ty, target, args, bundles);
            c->setTailCallKind(CallInst::TCK_NoTail);
            next = c;
        }
        next->setCallingConv(cb->getCallingConv());
        auto attrs = nativeAttrs(ctx, cb->getAttributes(), cb->arg_size());
        AttrBuilder fn(ctx, cb->getAttributes().getFnAttrs());
        fn.removeAttribute("dotnet.managed-edge");
        fn.removeAttribute(Attribute::AllocSize);
        next->setAttributes(attrs.addFnAttributes(ctx, fn));
        next->copyMetadata(*cb);
        next->setDebugLoc(cb->getDebugLoc());
        next->takeName(cb);
        cb->replaceAllUsesWith(next);
        cb->eraseFromParent();
        ++edges;
    }

    auto* cookie = m.getOrInsertGlobal("RhpLlvmNativeFramesV4", Type::getInt8Ty(ctx));
    for (auto* f : declarations)
        definitions.push_back(f);
    for (auto* f : definitions)
    {
        bool callback = f->hasFnAttribute("dotnet.reverse-entry");
        bool filter = f->hasFnAttribute("dotnet.native-filter");
        if (!f->isDeclaration())
        {
            unsigned bytes = 0;
            if (!filter && (f->getFnAttribute("dotnet.native-size").getValueAsString().getAsInteger(10, bytes)
                         || (bytes & 7) || bytes > 0x1000000))
                fail("invalid native allocation: " + f->getName());
            auto spills = reloadNativeValues(*f);
            unsigned extra = spills.size() * 8;
            f->addFnAttr("dotnet.native-spills", std::to_string(spills.size()));
            IRBuilder<> b(&*f->getEntryBlock().getFirstInsertionPt());
            // A filter receives the original frame as an explicit first
            // argument after lowering. It has no LSSA locals of its own.
            auto* storage = b.CreateAlloca(ArrayType::get(b.getInt8Ty(), bytes + 24 + (callback ? 32 : 0) + extra), nullptr, "native.locals");
            storage->setAlignment(Align(16));
            for (unsigned j = 0; j < spills.size(); ++j)
            {
                auto* addr = b.CreateConstGEP1_64(b.getInt8Ty(), storage, bytes + 24 + (callback ? 32 : 0) + j * 8);
                b.CreateStore(b.getInt64(0), addr, true);
                spills[j]->replaceAllUsesWith(addr);
                if (spills[j] == &*b.GetInsertPoint()) b.SetInsertPoint(spills[j]->getNextNode());
                spills[j]->eraseFromParent();
            }
            Value* frame = storage;
            if (callback)
                frame = b.CreateConstGEP1_64(b.getInt8Ty(), storage, 32);
            if (bytes)
            {
                auto at = [&](unsigned offset) { return b.CreateConstGEP1_64(b.getInt8Ty(), frame, offset); };
                if (!f->hasFnAttribute("dotnet.native-roots"))
                {
                    // Leaf spills need no unwind token. Never infer an empty
                    // bitmap for a function that can reach a safepoint.
                    for (auto& i : instructions(*f))
                        if (auto* cb = dyn_cast<CallBase>(&i); cb && !isa<IntrinsicInst>(cb))
                        {
                            auto* fn = cb->getCalledFunction();
                            if (callback && fn && (fn->getName() == "RhpReversePInvoke" ||
                                                   fn->getName() == "RhpReversePInvokeReturn"))
                                continue;
                            if (!cb->hasFnAttr("gc-leaf-function"))
                                fail("missing native root layout: " + f->getName());
                        }
                    f->addFnAttr("dotnet.native-roots", std::string(bytes / 8, '-'));
                }
                auto kinds = f->getFnAttribute("dotnet.native-roots").getValueAsString();
                if (kinds.size() != bytes / 8 || kinds.back() != '-' || kinds.find_first_not_of("-obp") != StringRef::npos)
                    fail("missing or invalid native root layout: " + f->getName());
                if (!locals.homes.count(f))
                    for (unsigned j = 0; j < kinds.size(); ++j)
                        if (kinds[j] != '-')
                            b.CreateStore(b.getInt64(0), at(j * 8), true);
                auto* ret = b.CreateIntrinsic(Intrinsic::addressofreturnaddress, {b.getPtrTy()}, {});
                auto* token = at(bytes - 8);
                b.CreateStore(b.getInt64(0), token, true);
                b.CreateStore(token, at(bytes), true);
                b.CreateStore(ret, at(bytes + 8), true);
                b.CreateStore(cookie, at(bytes + 16), true);
                instrumentFrameStress(*f, token);
            }
            if (callback)
            {
                CallInst* enter = nullptr;
                for (auto& i : instructions(f))
                    if (auto* c = dyn_cast<CallInst>(&i))
                        if (auto* callee = c->getCalledFunction(); callee && callee->getName() == "RhpReversePInvoke")
                        {
                            if (enter)
                                fail("multiple reverse entries: " + f->getName());
                            enter = c;
                        }
                if (!enter || bytes < 8)
                    fail("missing reverse entry: " + f->getName());
                IRBuilder<> at(enter);
                auto attach = m.getOrInsertFunction("RhpLlvmEnterPreciseFrame", b.getVoidTy(), b.getPtrTy());
                for (auto& i : instructions(f))
                    if (auto* cb = dyn_cast<CallBase>(&i))
                        if (auto* callee = cb->getCalledFunction(); callee && callee->getName() == "RhpReversePInvokeReturn")
                            cb->setCalledFunction(m.getOrInsertFunction("RhpLlvmLeavePreciseFrame", cb->getFunctionType()));
                auto* call = at.CreateCall(attach, {frame});
                call->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
                enter->replaceAllUsesWith(frame);
                enter->eraseFromParent();
                ++reverse;
                continue;
            }
            if (!filter && !f->getAttributes().hasParamAttr(0, "dotnet.shadow"))
                fail("missing layout parameter: " + f->getName());
            f->getArg(0)->replaceAllUsesWith(frame);
            filters += filter;
            ++bodies;
            globals += !f->hasLocalLinkage();
        }
        if (f->arg_empty() || !f->getArg(0)->getType()->isPointerTy() || f->isVarArg())
            fail("unexpected v4 declaration: " + f->getName());
        auto* fn = Function::Create(nativeType(f->getFunctionType()), f->getLinkage(), f->getAddressSpace(), "", &m);
        fn->copyAttributesFrom(f);
        fn->copyMetadata(f, 0);
        fn->takeName(f);
        auto attrs = nativeAttrs(ctx, f->getAttributes(), f->arg_size());
        AttrBuilder fnAttrs(ctx, f->getAttributes().getFnAttrs());
        fnAttrs.removeAttribute(Attribute::AllocSize);
        fn->setAttributes(attrs.addFnAttributes(ctx, fnAttrs));
        if (!f->isDeclaration())
        {
            fn->addFnAttr("dotnet.win64-v4");
            f->setSubprogram(nullptr);
            for (unsigned j = 1; j < f->arg_size(); ++j)
                f->getArg(j)->replaceAllUsesWith(fn->getArg(j-1));
            fn->splice(fn->end(), f);
            if (auto* block = locals.homes.lookup(f))
            {
                locals.homes.erase(f);
                locals.homes[fn] = block;
            }
        }
        f->replaceAllUsesWith(fn);
        f->eraseFromParent();
    }
    if (auto* old = m.getFunction("RhpReversePInvoke"); old && old->use_empty())
        old->eraseFromParent();
    if (m.getNamedValue("RhpShadowStackLimit") || m.getNamedValue("RhpGetCurrentThreadShadowStackBottom") ||
        m.getNamedValue("RhpHasSufficientShadowStack") || m.getNamedValue("RhpReversePInvoke"))
        fail("legacy compiler or CoreLib in native image");
    for (auto& f : m)
        for (auto& i : instructions(f))
            if (auto* cb = dyn_cast<CallBase>(&i))
                if (auto* dest = cb->getCalledFunction(); dest && !dest->isVarArg() &&
                    cb->arg_size() != dest->arg_size())
                    fail("v4 signature mismatch in " + f.getName() + " -> " + dest->getName());
    errs() << "v4 methods=" << bodies << " external=" << globals << " managed=" << edges
           << " indirect=" << indirect << " invokes=" << invokes << " filters=" << filters
           << " parents=" << parents << " reverse=" << reverse << "\n";
}

// Let frame lowering resolve the address of the fixed local allocation.
// The LEA is encoded only in read-only metadata, never executed. Its base
// and displacement survive register allocation and stack realignment.
static void emitNativeRootLayouts(Module& m)
{
    auto& ctx = m.getContext();
    for (auto& f : m)
    {
        if (f.isDeclaration() || !(f.hasFnAttribute("dotnet.win64-v4") ||
            f.hasFnAttribute("dotnet.reverse-entry") || f.hasFnAttribute("dotnet.parent-context")))
            continue;
        auto* entry = &*f.getEntryBlock().getFirstInsertionPt();
        AllocaInst* storage = nullptr;
        bool variable = false;
        for (auto& i : instructions(f))
            if (auto* a = dyn_cast<AllocaInst>(&i))
            {
                if (a->getName() == "native.locals")
                    storage = a;
                variable |= !a->isStaticAlloca() || a->getAlign() > Align(16);
            }
        StringRef kinds;
        if (f.hasFnAttribute("dotnet.native-roots") && !f.hasFnAttribute("dotnet.native-filter"))
            kinds = f.getFnAttribute("dotnet.native-roots").getValueAsString();
        if (!kinds.empty() && !storage)
            fail("no native allocation: " + f.getName());
        IRBuilder<> b(storage ? storage->getNextNode() : entry);
        unsigned extra = 0;
        if (f.hasFnAttribute("dotnet.native-spills"))
            f.getFnAttribute("dotnet.native-spills").getValueAsString().getAsInteger(10, extra);
        unsigned flags = (extra << 4) | f.hasFnAttribute("dotnet.reverse-entry") | (unsigned(variable) << 1) |
            (unsigned(f.hasGC()) << 2) | (unsigned(f.hasFnAttribute("dotnet.physical-locals")) << 3);
        auto* value = ConstantStruct::getAnon({&f, b.getInt32(kinds.size()), b.getInt32(flags),
            ConstantDataArray::getString(ctx, kinds, false)});
        auto* desc = new GlobalVariable(m, value->getType(), true, GlobalValue::PrivateLinkage, value, "gc.layout");
        if (kinds.empty() && !extra)
        {
            auto* ty = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
            auto* code = InlineAsm::get(ty, ".section .llvmds,\"dr\"\n.quad ${0:c},0\n.text", "i,~{rbp}", true);
            b.CreateCall(code, {desc})->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
            continue;
        }
        auto* ty = FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getPtrTy()}, false);
        auto* code = InlineAsm::get(ty, ".section .llvmds,\"dr\"\n.quad ${1:c}\n"
            "1: leaq $0, %r11\n.fill 8-(.-1b),1,0\n.text", "*m,i,~{rbp}", true);
        auto* c = b.CreateCall(code, {storage, desc});
        c->addParamAttr(0, Attribute::get(ctx, Attribute::ElementType, storage->getAllocatedType()));
        c->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
    }
}
