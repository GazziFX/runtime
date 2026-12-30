// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

namespace RegisterRoots
{
static bool transition(StringRef n)
{
    return n == "RhpPInvoke" || n == "RhpPInvokeFrame" || n == "RhpPInvokeReturn" || n == "RhAllocateNewObject" ||
           n == "RhAllocateNewArray" || n == "GC_Collect";
}

// LLVM 23 always keeps fixed two-lane pointer vectors in stack slots.
// The second lane is null. Preserve the exact base/value index relation.
// LGCR rejects register vectors, even on an unsupported future backend.
static unsigned onStack(GCStatepointInst *point)
{
    unsigned count = 0;
    for (auto &use : point->gc_live())
    {
        auto *p = use.get();
        if (!p->getType()->isPointerTy())
            continue;
        IRBuilder<> b(point);
        auto *vec = FixedVectorType::get(p->getType(), 2);
        auto *value = b.CreateInsertElement(Constant::getNullValue(vec), p, uint64_t(0));
        point->setOperand(use.getOperandNo(), value);
        ++count;
    }
    SmallVector<GCRelocateInst *, 8> old;
    for (auto *u : point->users())
        if (auto *r = dyn_cast<GCRelocateInst>(u); r && r->getType()->isPointerTy())
            old.push_back(r);
    for (auto *r : old)
    {
        IRBuilder<> b(r);
        auto *ty = FixedVectorType::get(r->getType(), 2);
        auto *fn = Intrinsic::getOrInsertDeclaration(point->getModule(), Intrinsic::experimental_gc_relocate, {ty});
        auto *v = b.CreateCall(fn, {r->getArgOperand(0), r->getArgOperand(1), r->getArgOperand(2)});
        v->setCallingConv(r->getCallingConv());
        r->replaceAllUsesWith(b.CreateExtractElement(v, uint64_t(0)));
        r->eraseFromParent();
    }
    return count;
}

static void protectTransitions(Module &m)
{
    auto &ctx = m.getContext();
    auto *fn = FunctionType::get(Type::getVoidTy(ctx), false);
    auto *clobber = InlineAsm::get(fn, "", "~{rbx},~{rsi},~{rdi},~{r12},~{r13},~{r14},~{r15}", true);
    auto *fixed = InlineAsm::get(fn, "", "~{rbx},~{rbp},~{rsi},~{rdi},~{r12},~{r13},~{r14},~{r15}", true);
    unsigned functions = 0, protectedSites = 0, spills = 0;
    for (auto &f : m)
    {
        if (f.isDeclaration())
            continue;
        bool anchor = false;
        SmallVector<GCStatepointInst *, 16> points;
        for (auto &i : instructions(f))
        {
            auto *call = dyn_cast<CallBase>(&i);
            if (!call)
                continue;
            auto *point = dyn_cast<GCStatepointInst>(call);
            auto *target = point ? point->getActualCalledFunction() : call->getCalledFunction();
            if (!target || !transition(target->getName()))
                continue;
            anchor = true;
            if (point)
                points.push_back(point);
        }
        if (!anchor)
            continue;
        // Fixed frames, including joined homes, retain their verified RSP
        // addressing. The dynamic frame base is already saved by Win64.
        bool fp = f.hasPersonalityFn() || f.getFnAttribute("frame-pointer").getValueAsString() == "all";
        for (auto &i : instructions(f))
            if (auto *a = dyn_cast<AllocaInst>(&i))
                fp |= !a->isStaticAlloca() || a->getAlign() > Align(16);
        if (fp)
            f.addFnAttr("frame-pointer", "all");
        ++functions;
        IRBuilder<> b(&*f.getEntryBlock().getFirstInsertionPt());
        b.CreateCall(fp ? clobber : fixed)->setDoesNotThrow();
        for (auto *p : points)
        {
            ++protectedSites;
            spills += onStack(p);
        }
    }
    errs() << "register-boundaries=" << functions << " protected-sites=" << protectedSites
           << " protected-spills=" << spills << "\n";
}
} // namespace RegisterRoots
