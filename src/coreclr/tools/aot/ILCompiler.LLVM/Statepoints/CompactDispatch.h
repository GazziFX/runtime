// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Dense generated switches often run the very same chain of calls once
// per case. Factor the code before RS4GC, leaving the original indirect
// objects and all callable symbols intact. Only native constants (never
// GC references, stack addresses or executable bytes) go in the tables.
namespace CompactDispatch
{
struct Column
{
    Use* slot;
    SmallVector<Constant*, 16> values;
};

static bool tableValue(Value* value)
{
    if (auto* i = dyn_cast<ConstantInt>(value))
        return i->getBitWidth() == 32 || i->getBitWidth() == 64;
    if (auto* expr = dyn_cast<ConstantExpr>(value))
    {
        if (expr->getOpcode() != Instruction::PtrToInt || !expr->getType()->isIntegerTy(64)) return false;
        value = expr->getOperand(0);
    }
    auto* g = dyn_cast<GlobalVariable>(value);
    return g && !g->getAddressSpace() && !g->isThreadLocal() && !g->hasDLLImportStorageClass();
}

static unsigned fold(SwitchInst& sw)
{
    unsigned count = sw.getNumCases();
    unsigned bits = sw.getCondition()->getType()->getIntegerBitWidth();
    if (count < 16 || count > 4096 || bits > 32) return 0;
    // SimplifyCFG often routes one case straight to a PHI in the join.
    // Keep that edge, as well as any exceptional cases, in the switch.
    unsigned sizes[9]{};
    for (auto item : sw.cases())
    {
        auto* bb = item.getCaseSuccessor();
        if (bb != sw.getParent() && bb->getSinglePredecessor() && !bb->hasAddressTaken() &&
            !bb->isEHPad() && bb->size() <= 8) ++sizes[bb->size()];
    }
    unsigned shape = std::max_element(sizes, sizes + 9) - sizes;
    if (sizes[shape] < 16 || sizes[shape] * 2 < count) return 0;
    SmallVector<BasicBlock*, 64> rows;
    SmallVector<unsigned, 64> edges;
    SmallVector<uint64_t, 64> keys;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (auto item : sw.cases())
    {
        auto* bb = item.getCaseSuccessor();
        if (bb == sw.getParent() || !bb->getSinglePredecessor() || bb->hasAddressTaken() ||
            bb->isEHPad() || bb->size() != shape) continue;
        edges.push_back(item.getSuccessorIndex());
        uint64_t key = item.getCaseValue()->getZExtValue();
        lo = std::min(lo, key);
        hi = std::max(hi, key);
        rows.push_back(bb);
        keys.push_back(key);
    }
    count = rows.size();
    if (hi - lo + 1 > count * 2) return 0;
    auto* first = rows.front();
    auto* br = dyn_cast<BranchInst>(first->getTerminator());
    if (!br || (br->isConditional() && br->getSuccessor(0) == br->getSuccessor(1))) return 0;

    // Model each case as the same SSA expression DAG. A value leaving a
    // case must be a PHI input on its own edge. Calls retain their original
    // contracts, location, evaluation order and null/exception behavior.
    SmallVector<Column, 8> columns;
    DenseMap<Value*, Value*> equivalent;
    DenseMap<Use*, unsigned> indices;
    for (unsigned row = 0; row < count; ++row)
    {
        auto* bb = rows[row];
        equivalent.clear();
        auto match = [&](Use& slot, Value* v) {
            Value* original = slot.get();
            if (equivalent.lookup(original) == v) return true;
            if (original == v && !tableValue(original)) return true;
            if (original->getType() != v->getType() || !tableValue(original) || !tableValue(v)) return false;
            if (!row)
            {
                indices[&slot] = columns.size();
                columns.push_back({&slot, {}});
            }
            auto it = indices.find(&slot);
            if (it == indices.end()) return false;
            columns[it->second].values.push_back(cast<Constant>(v));
            return true;
        };
        auto it = bb->begin();
        for (auto& proto : *first)
        {
            auto& inst = *it++;
            if (!inst.isSameOperationAs(&proto) || inst.getDebugLoc() != proto.getDebugLoc()) return 0;
            if (auto* call = dyn_cast<CallInst>(&inst))
            {
                auto* target = call->getCalledFunction();
                auto& model = cast<CallInst>(proto);
                if (!target || target != model.getCalledFunction() || target->isIntrinsic() ||
                    target->isVarArg() || call->getCallingConv() != CallingConv::Fast ||
                    call->getCallingConv() != model.getCallingConv() || call->hasOperandBundles() ||
                    call->getAttributes() != model.getAttributes() || call->isConvergent() ||
                    call->cannotDuplicate() || call->isTailCall() || call->canReturnTwice() ||
                    call->getTailCallKind() != model.getTailCallKind() || call->hasMetadataOtherThanDebugLoc())
                    return 0;
            }
            else if (auto* cmp = dyn_cast<ICmpInst>(&inst))
            {
                if (cmp->getPredicate() != cast<ICmpInst>(proto).getPredicate() ||
                    cmp->hasMetadataOtherThanDebugLoc() || cmp->hasSameSign() != cast<ICmpInst>(proto).hasSameSign())
                    return 0;
            }
            else if (!isa<BranchInst>(inst)) return 0;
            for (unsigned n = 0; n < inst.getNumOperands(); ++n)
                if (!match(proto.getOperandUse(n), inst.getOperand(n))) return 0;
            for (Use& use : inst.uses())
            {
                auto* user = dyn_cast<Instruction>(use.getUser());
                if (!user || (user->getParent() != bb &&
                    (!isa<PHINode>(user) || cast<PHINode>(user)->getIncomingBlock(use) != bb))) return 0;
            }
            equivalent[&proto] = &inst;
        }
        for (auto* dest : successors(first))
            for (auto& phi : dest->phis())
            {
                int index = phi.getBasicBlockIndex(first);
                if (index < 0 || !match(phi.getOperandUse(index), phi.getIncomingValueForBlock(bb))) return 0;
            }
    }
    for (const auto& col : columns)
        if (col.values.size() != count) return 0;

    IRBuilder<> b(&first->front());
    auto* index = b.CreateSub(sw.getCondition(), ConstantInt::get(sw.getCondition()->getType(), lo));
    auto* wide = b.CreateZExt(index, b.getInt64Ty());
    unsigned length = unsigned(hi - lo + 1);
    for (auto& col : columns)
    {
        auto* value = col.values.front();
        if (llvm::all_of(col.values, [=](Constant* c) { return c == value; })) continue;
        Type* ty = value->getType();
        auto* array = ArrayType::get(ty, length);
        SmallVector<Constant*, 64> init(length, Constant::getNullValue(ty));
        for (unsigned i = 0; i < count; ++i) init[keys[i] - lo] = col.values[i];
        auto* data = new GlobalVariable(*sw.getModule(), array, true, GlobalValue::PrivateLinkage,
                                       ConstantArray::get(array, init), "dotnet.dispatch");
        data->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
        auto* p = b.CreateInBoundsGEP(array, data, {b.getInt64(0), wide});
        col.slot->set(b.CreateLoad(ty, p));
    }
    // A dense range needs only a bounds check. Keep the exact switch for
    // sparse keys, including its default edge. No table is read on a miss.
    if (length == count && sw.getNumCases() == count)
    {
        IRBuilder<> check(&sw);
        Value* offset = check.CreateSub(sw.getCondition(), ConstantInt::get(sw.getCondition()->getType(), lo));
        Value* in = check.CreateICmpULE(offset, ConstantInt::get(offset->getType(), length - 1));
        check.CreateCondBr(in, first, sw.getDefaultDest());
        sw.eraseFromParent();
    }
    else
        for (unsigned edge : edges) sw.setSuccessor(edge, first);

    for (unsigned i = 1; i < count; ++i)
    {
        for (auto* dest : successors(first))
            for (auto& phi : dest->phis()) phi.removeIncomingValue(rows[i], false);
        rows[i]->eraseFromParent();
    }
    return count - 1;
}

static void run(Module& m)
{
    unsigned removed = 0, folded = 0;
    for (auto& f : m)
    {
        if (f.isDeclaration() || !f.hasFnAttribute("dotnet.win64-v4") || f.hasPersonalityFn() ||
            f.hasFnAttribute(Attribute::OptimizeNone) || f.hasFnAttribute("dotnet.native-filter")) continue;
        SmallVector<SwitchInst*, 4> switches;
        for (auto& bb : f)
            if (auto* sw = dyn_cast<SwitchInst>(bb.getTerminator())) switches.push_back(sw);
        for (auto* sw : switches)
            if (unsigned n = fold(*sw))
            {
                removed += n;
                ++folded;
            }
    }
    errs() << "compact-switches=" << folded << " shared-cases=" << removed << "\n";
}
} // namespace CompactDispatch
