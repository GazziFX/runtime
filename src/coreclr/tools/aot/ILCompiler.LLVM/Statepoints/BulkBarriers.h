// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Win64 v4, before O2. Match a snapshot expanded by the importer into a
// complete sequence of checked field writes. Never infer a GC layout from
// byte count, a type name, or adjacent stores of independent values.
namespace BulkBarriers
{
constexpr unsigned Limit = 1024;

struct Copy
{
    LoadInst* load;
    Value* dest = nullptr;
    unsigned size = 0, refs = 0;
    SmallVector<Instruction*, 32> writes;
    SmallVector<ExtractValueInst*, 32> fields;
};

// The first checked store must prove alignment of the destination. Check
// the actual typed barrier, including the publication operation.
static bool checkedBarrier(Function* f)
{
    if (!f || f->isDeclaration() || !f->hasLocalLinkage() || f->arg_size() != 2 ||
        !f->hasFnAttribute("dotnet.inline-barrier") || !f->hasFnAttribute("gc-leaf-function"))
        return false;
    auto* s = dyn_cast<StoreInst>(&f->getEntryBlock().front());
    if (!s || s->getPointerOperand() != f->getArg(0) || s->getValueOperand() != f->getArg(1) ||
        s->getOrdering() != AtomicOrdering::Release || s->getAlign() < Align(8) || s->isVolatile())
        return false;
    for (auto& i : instructions(f))
        if (auto* c = dyn_cast<CallBase>(&i); c && !c->hasFnAttr("gc-leaf-function"))
            return false;
    return true;
}

// The only allowed intervening store is publication of this method's
// unwind token into a fresh frame, disjoint from an incoming argument.
static bool ownToken(StoreInst& s, LoadInst& load)
{
    if (!isa<Argument>(load.getPointerOperand()) || !s.isSimple()) return false;
    auto* marker = dyn_cast<CallInst>(s.getPointerOperand());
    auto* token = dyn_cast<ConstantExpr>(s.getValueOperand());
    if (!marker || !marker->getCalledFunction() || marker->arg_size() != 1 ||
        marker->getCalledFunction()->getName() != "dotnet.frame.address" ||
        !isa<AllocaInst>(marker->getArgOperand(0)) || !token || token->getOpcode() != Instruction::PtrToInt)
        return false;
    return token->getOperand(0) == s.getModule()->getNamedGlobal(("__unwind_info_" + s.getFunction()->getName()).str());
}

static bool sameAddress(Value* p, Value* dest, unsigned offset, const DataLayout& dl)
{
    while (p != dest)
    {
        auto* gep = dyn_cast<GetElementPtrInst>(p);
        APInt delta(64, 0);
        if (!gep || !gep->accumulateConstantOffset(dl, delta) || delta.ugt(offset)) return false;
        offset -= unsigned(delta.getZExtValue());
        p = gep->getPointerOperand();
    }
    return !offset;
}

static bool match(Copy& copy, Function* checked, const DataLayout& dl, unsigned minimum)
{
    auto* load = copy.load;
    auto* type = dyn_cast<StructType>(load->getType());
    if (!type || !load->isSimple() || !type->isPacked() || load->getPointerAddressSpace() > 1 ||
        type->getNumElements() == 0 || type->getElementType(0) != PointerType::get(load->getContext(), 1))
        return false;
    auto bytes = dl.getTypeStoreSize(type);
    if (bytes.isScalable() || bytes > Limit || bytes < 8 * uint64_t(minimum) || bytes.getFixedValue() % 8)
        return false;
    copy.size = unsigned(bytes.getFixedValue());
    DenseMap<Value*, unsigned> offsets;
    offsets[load] = 0;
    unsigned pos = 0;
    bool branch = false;
    for (auto* i = load->getNextNode(); i; i = i->getNextNode())
    {
        if (auto* br = dyn_cast<BranchInst>(i))
        {
            if (branch || pos || !br->isConditional()) return false;
            auto* next = br->getSuccessor(1);
            if (next->getSinglePredecessor() != br->getParent() || !br->getSuccessor(0)->getName().starts_with("BBTH"))
                return false;
            branch = true;
            i = &next->front();
        }
        if (isa<GetElementPtrInst, AddrSpaceCastInst, IntToPtrInst, ICmpInst>(i)) continue;
        if (auto* ex = dyn_cast<ExtractValueInst>(i))
        {
            auto* parent = ex->getAggregateOperand();
            auto* st = dyn_cast<StructType>(parent->getType());
            if (!st || !st->isPacked() || !offsets.count(parent) || ex->getNumIndices() != 1)
                return false;
            uint64_t off = offsets.lookup(parent) + dl.getStructLayout(st)->getElementOffset(ex->getIndices()[0]);
            if (off != pos) return false;
            offsets[ex] = pos;
            copy.fields.push_back(ex);
            continue;
        }

        Value* v;
        Value* addr;
        if (auto* s = dyn_cast<StoreInst>(i))
        {
            if (!pos && ownToken(*s, *load)) continue;
            v = s->getValueOperand();
            addr = s->getPointerOperand();
            if (!s->isSimple() || v->getType()->isAggregateType() || !plainCopyType(v->getType(), dl))
                return false;
        }
        else if (auto* call = dyn_cast<CallInst>(i))
        {
            if (call->getCalledFunction() != checked || call->hasOperandBundles() || call->isMustTailCall() ||
                !call->doesNotThrow() || call->arg_size() != 2 || pos % 8) return false;
            v = call->getArgOperand(1);
            addr = call->getArgOperand(0);
            if (auto* cast = dyn_cast<AddrSpaceCastInst>(addr)) addr = cast->getOperand(0);
            if (v->getType() != PointerType::get(i->getContext(), 1)) return false;
            ++copy.refs;
        }
        else return false;
        if (!isa<ExtractValueInst>(v) || !offsets.count(v) || offsets.lookup(v) != pos || !v->hasOneUse())
            return false;
        if (!pos) copy.dest = addr;
        if (addr->getType()->getPointerAddressSpace() > 1 || !sameAddress(addr, copy.dest, pos, dl))
            return false;
        pos += unsigned(dl.getTypeStoreSize(v->getType()).getFixedValue());
        copy.writes.push_back(i);
        if (pos == copy.size)
        {
            if (copy.refs < minimum) return false;
            unsigned scalars = 0;
            for (auto& entry : offsets)
            {
                if (entry.first->getType()->isAggregateType())
                {
                    for (auto* u : entry.first->users())
                        if (!offsets.count(u)) return false;
                }
                else ++scalars;
            }
            // Each write consumed a distinct, single-use scalar.
            return scalars == copy.writes.size();
        }
    }
    return false;
}

// Keep managed addresses typed until the last non-collecting call. The
// runtime accepts overlap but requires both pointers to be word-aligned.
static Function* helper(Module& m, Type* destTy, Type* srcTy, bool scratch)
{
    IRBuilder<> b(m.getContext());
    std::string name = scratch ? "dotnet.bulk.scratch" :
        ("dotnet.bulk." + Twine(destTy->getPointerAddressSpace()) + Twine(srcTy->getPointerAddressSpace())).str();
    auto* ty = FunctionType::get(b.getVoidTy(), {destTy, srcTy, b.getInt64Ty()}, false);
    if (auto* old = m.getFunction(name))
    {
        if (old->getFunctionType() != ty || !old->hasFnAttribute("dotnet.bulk-helper"))
            fail("unexpected bulk helper: " + name);
        return old;
    }
    auto* f = Function::Create(ty, GlobalValue::InternalLinkage, name, m);
    f->addFnAttr(Attribute::NoInline);
    f->addFnAttr("gc-leaf-function");
    f->addFnAttr("dotnet.bulk-helper");
    f->setDoesNotThrow();
    auto block = [&](StringRef label) { return BasicBlock::Create(m.getContext(), label, f); };
    b.SetInsertPoint(block("entry"));
    auto* p = b.getPtrTy();
    auto* dst = b.CreatePointerCast(f->getArg(0), p);
    auto* src = b.CreatePointerCast(f->getArg(1), p);
    auto* size = f->getArg(2);
    if (scratch)
    {
        f->addFnAttr(Attribute::Cold);
        auto* local = b.CreateAlloca(b.getInt8Ty(), b.getInt64(Limit));
        local->setAlignment(Align(16));
        b.CreateMemCpy(local, Align(16), src, Align(1), size);
        src = local;
    }
    else
    {
        auto* direct = block("aligned");
        auto* slow = block("unaligned");
        auto* bits = b.CreateAnd(b.CreatePtrToInt(src, b.getInt64Ty()), b.getInt64(7));
        b.CreateCondBr(b.CreateIsNull(bits), direct, slow);
        b.SetInsertPoint(slow);
        b.CreateCall(helper(m, p, p, true), {dst, src, size});
        b.CreateRetVoid();
        b.SetInsertPoint(direct);
    }
    // CoreLib can already have declared the two byrefs in AS1. Match the
    // exact IR declaration, including address spaces, on both call paths.
    Type *dstArg = p, *srcArg = p;
    if (auto* fn = m.getFunction("RhBulkMoveWithWriteBarrier"))
    {
        if (!fn->isDeclaration() || fn->getCallingConv() != CallingConv::C || fn->isVarArg() ||
            !fn->getReturnType()->isVoidTy() || fn->arg_size() != 3 ||
            !fn->getArg(0)->getType()->isPointerTy() || !fn->getArg(1)->getType()->isPointerTy() ||
            fn->getArg(0)->getType()->getPointerAddressSpace() > 1 ||
            fn->getArg(1)->getType()->getPointerAddressSpace() > 1 ||
            fn->getArg(2)->getType() != b.getInt64Ty())
            fail("unexpected RhBulkMoveWithWriteBarrier ABI");
        dstArg = fn->getArg(0)->getType();
        srcArg = fn->getArg(1)->getType();
    }
    auto bulk = m.getOrInsertFunction("RhBulkMoveWithWriteBarrier", b.getVoidTy(), dstArg, srcArg, b.getInt64Ty());
    auto* call = b.CreateCall(bulk, {b.CreatePointerCast(dst, dstArg), b.CreatePointerCast(src, srcArg), size});
    call->addFnAttr(Attribute::get(m.getContext(), "gc-leaf-function"));
    call->setDoesNotThrow();
    b.CreateRetVoid();
    return f;
}

static void run(Module& m, unsigned minimum)
{
    auto* checked = m.getFunction("RhpCheckedAssignRef.inline");
    if (!checked || checked->use_empty()) return;
    if (!checkedBarrier(checked)) fail("unrecognized checked barrier");
    for (auto& f : m)
    {
        if (f.isDeclaration() || !f.hasFnAttribute("dotnet.win64-v4")) continue;
        SmallVector<LoadInst*, 16> candidates;
        for (auto& i : instructions(f))
            if (auto* load = dyn_cast<LoadInst>(&i); load && load->getType()->isStructTy())
                candidates.push_back(load);
        for (auto* load : candidates)
        {
            Copy c{load};
            if (!match(c, checked, m.getDataLayout(), minimum)) continue;
            IRBuilder<> b(c.writes.front());
            auto* src = load->getPointerOperand();
            auto* fn = helper(m, c.dest->getType(), src->getType(), false);
            b.CreateCall(fn, {c.dest, src, b.getInt64(c.size)});
            errs() << "bulk " << c.size << " " << c.refs << " " << f.getName() << "\n";
            for (auto* i : c.writes) i->eraseFromParent();
            for (auto* ex : reverse(c.fields)) ex->eraseFromParent();
            load->eraseFromParent();
        }
    }
}
}
