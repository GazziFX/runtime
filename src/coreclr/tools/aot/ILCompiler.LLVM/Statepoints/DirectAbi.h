// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Keep the shadow operand through ordinary optimization and slot analysis.
// At this point no more inlining or call motion is permitted. The TLS cell
// is scratch, not a stack: a callee snapshots it before any possible call,
// so nested calls, exceptions and re-entry never need to restore it.
static void lowerDirectAbi(Module& m, PhysicalLocals& locals)
{
    SmallVector<Function*, 64> work;
    for (auto& f : m)
        if (f.hasFnAttribute("dotnet.direct-abi"))
            work.push_back(&f);
    if (work.empty())
        return;

    auto& ctx = m.getContext();
    auto* ptr = PointerType::getUnqual(ctx);
    auto* cursor = new GlobalVariable(m, ptr, false, GlobalValue::ExternalLinkage, nullptr,
                                     "RhpLlvmDirectCursorV2", nullptr, GlobalVariable::GeneralDynamicTLSModel);
    if (cursor->getName() != "RhpLlvmDirectCursorV2")
        fail("reserved direct ABI cursor");
    auto shifted = [&](AttributeList attrs, unsigned n) {
        SmallVector<AttributeSet, 8> params;
        for (unsigned i = 1; i < n; ++i)
            params.push_back(attrs.getParamAttrs(i));
        return AttributeList::get(ctx, attrs.getFnAttrs(), attrs.getRetAttrs(), params);
    };
    unsigned methods = 0, calls = 0, invokes = 0;
    for (Function* old : work)
    {
        if (old->arg_empty() || old->getArg(0)->getType() != ptr || old->isVarArg() ||
            old->hasFnAttribute("gc-leaf-function") ||
            old->hasFnAttribute(Attribute::AllocSize) || m.getNamedValue((DirectPrefix + old->getName()).str()))
            fail("unrecognized direct ABI candidate: " + old->getName());
        auto* type = FunctionType::get(old->getReturnType(), old->getFunctionType()->params().drop_front(), false);
        auto* fn = Function::Create(type, old->getLinkage(), old->getAddressSpace(),
                                    DirectPrefix + old->getName(), &m);
        fn->copyAttributesFrom(old);
        fn->copyMetadata(old, 0);
        fn->setCallingConv(CallingConv::C);
        fn->setAttributes(shifted(old->getAttributes(), old->arg_size()));
        if (!old->isDeclaration())
        {
            ++methods;
            auto* arg = old->getArg(0);
            IRBuilder<> entry(&*old->getEntryBlock().getFirstInsertionPt());
            auto* start = entry.CreateLoad(ptr, entry.CreateThreadLocalAddress(cursor), true, "gc.cursor");
            arg->replaceAllUsesWith(start);
            for (unsigned i = 1; i < old->arg_size(); ++i)
            {
                auto* param = fn->getArg(i - 1);
                param->takeName(old->getArg(i));
                old->getArg(i)->replaceAllUsesWith(param);
            }
            fn->splice(fn->end(), old);
            if (auto* block = locals.homes.lookup(old))
            {
                locals.homes.erase(old);
                locals.homes[fn] = block;
            }
        }
        SmallVector<CallBase*, 16> edges;
        for (User* u : old->users())
        {
            // The sole permitted new address is our own frame descriptor.
            if (auto* record = dyn_cast<ConstantStruct>(u))
            {
                auto* desc = record->hasOneUse() ? dyn_cast<GlobalVariable>(*record->user_begin()) : nullptr;
                if (desc && desc->getSection() == ".llvmpf" && record->getOperand(0) == old)
                    continue;
            }
            auto* cb = dyn_cast<CallBase>(u);
            if (!cb || !isa<CallInst, InvokeInst>(cb) || cb->getCalledFunction() != old ||
                cb->getFunctionType() != old->getFunctionType() || cb->isMustTailCall() ||
                cb->getAttributes().hasFnAttr(Attribute::AllocSize))
                fail("unexpected direct ABI use: " + old->getName());
            edges.push_back(cb);
        }
        for (auto* cb : edges)
        {
            IRBuilder<> b(cb);
            b.CreateStore(cb->getArgOperand(0), b.CreateThreadLocalAddress(cursor), true);
            SmallVector<Value*, 8> args;
            for (unsigned i = 1; i < cb->arg_size(); ++i)
                args.push_back(cb->getArgOperand(i));
            SmallVector<OperandBundleDef, 2> bundles;
            cb->getOperandBundlesAsDefs(bundles);
            CallBase* next;
            if (auto* invoke = dyn_cast<InvokeInst>(cb))
            {
                ++invokes;
                next = b.CreateInvoke(type, fn, invoke->getNormalDest(), invoke->getUnwindDest(), args, bundles);
            }
            else
            {
                ++calls;
                auto* call = b.CreateCall(type, fn, args, bundles);
                call->setTailCallKind(CallInst::TCK_NoTail);
                next = call;
            }
            next->setCallingConv(CallingConv::C);
            next->setAttributes(shifted(cb->getAttributes(), cb->arg_size()));
            next->copyMetadata(*cb);
            next->setDebugLoc(cb->getDebugLoc());
            next->takeName(cb);
            cb->replaceAllUsesWith(next);
            cb->eraseFromParent();
        }
        old->replaceAllUsesWith(fn);
        old->eraseFromParent();
    }
    errs() << m.getName() << " direct-methods=" << methods << " direct-calls=" << calls
           << " direct-invokes=" << invokes << "\n";
}
