// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Shared liveness test for explicit AS1 spills and final AS0 verification.
// For PHIs include the terminator of the incoming edge (possibly an invoke).
struct NativeCallLiveness
{
    DenseMap<Instruction*, unsigned> before;
    DenseMap<BasicBlock*, unsigned> totals;

    bool verify;
    const SmallPtrSetImpl<Function*>* safe;

    bool stops(Instruction& i) const
    {
        if (isa<GCStatepointInst>(i)) return true;
        auto* call = dyn_cast<CallBase>(&i);
        if (!call || isa<IntrinsicInst>(i)) return false;
        if ((verify || safe) && call->hasFnAttr("gc-leaf-function")) return false;
        if (safe && isa<CallInst>(call) && !call->hasOperandBundles() && !call->isMustTailCall())
            if (auto* target = call->getCalledFunction(); target && safe->contains(target))
                return false;
        return true;
    }

    explicit NativeCallLiveness(Function& f, bool verify = false, const SmallPtrSetImpl<Function*>* safe = nullptr)
        : verify(verify), safe(safe)
    {
        for (auto& bb : f)
        {
            unsigned epoch = 0;
            for (auto& i : bb)
            {
                before[&i] = epoch;
                if (stops(i))
                    ++epoch;
            }
            totals[&bb] = epoch;
        }
    }

    Use* crossing(Value& value, Function& f, Use* only = nullptr) const
    {
        auto* def = dyn_cast<Instruction>(&value);
        auto* origin = def ? def->getParent() : &f.getEntryBlock();
        unsigned after = def ? before.lookup(def) + stops(*def) : 0;
        SmallPtrSet<BasicBlock*, 16> visited;
        SmallVector<BasicBlock*, 16> pending;
        auto crosses = [&](BasicBlock* block, unsigned limit)
        {
            if (block == origin)
                return limit > after;
            if (limit)
                return true;
            if (visited.insert(block).second)
                for (auto* pred : predecessors(block))
                    pending.push_back(pred);
            return false;
        };
        for (auto& use : value.uses())
        {
            if (only && only != &use) continue;
            auto* user = cast<Instruction>(use.getUser());
            auto* phi = dyn_cast<PHINode>(user);
            auto* block = phi ? phi->getIncomingBlock(use) : user->getParent();
            if (crosses(block, phi ? totals.lookup(block) : before.lookup(user)))
                return &use;
            while (!pending.empty())
            {
                auto* pred = pending.pop_back_val();
                if (crosses(pred, totals.lookup(pred)))
                    return &use;
            }
        }
        return nullptr;
    }
};

// Recover base + displacement for two shapes produced by O2. Only retry
// functions rejected by the normal address analysis. The second pass must
// still prove that every memory use has a single relocatable managed base.
static void splitNativeAddressPhis(Function& f)
{
    // Split a loop-carried integer address into its invariant managed
    // base and a zero-based byte counter. The original ptrtoint still
    // supplies numeric comparisons. Only memory uses get a fresh base.
    SmallVector<PHINode*, 4> cursors;
    for (auto& bb : f)
        for (auto& phi : bb.phis())
            if (phi.getType()->isIntegerTy(64) && phi.getNumIncomingValues() == 2 &&
                !bb.isEHPad() && llvm::any_of(phi.incoming_values(), [](Value* v) { return isa<PtrToIntInst>(v); }))
                cursors.push_back(&phi);
    if (!cursors.empty())
    {
        DominatorTree dt(f);
        for (auto* phi : cursors)
        {
            unsigned entry = isa<PtrToIntInst>(phi->getIncomingValue(0)) ? 0 : 1;
            auto* base = cast<PtrToIntInst>(phi->getIncomingValue(entry));
            auto* inc = dyn_cast<BinaryOperator>(phi->getIncomingValue(1 - entry));
            if (!inc || inc->getOpcode() != Instruction::Add || inc->getOperand(0) != phi ||
                !isa<ConstantInt>(inc->getOperand(1)) || inc->hasNoSignedWrap() || inc->hasNoUnsignedWrap() ||
                base->getSrcTy()->getPointerAddressSpace() != 1 || !dt.dominates(base, phi) ||
                !dt.dominates(phi->getParent(), phi->getIncomingBlock(1 - entry))) continue;
            auto* delta = PHINode::Create(phi->getType(), 2, "cursor.delta", phi->getIterator());
            delta->addIncoming(ConstantInt::get(phi->getType(), 0), phi->getIncomingBlock(entry));
            auto* next = BinaryOperator::CreateAdd(delta, inc->getOperand(1), "cursor.next", inc->getIterator());
            delta->addIncoming(next, phi->getIncomingBlock(1 - entry));
            auto* addr = BinaryOperator::CreateAdd(base, delta, "cursor.address", phi->getParent()->getFirstInsertionPt());
            phi->replaceAllUsesWith(addr);
            phi->eraseFromParent();
        }
    }
    // A merged field load is unambiguous only for the same SSA base.
    // Leave integer comparisons and any other users of the PHI intact.
    for (auto& i : instructions(f))
    {
        auto* raw = dyn_cast<IntToPtrInst>(&i);
        if (!raw || !raw->hasOneUse() || !raw->getSrcTy()->isIntegerTy(64) ||
            raw->getAddressSpace() != 0) continue;
        if (!isa<LoadInst>(raw->user_back())) continue;
        auto* phi = dyn_cast<PHINode>(raw->getOperand(0));
        if (!phi || phi->getNumIncomingValues() != 2) continue;
        auto* a = dyn_cast<BinaryOperator>(phi->getIncomingValue(0));
        auto* b = dyn_cast<BinaryOperator>(phi->getIncomingValue(1));
        if (!a || !b || a->getOpcode() != Instruction::Add || b->getOpcode() != Instruction::Add ||
            !isa<ConstantInt>(a->getOperand(1)) || !isa<ConstantInt>(b->getOperand(1)) ||
            a->getOperand(0) != b->getOperand(0)) continue;
        auto* base = dyn_cast<PtrToIntInst>(a->getOperand(0));
        if (!base || base->getSrcTy()->getPointerAddressSpace() != 1) continue;
        auto* delta = PHINode::Create(phi->getType(), 2, "field.delta", phi->getIterator());
        delta->addIncoming(a->getOperand(1), phi->getIncomingBlock(0));
        delta->addIncoming(b->getOperand(1), phi->getIncomingBlock(1));
        raw->setOperand(0, BinaryOperator::CreateAdd(base, delta, "field.address", raw->getIterator()));
    }
}

// Integer addresses can survive LICM even when a pinned local is cleared
// before a poll and assigned again on the next iteration (ObjectHeader).
// Rebuild the address for memory accesses only. Integer observations of an
// address, e.g. its alignment or identity before the call, must not change.
static bool tryProcessIntegerAddresses(Function& f, bool verifyOnly)
{
    if (llvm::none_of(instructions(f), [](Instruction& i) { return isa<IntToPtrInst>(i); }))
        return true;
    // Each step names the operand that carries the managed address.
    // InstCombine may commute add %address, %offset to add %offset, %address.
    // Accept an integer parameter as a scalar offset in addition to the
    // existing constants. Do not guess which of two derived values is a base.
    struct Step { Instruction* op; unsigned base; };
    using Recipe = SmallVector<Step, 4>;
    SmallVector<std::pair<Use*, Recipe>, 8> candidates;
    SmallVector<Use*, 4> unsupported;
    // Keep the original SSA offset, including widened indices computed
    // from scalar fields (e.g. MethodTable). Do not reload those fields
    // after a collection or accept another pointer disguised as an offset.
    auto displacement = [](Value* v) {
        SmallVector<Value*, 8> pending{v};
        SmallPtrSet<Value*, 16> seen;
        while (!pending.empty())
        {
            Value* current = pending.pop_back_val();
            if (!current->getType()->isIntegerTy()) return false;
            if (isa<ConstantInt, Argument>(current) || !seen.insert(current).second) continue;
            if (auto* phi = dyn_cast<PHINode>(current))
            {
                for (auto& incoming : phi->incoming_values())
                {
                    if (isa<ConstantInt>(incoming)) continue;
                    auto* op = dyn_cast<BinaryOperator>(incoming.get());
                    if (!op || op->getOpcode() != Instruction::Add || op->getOperand(0) != phi ||
                        !isa<ConstantInt>(op->getOperand(1))) return false;
                }
                continue;
            }
            if (isa<LoadInst>(current) && current->getType()->getIntegerBitWidth() < 64) continue;
            if (!isa<SExtInst, ZExtInst, BinaryOperator, SelectInst>(current)) return false;
            for (auto& input : cast<Instruction>(current)->operands())
                if (!isa<SelectInst>(current) || input.getOperandNo() != 0)
                    pending.push_back(input.get());
        }
        return true;
    };
    for (auto& i : instructions(f))
    {
        if (!isa<LoadInst, StoreInst, AtomicCmpXchgInst, AtomicRMWInst, MemIntrinsic>(i))
            continue;
        auto inspect = [&](Use& address)
        {
            Value* value = address.get();
            if (value->getType()->getPointerAddressSpace() != 0)
                return;
            Recipe steps;
            while (auto* gep = dyn_cast<GetElementPtrInst>(value))
            {
                steps.push_back({gep, 0});
                value = gep->getPointerOperand();
            }
            auto* raw = dyn_cast<IntToPtrInst>(value);
            if (!raw || !raw->getSrcTy()->isIntegerTy(64))
                return;
            steps.push_back({raw, 0});
            value = raw->getOperand(0);
            while (auto* op = dyn_cast<BinaryOperator>(value))
            {
                unsigned input = 0;
                if (op->getOpcode() != Instruction::Add && op->getOpcode() != Instruction::Sub)
                {
                    unsupported.push_back(&address);
                    return;
                }
                if (!displacement(op->getOperand(1)))
                {
                    if (op->getOpcode() != Instruction::Add || !displacement(op->getOperand(0)))
                    {
                        unsupported.push_back(&address);
                        return;
                    }
                    input = 1;
                }
                steps.push_back({op, input});
                value = op->getOperand(input);
            }
            auto* base = dyn_cast<PtrToIntInst>(value);
            if (!base || base->getSrcTy()->getPointerAddressSpace() != 1)
            {
                if (isa<PHINode, SelectInst, FreezeInst, CastInst>(value))
                    unsupported.push_back(&address);
                return;
            }
            steps.push_back({base, 0});
            candidates.emplace_back(&address, std::move(steps));
        };
        inspect(i.getOperandUse(isa<StoreInst>(i) ? 1 : 0));
        if (isa<MemTransferInst>(i))
            inspect(i.getOperandUse(1));
    }
    if (candidates.empty() && unsupported.empty()) return true;
    NativeCallLiveness calls(f, true);
    // The GC map cannot detect a missing root. For unsupported arithmetic
    // trace the data edges back to a managed ptrtoint, tracking whether any
    // edge crossed a collection. Numeric observations alone are not uses
    // as a memory address. Do not follow load addresses or select conditions.
    for (Use* use : unsupported)
    {
        SmallVector<std::pair<Use*, bool>, 8> pending{{use, false}};
        SmallPtrSet<Instruction*, 16> seen[2];
        while (!pending.empty())
        {
            auto [edge, past] = pending.pop_back_val();
            auto* op = dyn_cast<Instruction>(edge->get());
            if (!op) continue;
            bool crosses = past || calls.crossing(*op, f, edge);
            if (!seen[crosses].insert(op).second) continue;
            if (auto* ptr = dyn_cast<PtrToIntInst>(op))
            {
                if (crosses && ptr->getSrcTy()->getPointerAddressSpace() == 1)
                    return false;
                continue;
            }
            if (isa<GetElementPtrInst>(op))
                pending.emplace_back(&op->getOperandUse(0), crosses);
            else if (isa<BinaryOperator, CastInst, PHINode, SelectInst, FreezeInst>(op))
                for (auto& input : op->operands())
                    if (!isa<SelectInst>(op) || input.getOperandNo() != 0)
                        pending.emplace_back(&input, crosses);
        }
    }
    SmallVector<WeakTrackingVH, 8> unused;
    for (auto& [use, steps] : candidates)
    {
        Use* edge = use;
        bool crosses = false;
        for (auto [step, input] : steps)
        {
            if (calls.crossing(*step, f, edge))
            {
                crosses = true;
                break;
            }
            edge = &step->getOperandUse(input);
        }
        if (!crosses) continue;
        if (verifyOnly)
        {
            errs() << "unrelocated integer address in " << f.getName()
                   << "\n  definition: " << *steps.back().op << "\n  use: " << *use->getUser() << "\n";
            fail("raw managed address crosses a GC call");
        }
        Value* current = steps.back().op->getOperand(0);
        for (auto [step, input] : llvm::reverse(steps))
        {
            auto* copy = step->clone();
            copy->setOperand(input, current);
            if (auto* op = dyn_cast<BinaryOperator>(copy))
            {
                op->setHasNoUnsignedWrap(false);
                op->setHasNoSignedWrap(false);
            }
            copy->insertBefore(cast<Instruction>(use->getUser())->getIterator());
            current = copy;
        }
        use->set(current);
        if (steps.front().op->use_empty())
            unused.emplace_back(steps.front().op);
    }
    if (!unused.empty()) RecursivelyDeleteTriviallyDeadInstructions(unused);
    return true;
}

static void processIntegerAddresses(Function& f, bool verifyOnly)
{
    if (tryProcessIntegerAddresses(f, verifyOnly)) return;
    if (!verifyOnly)
    {
        splitNativeAddressPhis(f);
        if (tryProcessIntegerAddresses(f, false)) return;
    }
    fail("ambiguous integer managed address crosses a GC call in " + f.getName());
}

// The stack map census starts from gc.relocate. It cannot detect a missing
// relocate when an AS0 alias, invisible to RS4GC, survives the call instead.
static void verifyNativeAddresses(Function& f)
{
    processIntegerAddresses(f, true);
    SmallVector<Instruction*, 16> work;
    for (auto& i : instructions(f))
        if (auto* a = dyn_cast<AddrSpaceCastInst>(&i))
            if (a->getSrcAddressSpace() == 1 && a->getDestAddressSpace() == 0)
                work.push_back(a);
    if (work.empty()) return;
    NativeCallLiveness calls(f, true);
    SmallPtrSet<Instruction*, 16> seen;
    for (size_t j = 0; j < work.size(); ++j)
    {
        auto* def = work[j];
        if (auto* bad = calls.crossing(*def, f))
        {
            errs() << "unrelocated AS0 address in " << f.getName() << "\n  definition: ";
            def->getParent()->printAsOperand(errs(), false);
            errs() << " " << *def << "\n  use: ";
            auto* user = cast<Instruction>(bad->getUser());
            user->getParent()->printAsOperand(errs(), false);
            errs() << " " << *user << "\n";
            fail("raw managed address crosses a GC call");
        }
        for (auto* u : def->users())
        {
            auto* i = cast<Instruction>(u);
            if (isa<GetElementPtrInst, PHINode, SelectInst, FreezeInst, BitCastInst>(i) &&
                i->getType()->isPointerTy() && i->getType()->getPointerAddressSpace() == 0 &&
                seen.insert(i).second)
                work.push_back(i);
        }
    }
}

// Clang may hoist an AS1 -> AS0 cast out of a loop, in particular the
// destination of RhpAssignRef. A raw pointer across a statepoint is not
// relocated. Keep the AS1 operand live up to each use so RS4GC (or the
// explicit reload path below) can relocate the base before the conversion.
static void materializeNativeAddresses(Function& f)
{
    processIntegerAddresses(f, false);
    SmallVector<Instruction*, 16> addresses;
    for (auto& i : instructions(f))
        if (auto* a = dyn_cast<AddrSpaceCastInst>(&i))
            if (a->getSrcAddressSpace() == 1 && a->getDestAddressSpace() == 0)
                addresses.push_back(a);

    // Clone from the outermost GEP back to its cast, keeping the original
    // element type, flags and variable indices. The only value crossing a
    // collection is then the AS1 base, even on the explicit spill path.
    for (size_t j = 0; j < addresses.size(); ++j)
        for (auto* u : addresses[j]->users())
            if (auto* gep = dyn_cast<GetElementPtrInst>(u))
                if (gep->getPointerOperand() == addresses[j])
                    addresses.push_back(gep);
    for (auto* address : llvm::reverse(addresses))
    {
        DenseMap<Instruction*, Instruction*> copies;
        while (!address->use_empty())
        {
            auto& use = *address->use_begin();
            auto* before = cast<Instruction>(use.getUser());
            if (auto* phi = dyn_cast<PHINode>(before))
                before = phi->getIncomingBlock(use)->getTerminator();
            // Multiple edges from the same block must have the same PHI value.
            auto*& local = copies[before];
            if (!local)
            {
                local = address->clone();
                local->insertBefore(before->getIterator());
            }
            use.set(local);
        }
        address->eraseFromParent();
    }
}

static bool variableNativeFrame(Function& f)
{
    return llvm::any_of(instructions(f), [](const Instruction& i) {
        auto* a = dyn_cast<AllocaInst>(&i);
        return a && (!a->isStaticAlloca() || a->getAlign() > Align(16));
    });
}

// A native callback can collect while the dynamic caller's RBP is hidden
// by unmanaged code. Publish the exact frame token for those transitions
// and polls even when the caller has no stress instrumentation.
static void instrumentFrameAnchors(Function& f, Value* token)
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
    if (calls.empty() || (!stress && !variableNativeFrame(f)))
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
    if (stress)
        PhysicalLocals::reserveCalls(f, stress, ".llvmpv", "dotnet.frame-stress");
    if (polls)
        PhysicalLocals::reserveCalls(f, polls, ".llvmpq", "dotnet.frame-poll");
    if (native)
        PhysicalLocals::reserveCalls(f, native, ".llvmpn", "dotnet.frame-pinvoke");
}

// All of these private AS1 spills are reported as interior roots. Never
// pool them with typed LSSA homes, explicit pins or RS4GC spill pairs.
static void shareNativeSlots(Function& f, SmallVectorImpl<AllocaInst*>& slots)
{
    unsigned n = slots.size();
    if (n < 2)
        return;
    DenseMap<Value*, unsigned> number;
    for (unsigned i = 0; i < n; ++i)
    {
        for (auto& use : slots[i]->uses())
            if (!isa<LoadInst>(use.getUser()) &&
                !(isa<StoreInst>(use.getUser()) && use.getOperandNo() == StoreInst::getPointerOperandIndex()))
                fail("escaped native spill: " + f.getName());
        number[slots[i]] = i;
    }
    struct Access { unsigned slot; bool write; };
    struct Block
    {
        SmallVector<Access, 8> accesses;
        BitVector boundary;
        bool queued = true;
    };
    DenseMap<BasicBlock*, Block> blocks;
    SmallVector<BasicBlock*, 32> work;
    for (auto& bb : f)
    {
        auto& b = blocks[&bb];
        b.boundary.resize(n);
        work.push_back(&bb);
        for (auto& i : bb)
        {
            auto* ld = dyn_cast<LoadInst>(&i);
            auto* st = dyn_cast<StoreInst>(&i);
            if (!ld && !st) continue;
            auto it = number.find(ld ? ld->getPointerOperand() : st->getPointerOperand());
            if (it != number.end())
                b.accesses.push_back({it->second, st != nullptr});
        }
    }

    // At every store, the written slot interferes with all slots whose
    // contents must survive the store, even if the new value is dead.
    // Propagate through all successors, including backedges and WinEH.
    SmallVector<BitVector, 16> conflicts(n, BitVector(n));
    while (!work.empty())
    {
        auto* bb = work.pop_back_val();
        auto& b = blocks.find(bb)->second;
        b.queued = false;
        BitVector live = b.boundary;
        for (auto a : llvm::reverse(b.accesses))
        {
            if (a.write)
            {
                live.reset(a.slot);
                conflicts[a.slot] |= live;
            }
            else
                live.set(a.slot);
        }
        for (auto* pred : predecessors(bb))
        {
            auto& prev = blocks.find(pred)->second;
            if (!live.test(prev.boundary)) continue; // no new live bits
            prev.boundary |= live;
            if (!prev.queued)
            {
                work.push_back(pred);
                prev.queued = true;
            }
        }
    }
    for (unsigned i = 0; i < n; ++i)
        for (unsigned j : conflicts[i].set_bits())
            conflicts[j].set(i);

    // Use stable first-fit colors. A separate forward check below proves
    // that every remaining load still reads the original logical slot.
    SmallVector<unsigned, 16> colors;
    SmallVector<AllocaInst*, 16> physical;
    BitVector used(n);
    for (unsigned i = 0; i < n; ++i)
    {
        used.reset();
        for (unsigned j : conflicts[i].set_bits())
            if (j < i) used.set(colors[j]);
        unsigned color = used.find_first_unset();
        colors.push_back(color);
        if (color == physical.size())
            physical.push_back(slots[i]);
    }
    if (physical.size() == n)
        return;
    // Track logical values that may have been overwritten. Every write
    // invalidates all other members of its color, even on a single path.
    SmallVector<BitVector, 16> members(physical.size(), BitVector(n));
    for (unsigned i = 0; i < n; ++i)
        members[colors[i]].set(i);
    for (auto& bb : f)
    {
        auto& b = blocks.find(&bb)->second;
        b.boundary.reset();
        b.queued = true;
        work.push_back(&bb);
    }
    while (!work.empty())
    {
        auto* bb = work.pop_back_val();
        auto& b = blocks.find(bb)->second;
        b.queued = false;
        BitVector overwritten = b.boundary;
        for (auto a : b.accesses)
        {
            if (a.write)
            {
                overwritten |= members[colors[a.slot]];
                overwritten.reset(a.slot);
            }
            else if (overwritten[a.slot])
                fail("overlapping native spills: " + f.getName());
        }
        for (auto* succ : successors(bb))
        {
            auto& next = blocks.find(succ)->second;
            if (!overwritten.test(next.boundary)) continue;
            next.boundary |= overwritten;
            if (!next.queued)
            {
                work.push_back(succ);
                next.queued = true;
            }
        }
    }
    for (unsigned i = 0; i < n; ++i)
        if (slots[i] != physical[colors[i]])
        {
            slots[i]->replaceAllUsesWith(physical[colors[i]]);
            slots[i]->eraseFromParent();
        }
    f.addFnAttr("dotnet.shared-spills", std::to_string(n - physical.size()));
    slots.assign(physical.begin(), physical.end());
}

// LSSA can leave a copy of a reference in a nonvolatile register. For
// functions outside RS4GC give long-lived AS1 values an addressable home
// and reload on use. A use on a phi edge belongs to its predecessor.
static SmallVector<AllocaInst*, 16> reloadNativeValues(Function& f, const SmallPtrSetImpl<Function*>* safe)
{
    SmallVector<AllocaInst*, 16> slots;
    if (f.hasGC() || f.hasFnAttribute("dotnet.native-filter"))
        return slots;
    auto* entry = &*f.getEntryBlock().getFirstInsertionPt();
    SmallVector<Value*, 16> live;
    NativeCallLiveness calls(f, false, safe);
    auto consider = [&](Value& value)
    {
        if (value.getType()->isPointerTy() && value.getType()->getPointerAddressSpace() == 1 &&
            calls.crossing(value, f))
            live.push_back(&value);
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
    // Only the private AS1 spill allocas participate. No use of them
    // escapes before we replace their addresses with native frame slots.
    // Between calls, an earlier reload or the defining store is current.
    SmallPtrSet<Value*, 16> privateSlots(slots.begin(), slots.end());
    unsigned removed = 0, kept = 0;
    for (auto& bb : f)
    {
        DenseMap<Value*, Value*> current;
        for (auto& i : make_early_inc_range(bb))
        {
            if (calls.stops(i))
                current.clear();
            else if (auto* s = dyn_cast<StoreInst>(&i))
            {
                if (privateSlots.contains(s->getPointerOperand()))
                    current[s->getPointerOperand()] = s->getValueOperand();
            }
            else if (auto* ld = dyn_cast<LoadInst>(&i); ld && privateSlots.contains(ld->getPointerOperand()))
            {
                auto*& known = current[ld->getPointerOperand()];
                if (known)
                {
                    ld->replaceAllUsesWith(known);
                    ld->eraseFromParent();
                    ++removed;
                }
                else
                {
                    known = ld;
                    ++kept;
                }
            }
        }
    }
    // At a join forward only an identical SSA definition arriving on all
    // paths. An unseen predecessor (including a loop backedge) contributes
    // no facts. Every potential collection kills the entire register cache.
    unsigned forwarded = 0;
    if (kept)
    {
        using Available = DenseMap<Value*, Value*>;
        DenseMap<BasicBlock*, Available> exitValues;
        for (auto* bb : ReversePostOrderTraversal<Function*>(&f))
        {
            Available values;
            bool first = true;
            for (auto* pred : predecessors(bb))
            {
                auto it = exitValues.find(pred);
                if (it == exitValues.end())
                {
                    values.clear();
                    break;
                }
                if (first)
                    values = it->second;
                else
                {
                    SmallVector<Value*, 8> stale;
                    for (auto [slot, value] : values)
                        if (it->second.lookup(slot) != value) stale.push_back(slot);
                    for (auto* slot : stale) values.erase(slot);
                }
                first = false;
                if (values.empty()) break;
            }
            for (auto& i : make_early_inc_range(*bb))
            {
                if (calls.stops(i))
                    values.clear();
                else if (auto* st = dyn_cast<StoreInst>(&i))
                {
                    if (privateSlots.contains(st->getPointerOperand()))
                        values[st->getPointerOperand()] = st->getValueOperand();
                }
                else if (auto* ld = dyn_cast<LoadInst>(&i); ld && privateSlots.contains(ld->getPointerOperand()))
                {
                    auto*& known = values[ld->getPointerOperand()];
                    if (!known)
                        known = ld;
                    else
                    {
                        ld->replaceAllUsesWith(known);
                        ld->eraseFromParent();
                        ++forwarded;
                        --kept;
                    }
                }
            }
            exitValues.try_emplace(bb, std::move(values));
        }
    }
    if (forwarded)
        f.addFnAttr("dotnet.forwarded-reloads", std::to_string(forwarded));
    if (removed || kept || forwarded)
        f.addFnAttr("dotnet.reloads", std::to_string(kept) + "/" + std::to_string(removed));
    shareNativeSlots(f, slots);
    return slots;
}

// An AS0 allocation frontier is not a movable root. Mark the conversion
// after initialization as a fresh object definition. Keeping this marker
// effectful prevents hoisting it above the allocation check. RS4GC sees
// an ordinary AS1 result and can relocate it across later safepoints.
static void markNativeAllocation(Function& f)
{
    unsigned fast = 0;
    for (auto& bb : f)
    {
        auto* ret = dyn_cast<ReturnInst>(bb.getTerminator());
        if (!ret) continue;
        auto* cast = dyn_cast<AddrSpaceCastInst>(ret->getReturnValue());
        if (!cast) continue;
        if (cast->getSrcAddressSpace() != 0 || cast->getDestAddressSpace() != 1 ||
            !cast->hasOneUse() || cast->getParent() != &bb)
            fail("invalid fast allocation result");
        IRBuilder<> b(cast);
        auto marker = f.getParent()->getOrInsertFunction("dotnet.allocated", b.getPtrTy(1), b.getPtrTy());
        auto* fn = llvm::cast<Function>(marker.getCallee());
        fn->addFnAttr("gc-leaf-function");
        fn->setDoesNotThrow();
        cast->replaceAllUsesWith(b.CreateCall(marker, {cast->getOperand(0)}));
        cast->eraseFromParent();
        ++fast;
    }
    if (fast != 1) fail("expected one initialized allocation");
}

static void restoreNativeAllocations(Module& m)
{
    auto* fn = m.getFunction("dotnet.allocated");
    if (!fn) return;
    unsigned sites = 0;
    while (!fn->use_empty())
    {
        auto* call = dyn_cast<CallInst>(fn->user_back());
        if (!call || call->getCalledFunction() != fn)
            fail("invalid typed allocation marker");
        IRBuilder<> b(call);
        call->replaceAllUsesWith(b.CreateAddrSpaceCast(call->getArgOperand(0), b.getPtrTy(1)));
        call->eraseFromParent();
        ++sites;
    }
    fn->eraseFromParent();
    errs() << "inline-allocations=" << sites << "\n";
}

// Keep the typed store as a call throughout O2. Early expansion lets PRE
// carry the raw card address in an AS0 PHI across unrelated allocations.
// After O2, inline the non-collecting fragment before address repair/RS4GC.
static void prepareNativeBarriers(Module& m)
{
    for (StringRef name : {"RhpAssignRef.inline", "RhpCheckedAssignRef.inline"})
        if (auto* f = m.getFunction(name))
        {
            if (!f->hasLocalLinkage() || !f->hasFnAttribute(Attribute::AlwaysInline) ||
                f->arg_size() != 2 || f->getArg(1)->getType() != PointerType::get(m.getContext(), 1))
                fail("invalid typed barrier: " + name);
            f->removeFnAttr(Attribute::AlwaysInline);
            f->addFnAttr(Attribute::NoInline);
            f->addFnAttr("dotnet.inline-barrier");
            f->addFnAttr("gc-leaf-function");
        }
}

// A byte copy of a value must not touch padding or a managed reference.
// Accept only contiguous layouts with exact, byte-sized scalar leaves.
static bool plainCopyType(Type* t, const DataLayout& dl)
{
    if (auto* st = dyn_cast<StructType>(t))
    {
        if (st->isOpaque() || dl.getStructLayout(st)->hasPadding()) return false;
        for (auto* field : st->elements())
            if (!plainCopyType(field, dl)) return false;
        return true;
    }
    if (auto* at = dyn_cast<ArrayType>(t))
        return plainCopyType(at->getElementType(), dl);
    return t->isFloatTy() || t->isDoubleTy() ||
           t->isIntegerTy(8) || t->isIntegerTy(16) || t->isIntegerTy(32) || t->isIntegerTy(64);
}

// Permit address calculations and a direct guard (e.g. the receiver null
// check). Never sink a read across a call, another access or a merge.
static bool simpleCopyPath(LoadInst* load, StoreInst* store)
{
    bool guard = false;
    for (auto* i = load->getNextNode(); i; i = i->getNextNode())
    {
        if (i == store) return true;
        if (auto* br = dyn_cast<BranchInst>(i))
        {
            if (guard || store->getParent()->getSinglePredecessor() != br->getParent()) return false;
            guard = true;
            i = &store->getParent()->front();
            if (i == store) return true;
        }
        if (!isa<GetElementPtrInst, CastInst, ICmpInst>(i)) return false;
    }
    return false;
}

static void compactNativeCopies(Module& m, unsigned minimum)
{
    const auto& dl = m.getDataLayout();
    unsigned total = 0;
    for (auto& f : m)
    {
        if (!f.hasFnAttribute("dotnet.win64-v4") || f.isDeclaration()) continue;
        SmallVector<StoreInst*, 8> stores;
        for (auto& i : instructions(f))
        {
            auto* store = dyn_cast<StoreInst>(&i);
            if (!store || !store->isSimple()) continue;
            auto* load = dyn_cast<LoadInst>(store->getValueOperand());
            if (!load || !load->isSimple() || !load->hasOneUse()) continue;
            auto* t = load->getType();
            if (t->isAggregateType() && t->isSized() && plainCopyType(t, dl) &&
                dl.getTypeStoreSize(t) >= minimum && simpleCopyPath(load, store))
                stores.push_back(store);
        }
        uint64_t bytes = 0;
        for (auto* store : stores)
        {
            auto* load = cast<LoadInst>(store->getValueOperand());
            uint64_t n = dl.getTypeStoreSize(load->getType()).getFixedValue();
            IRBuilder<> builder(store);
            builder.CreateMemMove(store->getPointerOperand(), store->getAlign(),
                                  load->getPointerOperand(), load->getAlign(), n);
            bytes += n;
            store->eraseFromParent();
            load->eraseFromParent();
        }
        total += stores.size();
        if (!stores.empty())
            errs() << "copy " << stores.size() << " " << bytes << " " << f.getName() << "\n";
    }
    errs() << "compact-copies=" << total << "\n";
}

static void expandNativeBarriers(Module& m, unsigned threshold)
{
    unsigned sites = 0, shared = 0;
    DenseMap<Function*, unsigned> count;
    if (threshold)
        for (auto& f : m)
            if (f.hasFnAttribute("dotnet.inline-barrier"))
                for (auto* u : f.users())
                    if (auto* call = dyn_cast<CallBase>(u))
                        ++count[call->getFunction()];
    for (auto& f : make_early_inc_range(m))
    {
        if (!f.hasFnAttribute("dotnet.inline-barrier")) continue;
        if (!f.hasLocalLinkage() || f.isDeclaration()) fail("missing typed barrier body");
        for (auto& i : instructions(f))
            if (auto* call = dyn_cast<CallBase>(&i); call && !isa<IntrinsicInst>(i) &&
                !call->hasFnAttr("gc-leaf-function"))
                fail("collecting edge in write barrier: " + f.getName());
        SmallVector<CallBase*, 32> expand;
        for (auto* u : f.users())
        {
            auto* site = dyn_cast<CallBase>(u);
            if (!site || site->getCalledFunction() != &f)
                fail("indirect use of typed barrier");
            if (threshold && count.lookup(site->getFunction()) >= threshold)
                ++shared;
            else
                expand.push_back(site);
        }
        f.removeFnAttr(Attribute::NoInline);
        for (auto* site : expand)
        {
            InlineFunctionInfo info;
            auto result = InlineFunction(*site, info);
            if (!result.isSuccess())
                fail(Twine("cannot expand typed barrier: ") + result.getFailureReason());
            ++sites;
        }
        if (f.use_empty())
            f.eraseFromParent();
        else
        {
            if (!threshold || !f.hasFnAttribute("gc-leaf-function"))
                fail("unverified shared barrier");
            f.removeFnAttr("dotnet.inline-barrier");
            f.addFnAttr(Attribute::NoInline);
            f.addFnAttr("dotnet.shared-barrier");
            f.setName((f.getName() + ".shared").str());
        }
    }
    if (threshold) errs() << "shared-barriers=" << shared << "\n";
    errs() << "inline-barriers=" << sites << "\n";
}

// A frameless leaf cannot contribute a second frame marker or an unwind
// token to its caller. Check after managed-edge lowering, when the body
// and the final signature are both available. Keep all user NoInline flags.
static bool nativeChainCandidate(Function& f, bool forInlining, SmallVectorImpl<Function*>& deps)
{
    if (f.isDeclaration() || !f.hasFnAttribute("dotnet.win64-v4") || f.isVarArg() || f.hasPersonalityFn() ||
        (forInlining && f.hasFnAttribute(Attribute::NoInline)) ||
        f.hasFnAttribute(Attribute::OptimizeNone) || f.hasFnAttribute("dotnet.reverse-entry") ||
        f.hasFnAttribute("dotnet.native-filter") || f.hasFnAttribute("dotnet.parent-context") ||
        f.getFnAttribute("dotnet.native-size").getValueAsString() != "0")
        return false;
    for (auto& bb : f)
    {
        if (bb.isEHPad() || bb.hasAddressTaken()) return false;
        for (auto& i : bb)
        {
            if (auto* call = dyn_cast<CallInst>(&i))
            {
                auto* target = call->getCalledFunction();
                if (!target || target->isDeclaration() || target->isInterposable() ||
                    target->getCallingConv() != call->getCallingConv() || call->hasOperandBundles() ||
                    call->isMustTailCall() || (forInlining && call->hasFnAttr(Attribute::NoInline)))
                    return false;
                deps.push_back(target);
                continue;
            }
            if (isa<CallBase, AllocaInst, IndirectBrInst, ResumeInst, AddrSpaceCastInst,
                    IntToPtrInst, PtrToIntInst>(i))
                return false;
            // Explicit spill forwarding uses a stricter proof. No memory
            // accesses, traps, branches, polls, or implicit transitions.
            if (!forInlining && !isa<ReturnInst, GetElementPtrInst, ICmpInst, SelectInst,
                                     TruncInst, ZExtInst, SExtInst, BitCastInst, FreezeInst>(i) &&
                (!isa<BinaryOperator>(i) || !i.getType()->isIntegerTy() ||
                 i.getOpcode() == Instruction::SDiv || i.getOpcode() == Instruction::UDiv ||
                 i.getOpcode() == Instruction::SRem || i.getOpcode() == Instruction::URem))
                return false;
        }
    }
    return true;
}

// Resolve after all symbol replacements. A dependency on a rejected
// definition or a cycle keeps the entire upstream chain unproven.
static void proveNativeChains(Module& m, SmallPtrSetImpl<Function*>& safe, bool forInlining, bool transitive)
{
    DenseMap<Function*, unsigned> pending;
    DenseMap<Function*, SmallVector<Function*, 2>> callers;
    SmallVector<Function*, 64> ready;
    SmallVector<Function*, 4> deps;
    for (auto& f : m)
    {
        if (forInlining && !f.hasFnAttribute("dotnet.inline-candidate")) continue;
        if (!forInlining && f.isInterposable()) continue;
        deps.clear();
        if (!nativeChainCandidate(f, forInlining, deps)) continue;
        if (deps.empty()) ready.push_back(&f);
        else if (transitive)
        {
            pending[&f] = deps.size();
            for (auto* target : deps) callers[target].push_back(&f);
        }
    }
    unsigned leaves = ready.size();
    while (!ready.empty())
    {
        auto* f = ready.pop_back_val();
        safe.insert(f);
        auto it = callers.find(f);
        if (it != callers.end())
            for (auto* caller : it->second)
                if (!--pending[caller]) ready.push_back(caller);
    }
    if (transitive)
        errs() << (forInlining ? "inline-chains=" : "nogc-chains=") << safe.size() - leaves
               << (forInlining ? " inline-base=" : " nogc-base=") << leaves << "\n";
}

// Win64 v4. LSSA supplies the local layout, not a separate stack. All
// references to an addressable method (including data and aliases) retain
// its original symbol. Only managed edges lose argument zero. An unmanaged
// calli can have the same IR type and must retain its first real parameter.
static void nativeAbi(Module& m, bool transitive = false)
{
    prepareNativeBarriers(m);
    auto& ctx = m.getContext();
    unsigned edges = 0, indirect = 0, invokes = 0, filters = 0, reverse = 0, parents = 0;
    unsigned bodies = 0, globals = 0, eligible = 0, allocators = 0;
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
            // The unoptimized data emitter copies p0 through local allocas.
            // Expose forwarding edges without running the default O2 pipeline.
            SmallVector<AllocaInst*, 8> args;
            for (auto& i : f.getEntryBlock())
                if (auto* a = dyn_cast<AllocaInst>(&i); a && isAllocaPromotable(a))
                    args.push_back(a);
            if (!args.empty())
            {
                DominatorTree dt(f);
                PromoteMemToReg(args, dt);
            }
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
            IRBuilder<> b(&*f->getEntryBlock().getFirstInsertionPt());
            Value* frame = PoisonValue::get(b.getPtrTy());
            if (callback || !f->getArg(0)->use_empty())
            {
                auto* storage = b.CreateAlloca(ArrayType::get(b.getInt8Ty(), bytes + 24 + (callback ? 32 : 0)),
                                               nullptr, "native.storage");
                storage->setAlignment(Align(16));
                auto marker = m.getOrInsertFunction("dotnet.frame.address", b.getPtrTy(), b.getPtrTy());
                auto* fn = cast<Function>(marker.getCallee());
                fn->setDoesNotAccessMemory();
                fn->setDoesNotThrow();
                fn->addFnAttr(Attribute::WillReturn);
                fn->addFnAttr("gc-leaf-function");
                frame = b.CreateCall(marker, {storage}, "native.base");
                if (callback)
                    frame = b.CreateConstGEP1_64(b.getInt8Ty(), frame, 32);
                // The unwind token belongs to this function.
                f->removeFnAttr(Attribute::AlwaysInline);
                f->addFnAttr(Attribute::NoInline);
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
            if (f->hasFnAttribute("dotnet.inline-allocator"))
            {
                if (!f->hasLocalLinkage() || bytes || !f->hasFnAttribute(Attribute::AlwaysInline))
                    fail("invalid allocator wrapper: " + f->getName());
                markNativeAllocation(*f);
                ++allocators;
            }
            else
            {
                ++bodies;
                globals += !f->hasLocalLinkage();
            }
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
        }
        f->replaceAllUsesWith(fn);
        f->eraseFromParent();
    }
    SmallPtrSet<Function*, 32> safe;
    proveNativeChains(m, safe, true, transitive);
    for (auto& f : m)
        if (!f.isDeclaration() && f.hasFnAttribute("dotnet.win64-v4") && f.hasFnAttribute("dotnet.inline-candidate"))
        {
            f.removeFnAttr("dotnet.inline-candidate");
            if (safe.contains(&f))
            {
                f.addFnAttr("dotnet.inline-leaf");
                ++eligible;
            }
            else
                f.addFnAttr(Attribute::NoInline);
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
           << " parents=" << parents << " reverse=" << reverse
           << " eligibleLeaves=" << eligible << " allocatorWrappers=" << allocators << "\n";
}


// O2 must not scalarize address-taken LSSA homes or eliminate GC-visible
// stores. Remove the opaque pointer identity only after optimization.
static void restoreFrameBases(Module& m)
{

    for (auto& f : m)
        if (!f.isDeclaration() && f.hasFnAttribute("dotnet.inline-allocator"))
            fail("unexpanded allocator wrapper: " + f.getName());
    auto* fn = m.getFunction("dotnet.frame.address");
    if (!fn) return;
    SmallPtrSet<Function*, 32> seen;
    while (!fn->use_empty())
    {
        auto* call = cast<CallInst>(fn->user_back());
        auto* storage = dyn_cast<AllocaInst>(call->getArgOperand(0));
        if (!storage || !storage->isStaticAlloca() || !seen.insert(call->getFunction()).second)
            fail("ambiguous physical frame in " + call->getFunction()->getName());
        storage->setMetadata("dotnet.frame", MDNode::get(m.getContext(), {}));
        call->replaceAllUsesWith(storage);
        call->eraseFromParent();
    }
    fn->eraseFromParent();
}

// Only the non-returning null edge can suspend this function. Do not rely
// on branch weights: prove the frame has no other consumer or call site.
static StoreInst* coldNullToken(Function& f, AllocaInst* storage)
{
    if (!f.hasGC() || f.getGC() != "coreclr" || !f.hasFnAttribute("dotnet.forwarding-frame") ||
        f.hasPersonalityFn() || f.isVarArg() || f.hasFnAttribute("dotnet.parent-context") ||
        f.hasFnAttribute("dotnet.native-filter") || !storage->hasOneUse())
        return nullptr;
    auto* store = dyn_cast<StoreInst>(storage->user_back());
    if (!store || !store->isSimple() || store->getPointerOperand() != storage ||
        store->getParent() == &f.getEntryBlock())
        return nullptr;
    auto* layout = f.getParent()->getNamedGlobal(("__unwind_info_" + f.getName()).str());
    if (!layout || store->getValueOperand() != ConstantExpr::getPtrToInt(layout, Type::getInt64Ty(f.getContext())))
        return nullptr;
    auto* call = dyn_cast_or_null<CallInst>(store->getNextNode());
    if (!call || call->arg_size() || call->hasOperandBundles() || call->isTailCall() ||
        !call->getType()->isVoidTy() || !call->getCalledFunction() ||
        call->getCalledFunction()->getName() != "S_P_CoreLib_Internal_Runtime_CompilerHelpers_ThrowHelpers__ThrowNullReferenceException" ||
        !isa_and_nonnull<UnreachableInst>(call->getNextNode()))
        return nullptr;
    bool returns = false;
    for (auto& i : instructions(f))
    {
        if ((isa<CallBase>(i) && &i != call) || (isa<AllocaInst>(i) && &i != storage) ||
            isa<IndirectBrInst, ResumeInst>(i) || i.getParent()->hasAddressTaken())
            return nullptr;
        returns |= isa<ReturnInst>(i);
    }
    return returns ? store : nullptr;
}

// Keep the Win64 return slot and token in the caller. The shared leaf
// cannot allocate, throw, poll or expose a second managed activation.
static Function* createColdNullInit(Module& m, Constant* cookie)
{
    auto& ctx = m.getContext();
    IRBuilder<> b(ctx);
    auto* ty = FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getPtrTy(), b.getInt64Ty()}, false);
    auto* fn = Function::Create(ty, Function::InternalLinkage, "dotnet.init.cold.null", &m);
    fn->addFnAttr(Attribute::NoInline);
    fn->addFnAttr(Attribute::NoUnwind);
    fn->addFnAttr("gc-leaf-function");
    b.SetInsertPoint(BasicBlock::Create(ctx, "entry", fn));
    auto* base = fn->getArg(0);
    auto at = [&](unsigned offset) { return b.CreateConstGEP1_64(b.getInt8Ty(), base, offset); };
    b.CreateStore(b.getInt64(0), base, true);
    b.CreateStore(base, at(8), true);
    b.CreateStore(fn->getArg(1), at(16), true);
    b.CreateStore(cookie, at(24), true);
    b.CreateStore(fn->getArg(2), base, true);
    b.CreateRetVoid();
    return fn;
}

// For an otherwise empty frame with an unconditional first token store,
// publish the real token once, before the self pointer, return slot and
// cookie. No access, call, branch or exception may precede the store.
static StoreInst* entryFrameToken(Function& f, AllocaInst* storage)
{
    if (f.hasPersonalityFn() || f.isVarArg() || f.hasFnAttribute("dotnet.parent-context") ||
        f.hasFnAttribute("dotnet.native-filter") || !storage->hasOneUse())
        return nullptr;
    auto* store = dyn_cast<StoreInst>(storage->user_back());
    if (!store || !store->isSimple() || store->getPointerOperand() != storage ||
        store->getParent() != &f.getEntryBlock()) return nullptr;
    for (auto& i : f.getEntryBlock())
    {
        if (&i == store) break;
        if (!isa<AllocaInst, GetElementPtrInst, BitCastInst>(i)) return nullptr;
    }
    StringRef prefix = f.hasFnAttribute("dotnet.promoted-homes") ? "__native_unwind_info_" : "__unwind_info_";
    auto* layout = f.getParent()->getNamedGlobal((prefix + f.getName()).str());
    if (!layout || store->getValueOperand() != ConstantExpr::getPtrToInt(layout, Type::getInt64Ty(f.getContext())))
        return nullptr;
    return store;
}

// Coalesce ordinary entry zeroes with the mandatory volatile root clear.
// The mask describes bytes to write, never bytes to report to the GC.
// Stop at the first possible observer. A prior write rules out moving
// any later clear over it, even when it wrote a non-root member.
static StoreInst* mergeNativeInitializers(IRBuilder<>& b, AllocaInst* storage, StringRef kinds,
                                          BitVector& clear, unsigned& removed)
{
    auto& f = *storage->getFunction();
    auto& dl = f.getDataLayout();
    unsigned limit = (kinds.size() - 1) * 8;
    BitVector touched(limit);
    StoreInst* token = nullptr;
    auto* layout = f.getParent()->getNamedGlobal(("__unwind_info_" + f.getName()).str());
    for (auto it = b.GetInsertPoint(); it != f.getEntryBlock().end(); )
    {
        auto& i = *it++;
        auto* st = dyn_cast<StoreInst>(&i);
        auto* ms = dyn_cast<MemSetInst>(&i);
        if (!st && !ms)
        {
            if (i.isTerminator() || i.mayReadOrWriteMemory() || i.mayHaveSideEffects() || isa<CallBase>(i))
                break;
            continue;
        }
        uint64_t len;
        bool zero;
        if (st)
        {
            auto* v = st->getValueOperand();
            auto size = dl.getTypeStoreSize(v->getType());
            if (st->isAtomic() || size.isScalable()) break;
            len = size.getFixedValue();
            zero = (isa<ConstantInt>(v) && cast<ConstantInt>(v)->isZero() && v->getType()->getIntegerBitWidth() == len * 8) ||
                   (isa<ConstantPointerNull>(v) && !dl.isNonIntegralPointerType(v->getType()));
        }
        else
        {
            auto* n = dyn_cast<ConstantInt>(ms->getLength());
            if (!n || n->getValue().getActiveBits() > 32 || ms->isVolatile() || ms->isTailCall() ||
                ms->hasOperandBundles()) break;
            len = n->getZExtValue();
            auto* value = dyn_cast<ConstantInt>(ms->getValue());
            zero = value && value->isZero();
        }
        auto* ptr = st ? st->getPointerOperand() : ms->getRawDest();
        int64_t offset = 0;
        if (ptr->getType()->getPointerAddressSpace() != 0) break;
        auto* a = dyn_cast<AllocaInst>(GetPointerBaseWithConstantOffset(ptr, offset, dl));
        if (!a || !a->isStaticAlloca() || offset < 0) break;
        auto capacity = a->getAllocationSize(dl);
        if (!capacity || capacity->isScalable() || uint64_t(offset) > capacity->getFixedValue() ||
            len > capacity->getFixedValue() - offset) break;
        if (a != storage)
        {
            if (st && st->isVolatile()) break;
            continue;
        }
        if (st && st->isVolatile())
        {
            if (offset >= limit + 32 && len == 8 && isa<Argument>(st->getValueOperand())) continue;
            break;
        }
        if (offset == limit && st && len == 8 && !token && layout &&
            st->getValueOperand() == ConstantExpr::getPtrToInt(layout, b.getInt64Ty()))
        {
            if (!f.hasPersonalityFn() && !f.isVarArg()) token = st;
            continue;
        }
        if (!len || uint64_t(offset) + len > limit) break;
        unsigned begin = unsigned(offset), end = unsigned(offset + len);
        if (zero && clear.find_first_in(begin, end) >= 0 && touched.find_first_in(begin, end) < 0)
        {
            clear.set(begin, end);
            if (&i == &*b.GetInsertPoint()) b.SetInsertPoint(i.getNextNode());
            i.eraseFromParent();
            ++removed;
        }
        else
            touched.set(begin, end);
    }
    return token;
}

// Win64 leaf helpers, called only from fixed frames with existing calls.
// R10 holds the token address, RAX the return slot. The helper consumes
// R11 and never touches an argument register or the stack pointer.
static Function* createHeaderLeaf(Module& m, bool clear)
{
    auto& ctx = m.getContext();
    IRBuilder<> b(ctx);
    auto* ty = FunctionType::get(b.getVoidTy(), false);
    auto* f = Function::Create(ty, Function::InternalLinkage,
        clear ? "dotnet.init.empty" : "dotnet.init.token", &m);
    f->addFnAttr(Attribute::Naked);
    f->addFnAttr(Attribute::NoInline);
    f->addFnAttr(Attribute::NoUnwind);
    f->addFnAttr("gc-leaf-function");
    b.SetInsertPoint(BasicBlock::Create(ctx, "entry", f));
    std::string text = clear ? "movq $$0, (%r10)\n" : "movq %r11, (%r10)\n";
    text += "movq %r10, 8(%r10)\n"
            "movq %rax, 16(%r10)\n"
            "leaq RhpLlvmNativeFramesV4(%rip), %r11\n"
            "movq %r11, 24(%r10)\n"
            "retq";
    auto* body = b.CreateCall(InlineAsm::get(ty, text, "~{memory}", true));
    body->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
    b.CreateUnreachable();
    return f;
}

static void emitHeaderLeaf(IRBuilder<>& b, Function* helper, Value* token, Value* ret, Value* initial)
{
    auto& ctx = b.getContext();
    SmallVector<Value*, 4> inputs{helper, token, ret};
    std::string constraints = "={r11},i,{r10},{rax}";
    if (initial)
    {
        inputs.push_back(initial);
        constraints += ",0";
    }
    constraints += ",~{memory}";
    SmallVector<Type*, 4> types;
    for (auto* arg : inputs) types.push_back(arg->getType());
    auto* ty = FunctionType::get(b.getInt64Ty(), types, false);
    auto* call = b.CreateCall(InlineAsm::get(ty, "callq ${1:c}", constraints, true), inputs);
    call->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
    call->setDoesNotThrow();
}

static bool canShareHeader(Function& f)
{
    if (f.hasPersonalityFn() || f.hasFnAttribute("dotnet.native-filter") ||
        f.hasFnAttribute("dotnet.reverse-entry") || f.hasFnAttribute("dotnet.parent-context") ||
        variableNativeFrame(f)) return false;
    return llvm::any_of(instructions(f), [](const Instruction& i) {
        auto* call = dyn_cast<CallInst>(&i);
        return call && !call->isInlineAsm() && !call->isTailCall() && !isa<IntrinsicInst>(i) &&
            !call->hasFnAttr("gc-leaf-function");
    });
}

// The calling convention is final. Allocate spill slots and publish the
// layout only after optimization and selection of the remaining GC homes.
static Function* nativeFrames(Module& m, PhysicalLocals& locals, bool coldNull, bool joinHomes, bool shortZero,
                              bool entryToken, bool noGC, bool compact, bool registers, bool deferTokens)
{
    auto& ctx = m.getContext();
    Function* init = nullptr;
    SmallPtrSet<Function*, 32> safe;
    if (noGC) proveNativeChains(m, safe, false, true);
    Function* header[2]{};
    unsigned initialized = 0, merged = 0, early = 0, shortened = 0;
    unsigned folded = 0, spillCount = 0, deferred = 0;
    auto* cookie = m.getOrInsertGlobal("RhpLlvmNativeFramesV4", Type::getInt8Ty(ctx));
    for (auto& method : m)
    {
        auto* f = &method;
        bool callback = f->hasFnAttribute("dotnet.reverse-entry");
        if (f->isDeclaration() || (!callback && !f->hasFnAttribute("dotnet.win64-v4")))
            continue;
        unsigned bytes = 0;
        if (!f->hasFnAttribute("dotnet.native-filter") &&
            f->getFnAttribute("dotnet.native-size").getValueAsString().getAsInteger(10, bytes))
            fail("invalid frame size in " + f->getName());
        auto* original = dyn_cast_or_null<AllocaInst>(PhysicalLocals::frameBase(*f));
        auto spills = reloadNativeValues(*f, noGC ? &safe : nullptr);
        spillCount += spills.size();
        unsigned extra = spills.size() * 8;
        f->addFnAttr("dotnet.native-spills", std::to_string(spills.size()));
        IRBuilder<> b(&*f->getEntryBlock().getFirstInsertionPt());
        // A filter receives the original frame as an explicit first
        // argument after lowering. It has no LSSA locals of its own.
        auto* home = joinHomes && !callback && !extra && locals.canJoin(*f, original, bytes)
                         ? locals.homes.lookup(f) : nullptr;
        // The register-aware runtime walks active frames by PC and Win64
        // unwind info. A fixed frame needs only its ordinary unwind token.
        // Keep the full header where the slot is used as a dynamic anchor,
        // by a funclet, or as the base for additional spill storage.
        bool tokenOnly = registers && compact && bytes && !extra && !home && !callback &&
            !f->hasFnAttribute("dotnet.native-filter") && !f->hasFnAttribute("dotnet.parent-context") &&
            !f->hasPersonalityFn() && !f->isVarArg() && !variableNativeFrame(*f);
        Type* layout = ArrayType::get(b.getInt8Ty(), bytes + (tokenOnly ? 0 : 24) + (callback ? 32 : 0) + extra);
        if (home)
        {
            auto* type = StructType::get(ctx, {home->getAllocatedType(), ArrayType::get(b.getInt64Ty(), 4)});
            const auto& dl = m.getDataLayout();
            if (dl.getStructLayout(type)->getElementOffset(1) != bytes - 8 ||
                dl.getTypeAllocSize(type) != bytes + 24)
                fail("unexpected joined frame layout: " + f->getName());
            layout = type;
        }
        // This pass runs after the last DCE. An unused 24-byte placeholder
        // would otherwise force stack adjustment even in a trivial leaf.
        // Unaddressed layouts still get their method and flags in .llvmdx.
        if (compact && !bytes && !extra && !callback && (!original || original->use_empty()))
        {
            if (original) original->eraseFromParent();
            continue;
        }
        auto* storage = b.CreateAlloca(layout, nullptr, "native.locals");
        storage->setAlignment(Align(16));
        if (home)
        {
            home->replaceAllUsesWith(storage);
            if (home == &*b.GetInsertPoint()) b.SetInsertPoint(home->getNextNode());
            home->eraseFromParent();
            locals.homes[f] = storage;
            f->addFnAttr("dotnet.joined-homes");
            ++locals.joined;
            locals.joinedWords += bytes / 8 - 1;
        }
        // These slots have no incoming values. A single zero fill lets
        // the target use vector stores for consecutive GC homes.
        if (extra)
            b.CreateMemSet(b.CreateConstGEP1_64(b.getInt8Ty(), storage, bytes + 24 + (callback ? 32 : 0)),
                           b.getInt8(0), extra, Align(8), true);
        for (unsigned j = 0; j < spills.size(); ++j)
        {
            auto* addr = b.CreateConstGEP1_64(b.getInt8Ty(), storage, bytes + 24 + (callback ? 32 : 0) + j * 8);
            spills[j]->replaceAllUsesWith(addr);
            if (spills[j] == &*b.GetInsertPoint()) b.SetInsertPoint(spills[j]->getNextNode());
            spills[j]->eraseFromParent();
        }
        if (original)
        {
            original->replaceAllUsesWith(storage);
            if (original == &*b.GetInsertPoint()) b.SetInsertPoint(original->getNextNode());
            original->eraseFromParent();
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
                        if (callback && fn && (fn->getName() == "RhpLlvmEnterPreciseFrame" ||
                                               fn->getName() == "RhpLlvmLeavePreciseFrame"))
                            continue;
                        if (!cb->hasFnAttr("gc-leaf-function"))
                            fail("missing native root layout: " + f->getName());
                    }
                f->addFnAttr("dotnet.native-roots", std::string(bytes / 8, '-'));
            }
            auto kinds = f->getFnAttribute("dotnet.native-roots").getValueAsString();
            if (kinds.size() != bytes / 8 || kinds.back() != '-' || kinds.find_first_not_of("-obp") != StringRef::npos)
                fail("missing or invalid native root layout: " + f->getName());
            StoreInst* initial = nullptr;
            if (compact && !callback && bytes > 8 && bytes <= 65536 && !locals.homes.count(f) &&
                !f->hasFnAttribute("dotnet.native-filter") && !f->hasFnAttribute("dotnet.parent-context"))
            {
                BitVector clear(bytes - 8);
                for (unsigned j = 0; j + 1 < kinds.size(); ++j)
                    if (kinds[j] != '-') clear.set(j * 8, j * 8 + 8);
                initial = mergeNativeInitializers(b, storage, kinds, clear, merged);
                if (initial) ++early;
                for (int j = clear.find_first(); j >= 0; )
                {
                    int end = clear.find_next_unset(j);
                    if (end < 0) end = clear.size();
                    b.CreateMemSet(at(j), b.getInt8(0), end - j, commonAlignment(Align(16), j), true);
                    j = clear.find_next(end - 1);
                }
            }
            else if (!locals.homes.count(f))
                for (unsigned j = 0; j < kinds.size(); )
                {
                    if (kinds[j] == '-') { ++j; continue; }
                    unsigned first = j;
                    while (kinds[j] != '-') ++j;
                    b.CreateMemSet(at(first * 8), b.getInt8(0), (j - first) * 8, Align(8), true);
                }
            if (tokenOnly)
            {
                auto* token = bytes == 8 ? static_cast<Value*>(storage) : at(bytes - 8);
                // The cold path stores its token immediately before its only
                // call. Keep that store on the cold path, with no entry work.
                bool simple = bytes == 8 && kinds == "-" && !locals.homes.count(f);
                auto* cold = coldNull && simple ? coldNullToken(*f, storage) : nullptr;
                auto* first = entryToken && simple ? entryFrameToken(*f, storage) : initial;
                // The only use is the constant store. A forwarding frame has
                // a zero-root .llvmpf entry with exactly that same token.
                // Keep an address for each activation, including recursion.
                if (deferTokens && simple && (cold || first) && storage->hasOneUse() &&
                    f->hasGC() && f->hasFnAttribute("dotnet.forwarding-frame"))
                {
                    (cold ? cold : first)->eraseFromParent();
                    f->addFnAttr("dotnet.deferred-token");
                    ++deferred;
                }
                else if (!cold)
                {
                    if (first)
                    {
                        first->setVolatile(true);
                        ++folded;
                    }
                    else
                        b.CreateStore(b.getInt64(0), token, true);
                    instrumentFrameAnchors(*f, token);
                }
                f->addFnAttr("dotnet.token-only");
                ++shortened;
                continue;
            }
            if (coldNull && !callback && bytes == 8 && !extra && kinds == "-" && !locals.homes.count(f))
                if (auto* store = coldNullToken(*f, storage))
                {
                    if (!init) init = createColdNullInit(m, cookie);
                    IRBuilder<> cold(store);
                    auto* slot = cold.CreateIntrinsic(Intrinsic::addressofreturnaddress, {cold.getPtrTy()}, {});
                    auto* call = cold.CreateCall(init, {storage, slot, store->getValueOperand()});
                    call->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
                    store->eraseFromParent();
                    f->addFnAttr("dotnet.cold-null-frame");
                    continue;
                }
            auto* first = entryToken && !callback && bytes == 8 && !extra && kinds == "-" && !locals.homes.count(f)
                ? entryFrameToken(*f, storage) : initial;
            auto* ret = b.CreateIntrinsic(Intrinsic::addressofreturnaddress, {b.getPtrTy()}, {});
            auto* token = at(bytes - 8);
            if (compact && canShareHeader(*f))
            {
                auto*& helper = header[first != nullptr];
                if (!helper) helper = createHeaderLeaf(m, !first);
                emitHeaderLeaf(b, helper, token, ret, first ? first->getValueOperand() : nullptr);
                if (first) { first->eraseFromParent(); ++folded; }
                instrumentFrameAnchors(*f, token);
                ++initialized;
                continue;
            }
            Value* clear = b.getInt64(0);
            if (first)
            {
                clear = first->getValueOperand();
                ++folded;
            }
            else if (shortZero)
            {
                if (m.getTargetTriple().getArch() != Triple::x86_64 || !m.getTargetTriple().isOSWindows())
                    fail("short frame zero requires Windows x64");
                // A 32-bit XOR clears the full register. Keep the volatile store at its original position.
                auto* ty = FunctionType::get(b.getInt64Ty(), false);
                auto* zero = InlineAsm::get(ty, "xorl ${0:k}, ${0:k}", "=r,~{dirflag},~{fpsr},~{flags}", true);
                auto* xorReg = b.CreateCall(ty, zero, {});
                xorReg->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
                clear = xorReg;
            }
            b.CreateStore(clear, token, true);
            b.CreateStore(token, at(bytes), true);
            b.CreateStore(ret, at(bytes + 8), true);
            b.CreateStore(cookie, at(bytes + 16), true);
            if (first) first->eraseFromParent();
            instrumentFrameAnchors(*f, token);
        }
    }
    errs() << "merged-clears=" << merged << " early-tokens=" << early << "\n";
    errs() << "deferred-tokens=" << deferred << "\n";
    errs() << "token-only-frames=" << shortened << "\n";
    errs() << "shared-headers=" << initialized << "\n";
    errs() << "entry-tokens=" << folded << " native-spills=" << spillCount << "\n";
    return init;
}

// Each manifest line contains a group and a symbol separated by a tab.
// Keep the first matching signature in each group as a control. Remove only
// unused frame allocations in proven identity leaves, retaining every entry.
static void trimLeafFrames(Module& m, StringRef file)
{
    auto buffer = check(errorOrToExpected(MemoryBuffer::getFile(file)));
    StringRef lines = buffer->getBuffer();
    std::map<std::string, SmallVector<Function*, 2>> leaders;
    unsigned edits = 0;
    while (!lines.empty())
    {
        auto [line, rest] = lines.split('\n');
        lines = rest;
        auto [group, name] = line.trim().split('\t');
        if (group.empty() || name.empty()) fail("expected group and symbol in leaf manifest");
        auto* f = m.getFunction(name);
        if (!f || f->isDeclaration() || f->size() != 1 || !f->hasExternalLinkage() ||
            f->hasPersonalityFn() || f->isVarArg() || f->getCallingConv() != CallingConv::C ||
            !f->hasFnAttribute("dotnet.inline-leaf") || !f->hasFnAttribute("dotnet.win64-v4") ||
            f->getFnAttribute("dotnet.native-size").getValueAsString() != "0" ||
            f->getFnAttribute("dotnet.native-spills").getValueAsString() != "0" ||
            f->hasFnAttribute("dotnet.physical-locals") || f->hasFnAttribute("dotnet.reverse-entry") ||
            f->hasFnAttribute("dotnet.parent-context") || f->hasFnAttribute("dotnet.native-filter"))
            continue;
        auto& block = f->getEntryBlock();
        auto* slot = dyn_cast<AllocaInst>(&block.front());
        auto* ret = dyn_cast<ReturnInst>(block.getTerminator());
        auto* arg = ret ? dyn_cast_or_null<Argument>(ret->getReturnValue()) : nullptr;
        if (block.size() != 2 || !slot || !slot->use_empty() || slot->getName() != "native.locals" ||
            !arg || !arg->getType()->isPointerTy() || block.hasAddressTaken())
            continue;
        auto& variants = leaders[group.str()];
        Function* dst = nullptr;
        for (auto* candidate : variants)
        {
            auto* prior = cast<ReturnInst>(candidate->getEntryBlock().getTerminator());
            if (candidate == f) fail("duplicate leaf in manifest");
            if (f->getFunctionType() == candidate->getFunctionType() &&
                f->getAttributes() == candidate->getAttributes() &&
                f->hasGC() == candidate->hasGC() && (!f->hasGC() || f->getGC() == candidate->getGC()) &&
                cast<Argument>(prior->getReturnValue())->getArgNo() == arg->getArgNo())
            {
                dst = candidate;
                break;
            }
        }
        if (!dst)
        {
            variants.push_back(f);
            continue;
        }
        slot->eraseFromParent();
        errs() << "LEAF\t" << name << "\t" << dst->getName() << "\n";
        ++edits;
    }
    if (verifyModule(m, &errs())) fail("invalid trimmed leaf module");
    errs() << "edited-leaves=" << edits << "\n";
}

// Let frame lowering resolve the address of the fixed local allocation.
// The LEA is encoded only in read-only metadata, never executed. Its base
// and displacement survive register allocation and stack realignment.
static void emitNativeRootLayouts(Module& m)
{
    auto& ctx = m.getContext();
    unsigned serial = 0;
    for (auto& f : m)
    {
        if (f.isDeclaration() || !(f.hasFnAttribute("dotnet.win64-v4") ||
            f.hasFnAttribute("dotnet.reverse-entry") || f.hasFnAttribute("dotnet.parent-context")))
            continue;
        auto* entry = &*f.getEntryBlock().getFirstInsertionPt();
        AllocaInst* storage = nullptr;
        bool variable = variableNativeFrame(f);
        for (auto& i : instructions(f))
            if (auto* a = dyn_cast<AllocaInst>(&i))
                if (a->getName() == "native.locals")
                    storage = a;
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
        // Emit image-relative references. Local labels become section
        // addends, so the COFF pass can intern complete layouts including
        // the final displacement without touching the executable code.
        bool addressed = !kinds.empty() || extra;
        std::string label = ".Ldotnet_frame_" + std::to_string(++serial);
        std::string data = ".section .llvmlt,\"dr\"\n" + label + ": .long " +
            std::to_string(kinds.size() | (f.hasFnAttribute("dotnet.token-only") ? 0x80000000u : 0u) |
                           (f.hasFnAttribute("dotnet.deferred-token") ? 0x40000000u : 0u)) +
            "," + std::to_string(flags) + "\n";
        data += addressed ? "1: leaq $0, %r11\n.fill 8-(.-1b),1,0\n" : ".quad 0\n";
        for (size_t j = 0; j < kinds.size(); j += 16)
        {
            uint32_t mask = 0;
            for (unsigned k = 0; k < 16 && j + k < kinds.size(); ++k)
                mask |= uint32_t(StringRef("-obp").find(kinds[j+k])) << (2*k);
            data += ".long " + std::to_string(mask) + "\n";
        }
        data += ".section .llvmdx,\"dr\"\n.rva ";
        data += addressed ? "${1:c}" : "${0:c}";
        data += ", " + label + "\n.text";
        // A non-leaf must preserve the incoming RBP so its dynamic
        // caller can be unwound even when this frame is the top anchor.
        bool leaf = !llvm::any_of(instructions(f), [](const Instruction& i) {
            return isa<GCStatepointInst>(i) || (isa<CallBase>(i) && !isa<IntrinsicInst>(i));
        });
        std::string constraints = addressed ? "*m,i" : "i";
        if (!leaf) constraints += ",~{rbp}";
        SmallVector<Value*, 2> args;
        if (addressed) args.push_back(storage);
        args.push_back(&f);
        SmallVector<Type*, 2> types(args.size(), b.getPtrTy());
        auto* ty = FunctionType::get(b.getVoidTy(), types, false);
        auto* c = b.CreateCall(InlineAsm::get(ty, data, constraints, true), args);
        if (addressed)
            c->addParamAttr(0, Attribute::get(ctx, Attribute::ElementType, storage->getAllocatedType()));
        c->addFnAttr(Attribute::get(ctx, "gc-leaf-function"));
    }
}
