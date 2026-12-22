// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The Win64 NativeAOT transport always uses one SEH filter followed by
// catchret. Managed filters/finally run as separate managed functions.
// LLVM 23 requires a landingpad token for exceptional gc.relocate. Expose
// the actual exceptional CFG to RS4GC with one such token per invoke, then
// lower the exceptional projections before restoring the SEH dispatch.
struct WinEH
{
    struct Edge
    {
        LandingPadInst* token;
        Value* filter;
    };
    SmallVector<Edge, 16> edges;
    unsigned spills = 0;

    static bool supported(Function& f)
    {
        if (f.hasPersonalityFn() && f.getPersonalityFn()->getName() != "__C_specific_handler")
            return false;
        for (auto& block : f)
        {
            auto* term = block.getTerminator();
            if (auto* invoke = dyn_cast<InvokeInst>(term))
            {
                if (!isa<CatchSwitchInst>(invoke->getUnwindDest()->getTerminator()) ||
                    invoke->getOperandBundle(LLVMContext::OB_deopt))
                    return false;
            }
            if (auto* sw = dyn_cast<CatchSwitchInst>(term))
            {
                if (!isa<ConstantTokenNone>(sw->getParentPad()) || sw->hasUnwindDest() ||
                    sw->getNumHandlers() != 1 || pred_empty(&block))
                    return false;
                for (auto* pred : predecessors(&block))
                    if (!isa<InvokeInst>(pred->getTerminator()))
                        return false;
                auto* handler = *sw->handler_begin();
                auto* pad = dyn_cast<CatchPadInst>(&handler->front());
                auto* ret = dyn_cast<CatchReturnInst>(handler->getTerminator());
                if (!pad || !ret || pad->getNextNode() != ret || pad->arg_size() != 1 ||
                    pad->getArgOperand(0)->getName() != "RhpLlvmExceptionFilter" || !pad->hasOneUse())
                    return false;
            }
            if (isa<CleanupReturnInst>(term) || isa<CleanupPadInst, LandingPadInst>(*block.getFirstNonPHIIt()))
                return false;
        }
        return true;
    }

    void prepare(Function& f)
    {
        SmallVector<CatchSwitchInst*, 4> dispatches;
        for (auto& block : f)
            if (auto* sw = dyn_cast<CatchSwitchInst>(block.getTerminator()))
                dispatches.push_back(sw);

        for (auto* sw : dispatches)
        {
            auto* join = sw->getParent();
            auto* handler = *sw->handler_begin();
            auto* pad = cast<CatchPadInst>(&handler->front());
            auto* target = cast<CatchReturnInst>(handler->getTerminator())->getSuccessor();
            SmallVector<BasicBlock*, 8> preds(predecessors(join));
            for (auto* pred : preds)
            {
                auto* temp = BasicBlock::Create(f.getContext(), "gc.unwind", &f, join);
                IRBuilder<> builder(temp);
                auto* lp = builder.CreateLandingPad(Type::getTokenTy(f.getContext()), 0, "gc.eh.token");
                lp->setCleanup(true);
                builder.CreateBr(join);
                join->replacePhiUsesWith(pred, temp);
                cast<InvokeInst>(pred->getTerminator())->setUnwindDest(temp);
                edges.push_back({lp, pad->getArgOperand(0)});
            }
            target->replacePhiUsesWith(handler, join);
            handler->dropAllReferences();
            sw->eraseFromParent();
            handler->eraseFromParent();
            IRBuilder<>(join).CreateBr(target);
        }
    }

    void restore()
    {
        struct Dispatch
        {
            BasicBlock* block = nullptr;
            SwitchInst* selector = nullptr;
            AllocaInst* key = nullptr;
        };
        MapVector<Function*, Dispatch> dispatches;
        for (auto edge : edges)
        {
            auto* lp = edge.token;
            auto* continuation = lp->getParent();
            auto& f = *lp->getFunction();
            auto* pred = continuation->getSinglePredecessor();
            if (!pred || !isa<InvokeInst>(pred->getTerminator()))
                fail("lost WinEH predecessor in " + f.getName());
            auto* invoke = cast<InvokeInst>(pred->getTerminator());
            IRBuilder<> entry(&*f.getEntryBlock().getFirstInsertionPt());
            IRBuilder<> before(invoke);
            DenseMap<Value*, AllocaInst*> slots;
            SmallVector<Value*, 8> pairs;
            auto slot = [&](Value* root) {
                if (!root->getType()->isPointerTy() || root->getType()->getPointerAddressSpace() != 1)
                    fail("unexpected WinEH root type in " + f.getName());
                auto& storage = slots[root];
                if (!storage)
                {
                    storage = entry.CreateAlloca(root->getType(), nullptr, "gc.eh.slot");
                    before.CreateStore(root, storage, true);
                }
                return storage;
            };

            // Move only projections used by the handler. Keep base/derived
            // aliases explicit. The deopt bundle transports the addresses of
            // these allocas through frame layout. fixObject converts them to
            // ordinary indirect root pairs in the final stack map.
            SmallVector<GCRelocateInst*, 8> relocates;
            for (auto* user : lp->users())
                relocates.push_back(cast<GCRelocateInst>(user));
            for (auto* reloc : relocates)
            {
                if (!reloc->use_empty())
                {
                    auto* base = slot(reloc->getBasePtr());
                    auto* derived = slot(reloc->getDerivedPtr());
                    pairs.push_back(base);
                    pairs.push_back(derived);
                    auto* reload = IRBuilder<>(reloc).CreateLoad(reloc->getType(), derived, true, "gc.eh.relocated");
                    reloc->replaceAllUsesWith(reload);
                    ++spills;
                }
                reloc->eraseFromParent();
            }
            lp->eraseFromParent();
            if (!pairs.empty())
            {
                auto* copy = CallBase::addOperandBundle(invoke, LLVMContext::OB_deopt,
                                                        OperandBundleDef("deopt", pairs), invoke);
                copy->takeName(invoke);
                invoke->replaceAllUsesWith(copy);
                invoke->eraseFromParent();
                invoke = cast<InvokeInst>(copy);
            }

            // LLVM 23 assigns the first SEH state to multiple different
            // statepoint invokes in the same function. The native filter is
            // identical for all of them. Use a single native handler and
            // select the correct managed successor after catchret.
            auto& dispatch = dispatches[&f];
            auto& ctx = f.getContext();
            if (!dispatch.block)
            {
                dispatch.block = BasicBlock::Create(ctx, "gc.dispatch", &f);
                auto* handler = BasicBlock::Create(ctx, "gc.seh", &f);
                auto* resume = BasicBlock::Create(ctx, "gc.resume", &f);
                auto* sw = IRBuilder<>(dispatch.block).CreateCatchSwitch(ConstantTokenNone::get(ctx), nullptr, 1);
                sw->addHandler(handler);
                IRBuilder<> builder(handler);
                auto* pad = builder.CreateCatchPad(sw, {edge.filter});
                builder.CreateCatchRet(pad, resume);
                builder.SetInsertPoint(resume);
                // The original invoke may have been the first instruction and
                // has just been replaced to add the spill operands.
                IRBuilder<> prologue(&*f.getEntryBlock().getFirstInsertionPt());
                dispatch.key = prologue.CreateAlloca(prologue.getInt32Ty(), nullptr, "gc.eh.edge");
                auto* id = builder.CreateLoad(builder.getInt32Ty(), dispatch.key, true);
                auto* invalid = BasicBlock::Create(ctx, "gc.invalid", &f);
                IRBuilder<>(invalid).CreateUnreachable();
                dispatch.selector = builder.CreateSwitch(id, invalid);
            }
            auto* number = ConstantInt::get(Type::getInt32Ty(ctx), dispatch.selector->getNumCases());
            IRBuilder<>(invoke).CreateStore(number, dispatch.key, true);
            dispatch.selector->addCase(number, continuation);
            continuation->replacePhiUsesWith(pred, dispatch.selector->getParent());
            invoke->setUnwindDest(dispatch.block);
        }

        // Sharing a native handler introduces syntactic paths between disjoint
        // try regions. Save non-GC temporaries that lose SSA dominance. Managed
        // roots must already have been lowered through the relocation slots.
        for (auto& it : dispatches)
        {
            Function& f = *it.first;
            DominatorTree dt(f);
            SmallVector<Instruction*, 8> save;
            for (auto& i : instructions(f))
            {
                for (auto& use : i.uses())
                {
                    if (!dt.dominates(&i, use))
                    {
                        if (i.getType()->isTokenTy() ||
                            (i.getType()->isPointerTy() && i.getType()->getPointerAddressSpace() == 1))
                            fail("unrelocated WinEH value in " + f.getName());
                        save.push_back(&i);
                        break;
                    }
                }
            }
            for (auto* i : save)
                DemoteRegToStack(*i, false, f.getEntryBlock().getFirstInsertionPt());
        }
    }
};
