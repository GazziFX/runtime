// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "llvm/Transforms/Utils/ModuleUtils.h"

// Opt-in for audited Win64 methods with one contiguous prefix of GC slots,
// one precise unwind word, no padding, and no escaping raw/pinned locals.
struct PhysicalLocals
{
    std::map<std::string, unsigned> requested;
    DenseMap<Function*, AllocaInst*> homes;

    explicit PhysicalLocals(StringRef file)
    {
        if (file.empty())
            return;
        auto input = check(errorOrToExpected(MemoryBuffer::getFile(file)));
        StringRef lines = input->getBuffer();
        while (!lines.empty())
        {
            auto [line, more] = lines.split('\n');
            lines = more;
            line = line.trim();
            if (line.empty() || line.starts_with("#"))
                continue;
            auto [size, name] = line.split(' ');
            unsigned count;
            if (size.getAsInteger(10, count) || count > 32 || name.trim().empty() ||
                !requested.emplace(name.trim().str(), count).second)
                fail("invalid physical frame declaration: " + line);
        }
        if (requested.empty())
            fail("empty physical frame list");
    }

    void prepare(Function& f)
    {
        auto found = requested.find(f.getName().str());
        if (found == requested.end())
            return;
        auto& m = *f.getParent();
        auto* unwind = m.getNamedGlobal(("__unwind_info_" + f.getName()).str());
        if (!unwind || f.arg_empty() || f.hasPersonalityFn() || !f.getArg(0)->getType()->isPointerTy())
            fail("unsupported physical frame: " + f.getName());
        unsigned count = found->second;
        auto* shadow = f.getArg(0);
        IRBuilder<> entry(&*f.getEntryBlock().getFirstInsertionPt());
        auto* type = ArrayType::get(entry.getPtrTy(1), count);
        auto* frame = entry.CreateAlloca(type, nullptr, "gc.locals");
        frame->setAlignment(Align(8));
        if (count)
            homes[&f] = frame;
        bool header = false;

        // Only move the local data, preserving the unwind token and the
        // outgoing shadow argument for callers that still use the old ABI.
        SmallVector<Use*, 16> local;
        for (auto& use : shadow->uses())
        {
            auto* user = use.getUser();
            if (auto* gep = dyn_cast<GetElementPtrInst>(user))
            {
                APInt delta(64, 0);
                if (!gep->accumulateConstantOffset(m.getDataLayout(), delta) ||
                    delta.isNegative() || delta.getZExtValue() % 8)
                    fail("ambiguous frame offset in " + f.getName());
                if (delta.getZExtValue() == count * 8)
                {
                    for (auto* access : gep->users())
                    {
                        auto* store = dyn_cast<StoreInst>(access);
                        if (!store || store->getPointerOperand() != gep ||
                            store->getValueOperand() != ConstantExpr::getPtrToInt(unwind, entry.getInt64Ty()))
                            fail("wrong unwind slot in " + f.getName());
                        header = true;
                    }
                    continue;
                }
                if (delta.getZExtValue() > count * 8)
                    continue;
            }
            else if (!count)
            {
                auto* store = dyn_cast<StoreInst>(user);
                if (!store || store->getPointerOperand() != shadow ||
                    store->getValueOperand() != ConstantExpr::getPtrToInt(unwind, entry.getInt64Ty()))
                    fail("unexpected local in forwarding frame " + f.getName());
                header = true;
                continue;
            }
            else if (auto* cb = dyn_cast<CallInst>(user))
            {
                if (auto* zero = dyn_cast<MemSetInst>(cb))
                {
                    auto* len = dyn_cast<ConstantInt>(zero->getLength());
                    if (!len || len->getZExtValue() > count * 8)
                        fail("oversized frame init in " + f.getName());
                }
                else if (!cb->isArgOperand(&use) || (cb->getArgOperandNo(&use) != 1 &&
                         (cb->getArgOperandNo(&use) != 3 || !cb->getCalledFunction() ||
                          !requested.count(cb->getCalledFunction()->getName().str()))) ||
                         !cb->getCalledFunction() || !cb->getType()->isVoidTy())
                    fail("unsupported shadow argument in " + f.getName());
            }
            else if (!isa<LoadInst>(user) && !(isa<StoreInst>(user) && use.getOperandNo() == 1))
                fail("unsupported frame use in " + f.getName());
            local.push_back(&use);
        }
        if (!header)
            fail("missing unwind slot in " + f.getName());
        for (auto* use : local)
            use->set(frame);
        for (Instruction& i : instructions(f))
            if (auto* call = dyn_cast<CallInst>(&i))
                call->setTailCallKind(CallInst::TCK_NoTail);

        if (count)
        {
            entry.CreateMemSet(frame, entry.getInt8(0), count * 8, Align(8), true);
            // Keep only a native address for legacy suspension, allocation GC
            // and JitGcStress. No managed reference is stored in this region.
            entry.CreateMemSet(shadow, entry.getInt8(0), count * 8, Align(8), true);
            entry.CreateStore(frame, shadow, true);
            f.addFnAttr("dotnet.physical-locals", std::to_string(count));
        }
        else
        {
            f.addFnAttr("dotnet.forwarding-frame");
            frame->eraseFromParent();
        }

        // Unboxing and hidden thunks can have a different reflection IP or
        // no IP at all. The precise unwind token still identifies the frame.
        // Force a link error against a runtime that only knows shadow slots.
        auto* abi = m.getOrInsertGlobal("RhpLlvmPhysicalLocalsV1", entry.getInt8Ty());
        auto* record = ConstantStruct::getAnon({&f, unwind, entry.getInt64(count), abi});
        auto* desc = new GlobalVariable(m, record->getType(), true, GlobalValue::PrivateLinkage,
                                       record, "gc.local.info");
        desc->setSection(".llvmpf");
        desc->setAlignment(Align(8));
        appendToCompilerUsed(m, {desc});
    }

    // RS4GC cannot derive a heap base from addrspacecast. Keep the
    // stack address opaque to that analysis for exactly one call argument,
    // then restore the cast. This marker never reaches code generation.
    Function* marker = nullptr;
    void protectByrefs()
    {
        for (auto [method, block] : homes)
        {
            SmallVector<AddrSpaceCastInst*, 2> casts;
            for (auto& i : instructions(method))
                if (auto* c = dyn_cast<AddrSpaceCastInst>(&i))
                    if (c->getType()->getPointerAddressSpace() == 1 && isLocalByref(c))
                        casts.push_back(c);
            for (auto* c : casts)
            {
                IRBuilder<> builder(c);
                if (!marker)
                {
                    auto* type = FunctionType::get(builder.getPtrTy(1), {builder.getPtrTy()}, false);
                    marker = Function::Create(type, GlobalValue::ExternalLinkage,
                                              "dotnet.stack.byref", method->getParent());
                    marker->addFnAttr("gc-leaf-function");
                }
                c->replaceAllUsesWith(builder.CreateCall(marker, {c->getOperand(0)}));
                c->eraseFromParent();
            }
        }
    }

    bool isLocalByref(CastInst* cast) const
    {
        if (!isa<AddrSpaceCastInst>(cast) || !cast->hasOneUse())
            return false;
        auto found = homes.find(cast->getFunction());
        if (found == homes.end())
            return false;
        // A managed byref to a known fixed stack slot needs no moving
        // heap base. The contents of the slot have their own GCInfo pair.
        auto* gep = dyn_cast<GetElementPtrInst>(cast->getOperand(0));
        if (!gep || gep->getPointerOperand() != found->second)
            return false;
        for (auto& use : cast->uses())
        {
            auto* call = dyn_cast<CallInst>(use.getUser());
            if (!call || cast->getNextNode() != call || !call->isArgOperand(&use) ||
                !call->getCalledFunction() || !requested.count(call->getCalledFunction()->getName().str()) ||
                !call->getAttributes().hasParamAttr(call->getArgOperandNo(&use), "dotnet.byref"))
                return false;
        }
        return true;
    }

    void describe()
    {
        if (marker)
        {
            while (!marker->use_empty())
            {
                auto* call = cast<CallInst>(marker->user_back());
                IRBuilder<> ir(call);
                call->replaceAllUsesWith(ir.CreateAddrSpaceCast(call->getArgOperand(0), ir.getPtrTy(1)));
                call->eraseFromParent();
            }
            marker->eraseFromParent();
            marker = nullptr;
        }
        for (auto [method, block] : homes)
        {
            unsigned count = cast<ArrayType>(block->getAllocatedType())->getNumElements();
            SmallVector<Value*, 16> slots(2 * count, block);
            SmallVector<GCStatepointInst*, 16> calls;
            for (auto& ins : instructions(method))
                if (auto* sp = dyn_cast<GCStatepointInst>(&ins))
                    calls.push_back(sp);
            if (calls.empty())
                fail("no statepoints for physical locals in " + method->getName());
            for (auto* sp : calls)
            {
                if (!isa<CallInst>(sp) || sp->getOperandBundle(LLVMContext::OB_deopt))
                    fail("unexpected physical frame site");
                auto* copy = CallBase::addOperandBundle(sp, LLVMContext::OB_deopt,
                                                        OperandBundleDef("deopt", slots), sp);
                copy->takeName(sp);
                sp->replaceAllUsesWith(copy);
                sp->eraseFromParent();
            }
        }
    }
};
