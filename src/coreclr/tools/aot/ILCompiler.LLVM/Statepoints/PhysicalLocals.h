// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "llvm/ADT/SetVector.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

// Opt-in for audited Win64 methods with one contiguous prefix of GC slots,
// one precise unwind word, no padding, and no escaping raw/pinned locals.
struct PhysicalLocals
{
    std::map<std::string, unsigned> requested;
    DenseMap<Function*, AllocaInst*> homes;

    bool automatic;
    unsigned selected = 0;
    unsigned joined = 0, joinedWords = 0;

    // A v4 frame may store the typed array at offset zero, immediately
    // followed by the unwind token, self, return slot and ABI cookie.
    static ArrayType* localArray(AllocaInst* block)
    {
        if (!block) return nullptr;
        auto* type = block->getAllocatedType();
        if (!block->getFunction()->hasFnAttribute("dotnet.joined-homes"))
            return dyn_cast<ArrayType>(type);
        auto* frame = dyn_cast<StructType>(type);
        if (!frame || frame->isOpaque() || frame->isPacked() || frame->getNumElements() != 2 ||
            frame->getElementType(1) != ArrayType::get(Type::getInt64Ty(block->getContext()), 4) ||
            block->getName() != "native.locals" || !block->isStaticAlloca() || block->isArrayAllocation())
            return nullptr;
        return dyn_cast<ArrayType>(frame->getElementType(0));
    }

    // analyze() has moved every local access to homes. Recheck that the
    // old allocation now has only token GEPs, never outgoing addresses.
    bool canJoin(Function& f, AllocaInst* original, unsigned bytes) const
    {
        auto* block = homes.lookup(&f);
        if (!block || !original || !f.hasGC() || f.getGC() != "coreclr" ||
            !f.hasFnAttribute("dotnet.win64-v4") || f.hasPersonalityFn())
            return false;
        auto* array = cast<ArrayType>(block->getAllocatedType());
        const auto& dl = f.getParent()->getDataLayout();
        auto size = array->getNumElements() * 8;
        if (bytes != size + 8 || dl.getTypeAllocSize(array) != size ||
            !f.hasFnAttribute("dotnet.native-roots") || original->use_empty())
            return false;
        for (auto* u : original->users())
        {
            auto* gep = dyn_cast<GetElementPtrInst>(u);
            APInt delta(64, 0);
            if (!gep || !gep->accumulateConstantOffset(dl, delta) || delta != size)
                return false;
            for (auto* user : gep->users())
            {
                auto* st = dyn_cast<StoreInst>(user);
                if (!st || st->getPointerOperand() != gep || !st->getValueOperand()->getType()->isIntegerTy(64))
                    return false;
            }
        }
        return true;
    }

    explicit PhysicalLocals(StringRef file, bool autoSelect = false) : automatic(autoSelect)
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

    static Value* frameBase(Function& f)
    {
        if (f.hasFnAttribute("dotnet.win64-v4") || f.hasFnAttribute("dotnet.reverse-entry"))
        {
            for (auto& i : f.getEntryBlock())
                if (auto* a = dyn_cast<AllocaInst>(&i); a && a->getMetadata("dotnet.frame"))
                    return a;
            return nullptr;
        }
        return !f.arg_empty() && f.getAttributes().hasParamAttr(0, "dotnet.shadow") &&
               f.getArg(0)->getType()->isPointerTy() ? f.getArg(0) : nullptr;
    }

    // Do not infer root kinds from pointer-sized stores. The JIT checks
    // the original LSSA layout and pinned locals. Recheck all remaining
    // uses of the frame address after Clang's interprocedural passes.
    static bool candidate(Function* f, unsigned& count, bool byrefCallee = false)
    {
        // A callee can lose its GC strategy while processing the module.
        // That does not change the type of its parameter or the provenance
        // of a caller's fixed local. Keep this proof stable until protectByrefs.
        if (!f || f->isDeclaration() ||
            (!(f->hasGC() && f->getGC() == "coreclr") &&
             !(byrefCallee && f->hasFnAttribute("dotnet.shadow-only"))) ||
            f->hasPersonalityFn() || !frameBase(*f))
            return false;
        auto prefix = f->getFnAttribute("dotnet.gc-prefix");
        return prefix.isValid() && !prefix.getValueAsString().getAsInteger(10, count) && count <= 32;
    }

    static bool localAccess(Use& use, unsigned remaining, bool automatic)
    {
        User* user = use.getUser();
        if (auto* cb = dyn_cast<CallInst>(user))
        {
            if (auto* zero = dyn_cast<MemSetInst>(cb))
            {
                auto* len = dyn_cast<ConstantInt>(zero->getLength());
                return len && len->getZExtValue() <= remaining && matchZero(zero->getValue());
            }
            if (!cb->isArgOperand(&use) || !cb->getCalledFunction() || !cb->getType()->isVoidTy())
                return false;
            unsigned arg = cb->getArgOperandNo(&use);
            if (cb->getFunction()->hasFnAttribute("dotnet.win64-v4") ? (arg != 0 && arg != 2) : (arg != 1 && arg != 3))
                return false;
            if (!automatic)
                return true;
            auto* callee = cb->getCalledFunction();
            // The aggregate input or return buffer is a fixed local. Reject
            // an indirect or capturing callee and an unknown buffer extent.
            if (arg >= callee->arg_size() || !callee->hasGC() || callee->getGC() != "coreclr" ||
                !cb->doesNotCapture(arg))
                return false;
            auto* param = callee->getArg(arg);
            uint64_t bytes = std::max(param->getDereferenceableBytes(), param->getDereferenceableOrNullBytes());
            return bytes && bytes <= remaining;
        }

        Type* type;
        if (auto* load = dyn_cast<LoadInst>(user))
            type = load->getType();
        else if (auto* store = dyn_cast<StoreInst>(user))
        {
            if (use.getOperandNo() != 1)
                return false;
            if (matchZero(store->getValueOperand()))
                return store->getModule()->getDataLayout().getTypeStoreSize(store->getValueOperand()->getType())
                       .getKnownMinValue() <= remaining;
            type = store->getValueOperand()->getType();
        }
        else
            return false;
        unsigned width = 8;
        if (auto* vector = dyn_cast<FixedVectorType>(type))
        {
            type = vector->getElementType();
            width *= vector->getNumElements();
        }
        return !automatic || (width <= remaining && type->isPointerTy() && type->getPointerAddressSpace() == 1);
    }

    static bool matchZero(Value* v)
    {
        auto* c = dyn_cast<Constant>(v);
        return c && c->isNullValue();
    }

    // Clang can merge identical outgoing arguments at loop headers. Only
    // accept a PHI if every path contributes exactly the same boundary.
    static bool outgoing(GetElementPtrInst* gep, Value* shadow, uint64_t bytes)
    {
        auto callArgument = [](Use& use) {
            auto* call = dyn_cast<CallInst>(use.getUser());
            return call && call->isArgOperand(&use) && call->getArgOperandNo(&use) == 0;
        };
        for (auto& use : gep->uses())
        {
            if (callArgument(use))
                continue;
            auto* phi = dyn_cast<PHINode>(use.getUser());
            if (!phi)
                return false;
            for (auto& input : phi->incoming_values())
            {
                auto* source = dyn_cast<GetElementPtrInst>(input.get());
                APInt delta(64, 0);
                if (!source || source->getPointerOperand() != shadow ||
                    !source->accumulateConstantOffset(gep->getModule()->getDataLayout(), delta) ||
                    delta != bytes)
                    return false;
            }
            for (auto& next : phi->uses())
                if (!callArgument(next))
                    return false;
        }
        return true;
    }

    // An inlined copy still writes the original unwind token but its first
    // slot is an ordinary GC root. Never interpret such a slot as a native
    // buffer address. The final audit repeats the check across modules.
    static bool exclusiveToken(Function& owner, GlobalVariable* unwind)
    {
        for (auto* use : unwind->users())
        {
            auto* encoded = dyn_cast<ConstantExpr>(use);
            if (!encoded || encoded->getOpcode() != Instruction::PtrToInt)
                return false;
            for (auto* user : encoded->users())
            {
                auto* store = dyn_cast<StoreInst>(user);
                if (!store || store->getFunction() != &owner)
                    return false;
            }
        }
        return true;
    }

    // An AS0 copy would be invisible to gc.relocate. Accept only immediate
    // loads, stores or barrier arguments with no intervening call.
    static bool noEscapingCasts(Function& f)
    {
        for (auto& i : instructions(f))
        {
            auto* cast = dyn_cast<AddrSpaceCastInst>(&i);
            if (!cast || cast->getSrcAddressSpace() != 1)
                continue;
            for (auto& use : cast->uses())
            {
                auto* user = dyn_cast<Instruction>(use.getUser());
                if (!user || user->getParent() != i.getParent() || !i.comesBefore(user))
                    return false;
                for (auto* p = i.getNextNode(); p != user; p = p->getNextNode())
                    if (isa<CallBase>(p))
                        return false;
                if (auto* call = dyn_cast<CallInst>(user))
                {
                    if (!call->getCalledFunction() || !call->isArgOperand(&use) || call->getArgOperandNo(&use))
                        return false;
                    auto name = call->getCalledFunction()->getName();
                    if (name != "RhpAssignRef" && name != "RhpCheckedAssignRef" &&
                        !call->getCalledFunction()->hasFnAttribute("dotnet.inline-barrier"))
                        return false;
                }
                else if (!isa<LoadInst>(user) && !(isa<StoreInst>(user) && use.getOperandNo() == 1))
                    return false;
            }
        }
        return true;
    }

    bool analyze(Function& f, GlobalVariable* unwind, unsigned count, SmallVectorImpl<Use*>& local) const
    {
        auto* shadow = frameBase(f);
        auto* token = ConstantExpr::getPtrToInt(unwind, Type::getInt64Ty(f.getContext()));
        bool header = false;
        for (auto& use : shadow->uses())
        {
            if (auto* gep = dyn_cast<GetElementPtrInst>(use.getUser()))
            {
                APInt delta(64, 0);
                if (!gep->accumulateConstantOffset(f.getParent()->getDataLayout(), delta) ||
                    delta.isNegative() || delta.getZExtValue() % 8)
                    return false;
                uint64_t offset = delta.getZExtValue();
                if (offset > count * 8)
                {
                    if (automatic && (offset != (count + 1) * 8 || !outgoing(gep, shadow, offset)))
                        return false;
                    continue;
                }
                if (offset == count * 8)
                {
                    for (auto* access : gep->users())
                    {
                        auto* store = dyn_cast<StoreInst>(access);
                        if (!store || store->getPointerOperand() != gep || store->getValueOperand() != token)
                            return false;
                        header = true;
                    }
                    continue;
                }
                if (automatic)
                {
                    for (auto& access : gep->uses())
                    {
                        auto* cast = dyn_cast<AddrSpaceCastInst>(access.getUser());
                        if (cast ? !isLocalByref(cast, shadow) :
                            !localAccess(access, count * 8 - static_cast<unsigned>(offset), true))
                            return false;
                    }
                }
            }
            else if (!count)
            {
                auto* store = dyn_cast<StoreInst>(use.getUser());
                if (!store || store->getPointerOperand() != shadow || store->getValueOperand() != token)
                    return false;
                header = true;
                continue;
            }
            else if (!localAccess(use, count * 8, automatic))
                return false;
            local.push_back(&use);
        }
        return header;
    }

    // A write-only copy of a scalar gc-live value needs no second slot.
    // Keep an entire prefix if any of its addresses escape, a slot is
    // redefined, or we cannot prove the representation of every write.
    static bool removeCopies(Function& f, GlobalVariable*& unwind, unsigned count)
    {
        if (!count || !f.hasFnAttribute("dotnet.win64-v4") || !f.hasFnAttribute("dotnet.native-roots"))
            return false;
        StringRef kinds = f.getFnAttribute("dotnet.native-roots").getValueAsString();
        if (kinds.size() != count + 1 || kinds.back() != '-' ||
            kinds.take_front(count).find_first_not_of("ob") != StringRef::npos)
            return false;

        auto& m = *f.getParent();
        const auto& dl = m.getDataLayout();
        SmallVector<Instruction*, 16> writes;
        SmallVector<GetElementPtrInst*, 8> addresses;
        SmallVector<bool, 8> seen(count, false);
        auto check = [&](Use& u, unsigned index) {
            auto* i = cast<Instruction>(u.getUser());
            if (auto* st = dyn_cast<StoreInst>(i))
            {
                auto* v = st->getValueOperand();
                if (!st->isSimple() || u.getOperandNo() != 1) return false;
                if (!matchZero(v))
                {
                    if (v->getType() != PointerType::get(f.getContext(), 1) ||
                        seen[index] || isa<PHINode>(v)) return false;
                    seen[index] = true;
                }
            }
            else if (auto* zero = dyn_cast<MemSetInst>(i))
            {
                if (zero->isVolatile() || !matchZero(zero->getValue())) return false;
            }
            else return false;
            writes.push_back(i);
            return true;
        };
        // analyze() has already bounded each write to the prefix. The
        // only remaining use permitted is the verified unwind token.
        auto* base = frameBase(f);
        SmallVector<GetElementPtrInst*, 2> headers;
        for (auto& use : base->uses())
        {
            if (auto* gep = dyn_cast<GetElementPtrInst>(use.getUser()))
            {
                APInt delta(64, 0);
                if (!gep->accumulateConstantOffset(dl, delta) || delta.ugt(count * 8))
                    return false;
                if (delta == count * 8)
                {
                    headers.push_back(gep);
                    continue;
                }
                for (auto& u : gep->uses())
                    if (!check(u, delta.getZExtValue() / 8)) return false;
                addresses.push_back(gep);
            }
            else if (!check(use, 0)) return false;
        }
        if (headers.empty()) return false;
        for (auto* i : writes) i->eraseFromParent();
        for (auto* gep : addresses) gep->eraseFromParent();
        for (auto* header : headers)
        {
            header->replaceAllUsesWith(base);
            header->eraseFromParent();
        }
        // The ILC token is defined in a different data module. Give this
        // method a distinct one-word descriptor with an empty root bitmap.
        auto* layout = ConstantInt::get(Type::getInt16Ty(f.getContext()), 1);
        auto* compact = new GlobalVariable(m, layout->getType(), true, GlobalValue::ExternalLinkage,
                                           layout, "__native_unwind_info_" + f.getName());
        unwind->replaceAllUsesWith(compact);
        unwind = compact;
        f.addFnAttr("dotnet.promoted-homes", std::to_string(count));
        f.addFnAttr("dotnet.native-size", "8");
        f.addFnAttr("dotnet.native-roots", "-");
        f.addFnAttr("dotnet.gc-prefix", "0");
        return true;
    }

    void prepare(Function& f)
    {
        unsigned count;
        if (automatic)
        {
            if (!candidate(&f, count))
                return;
        }
        else
        {
            auto found = requested.find(f.getName().str());
            if (found == requested.end())
                return;
            count = found->second;
        }
        auto& m = *f.getParent();
        auto* unwind = m.getNamedGlobal(("__unwind_info_" + f.getName()).str());
        SmallVector<Use*, 16> local;
        if (!unwind || !frameBase(f) || f.hasPersonalityFn() ||
            !exclusiveToken(f, unwind) || (automatic && !noEscapingCasts(f)) || !analyze(f, unwind, count, local))
        {
            if (automatic)
                return;
            fail("unsupported physical frame: " + f.getName());
        }
        ++selected;
        if (automatic && removeCopies(f, unwind, count))
        {
            local.clear();
            count = 0;
        }
        auto* shadow = frameBase(f);
        IRBuilder<> entry(&*f.getEntryBlock().getFirstInsertionPt());
        auto* type = ArrayType::get(entry.getPtrTy(1), count);
        auto* frame = entry.CreateAlloca(type, nullptr, "gc.locals");
        frame->setAlignment(Align(8));
        if (count)
            homes[&f] = frame;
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
            if (!f.hasFnAttribute("dotnet.native-size"))
            {
                entry.CreateMemSet(shadow, entry.getInt8(0), count * 8, Align(8), true);
                entry.CreateStore(frame, shadow, true);
            }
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
    // fixed address opaque to that analysis, then restore the cast. This
    // marker never reaches code generation.
    Function* marker = nullptr;
    Value* fixedByref(Instruction* before, Value* address)
    {
        IRBuilder<> builder(before);
        if (!marker)
        {
            auto* type = FunctionType::get(builder.getPtrTy(1), {builder.getPtrTy()}, false);
            marker = Function::Create(type, GlobalValue::ExternalLinkage, "dotnet.stack.byref", before->getModule());
            marker->addFnAttr("gc-leaf-function");
        }
        return builder.CreateCall(marker, {address});
    }

    void protect(AddrSpaceCastInst* c)
    {
        c->replaceAllUsesWith(fixedByref(c, c->getOperand(0)));
        c->eraseFromParent();
    }

    // Full LTO can share the conversion of a TLS cell address across calls.
    // The address is native and stable on this thread. The *contents* are a
    // normal movable object, registered by GetInlinedThreadStaticBaseSlow.
    // Materialize the byref only at each call so no AS1 alias is live across
    // a safepoint. Leave every other integer conversion to shadowReason.
    unsigned isolateTlsByrefs(Module& m)
    {
        auto* slow = m.getFunction("S_P_CoreLib_Internal_Runtime_ThreadStatics__GetInlinedThreadStaticBaseSlow");
        auto* cell = m.getNamedGlobal("tls_InlinedThreadStatics");
        if (!slow || !cell || !cell->isThreadLocal() || cell->getAddressSpace() != 0 ||
            !cell->getValueType()->isPointerTy() || slow->isVarArg() || slow->arg_size() != 1 ||
            !slow->hasFnAttribute("dotnet.win64-v4") || !slow->getAttributes().hasParamAttr(0, "dotnet.byref") ||
            slow->getReturnType() != PointerType::get(m.getContext(), 1) ||
            slow->getArg(0)->getType() != slow->getReturnType())
            return 0;

        SmallSetVector<IntToPtrInst*, 16> candidates;
        for (auto* u : slow->users())
        {
            auto* call = dyn_cast<CallInst>(u);
            if (!call || call->getCalledFunction() != slow || !call->getFunction()->hasGC() ||
                call->getFunction()->getGC() != "coreclr" || !call->getFunction()->hasFnAttribute("dotnet.win64-v4"))
                continue;
            if (auto* cast = dyn_cast<IntToPtrInst>(call->getArgOperand(0)))
                candidates.insert(cast);
        }

        unsigned count = 0;
        for (auto* cast : candidates)
        {
            auto* bits = dyn_cast<PtrToIntInst>(cast->getOperand(0));
            if (!bits || !bits->getType()->isIntegerTy(64) || !bits->hasOneUse())
                continue;
            auto* address = dyn_cast<IntrinsicInst>(bits->getOperand(0));
            if (!address || address->getIntrinsicID() != Intrinsic::threadlocal_address ||
                address->getArgOperand(0) != cell)
                continue;
            if (!llvm::all_of(cast->uses(), [&](Use& use) {
                    auto* call = dyn_cast<CallInst>(use.getUser());
                    return call && call->getCalledFunction() == slow && !call->hasOperandBundles() &&
                        !call->isMustTailCall() && call->isArgOperand(&use) && call->getArgOperandNo(&use) == 0;
                }))
                continue;

            for (auto& use : make_early_inc_range(cast->uses()))
            {
                use.set(fixedByref(llvm::cast<CallInst>(use.getUser()), address));
                ++count;
            }
            cast->eraseFromParent();
            bits->eraseFromParent();
        }
        return count;
    }

    // An inlined blocking collection may be inside a mixed legacy frame.
    // Its byrefs to fixed offsets of the incoming shadow region are stable
    // native addresses, even if copied to another local. This ONLY enables
    // the PC map. Legacy slots and their pointees retain their normal pins.
    void protectCollectionByrefs(Function& f)
    {
        if (!frameBase(f) || f.hasPersonalityFn() || homes.count(&f) || f.hasFnAttribute("dotnet.forwarding-frame"))
            return;
        bool collect = false;
        SmallVector<AddrSpaceCastInst*, 2> casts;
        for (auto& i : instructions(f))
        {
            if (auto* cb = dyn_cast<CallInst>(&i))
                collect |= cb->getCalledFunction() && cb->getCalledFunction()->getName() == "GC_Collect";
            auto* c = dyn_cast<AddrSpaceCastInst>(&i);
            if (!c || c->getDestAddressSpace() != 1 || c->getSrcAddressSpace() != 0)
                continue;
            auto* gep = dyn_cast<GetElementPtrInst>(c->getOperand(0));
            APInt offset(64, 0);
            if (!gep || !gep->isInBounds() || gep->getPointerOperand() != frameBase(f) ||
                !gep->accumulateConstantOffset(f.getParent()->getDataLayout(), offset) || offset.isNegative())
                return;
            casts.push_back(c);
        }
        if (collect && !casts.empty())
        {
            for (auto* c : casts)
                protect(c);
            f.addFnAttr("dotnet.collection-byrefs", std::to_string(casts.size()));
        }
    }

    // Opaque conversions preclude relocation. Reserve metadata only for
    // known suspension helpers in fixed Win64 frames. The object pass
    // determines their exact return PCs and validates unwind sizes.
    static bool allocationHelper(StringRef n)
    {
        return n == "RhpNewFast" || n == "RhpNewArrayFast" || n == "RhpNewPtrArrayFast" ||
               n == "RhpNewFinalizable" || n == "RhNewString" || n == "RhAllocateNewObject" ||
               n == "RhAllocateNewArray";
    }

    // The JIT's last-use marker has no instructions, no memory access
    // and no safepoint. Other inline assembly still requires fallback.
    static bool isKeepAlive(const CallBase& call)
    {
        auto* marker = dyn_cast<InlineAsm>(call.getCalledOperand());
        return marker && marker->hasSideEffects() && marker->getAsmString().empty() &&
               marker->getConstraintString() == "r" && isa<CallInst>(call) && !call.hasOperandBundles() &&
               call.getType()->isVoidTy() && call.doesNotThrow() && call.hasFnAttr("gc-leaf-function") &&
               call.arg_size() == 1 && call.getArgOperand(0)->getType()->isPointerTy() &&
               call.getArgOperand(0)->getType()->getPointerAddressSpace() == 1;
    }

    static void mapPinnedCalls(Function& f, bool native)
    {
        if ((!native && !frameBase(f)) || (native && !f.hasFnAttribute("dotnet.win64-v4")) ||
            (f.hasPersonalityFn() && !WinEH::supported(f)))
            return;
        unsigned alloc = 0, transitions = 0, polls = 0, stress = 0;
        for (auto& i : instructions(f))
        {
            if (auto* a = dyn_cast<AllocaInst>(&i))
                if (!a->isStaticAlloca() || a->getAlign() > Align(16))
                    return;
            if (auto* call = dyn_cast<CallBase>(&i))
            {
                if (call->isMustTailCall() || (call->isInlineAsm() && !isKeepAlive(*call)) || isa<CallBrInst>(i))
                    return;
                if (auto* callee = call->getCalledFunction())
                {
                    alloc += allocationHelper(callee->getName());
                    transitions += native && callee->getName() == "RhpPInvoke";
                    polls += native && callee->getName() == "RhpGcPoll";
                    stress += native && callee->getName() == "RhpGcStressOnce";
                }
            }
        }
        auto& m = *f.getParent();
        if (alloc)
            reserveCalls(f, alloc, ".llvmpc", "dotnet.pinned-allocator");
        // The helper returns before the native callee runs. Its PC identifies
        // the transition only, never a set of relocatable statepoint spills.
        if (!native || !f.hasFnAttribute("dotnet.native-size") ||
            !m.getNamedGlobal(("__unwind_info_" + f.getName()).str()))
            return;
        if (transitions)
            reserveCalls(f, transitions, ".llvmpi", "dotnet.pinned-transition");
        if (polls)
            reserveCalls(f, polls, ".llvmpp", "dotnet.pinned-poll");
        if (stress)
            reserveCalls(f, stress, ".llvmps", "dotnet.pinned-stress");
    }

    static void reserveCalls(Function& f, unsigned count, StringRef section, StringRef attribute)
    {
        auto& m = *f.getParent();
        auto* zero = ConstantInt::get(Type::getInt32Ty(f.getContext()), 0);
        auto* row = ConstantStruct::getAnon({&f, zero, zero});
        auto* type = ArrayType::get(row->getType(), count);
        SmallVector<Constant*, 8> rows(count, row);
        auto* table = new GlobalVariable(m, type, true, GlobalValue::PrivateLinkage,
                                          ConstantArray::get(type, rows), "pinned.sites");
        table->setSection(section);
        table->setAlignment(Align(8));
        appendToCompilerUsed(m, {table});
        f.addFnAttr(attribute);
    }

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
                protect(c);
        }
    }

    bool isLocalByref(CastInst* cast, Value* block = nullptr) const
    {
        if (!isa<AddrSpaceCastInst>(cast) || !cast->hasOneUse())
            return false;
        if (!block)
            block = homes.lookup(cast->getFunction());
        if (!block)
            return false;
        unsigned words;
        // A managed byref to a known fixed stack slot needs no moving
        // heap base. The contents of the slot have their own GCInfo pair.
        auto* gep = dyn_cast<GetElementPtrInst>(cast->getOperand(0));
        if (!gep || gep->getPointerOperand() != block)
            return false;
        for (auto& use : cast->uses())
        {
            auto* call = dyn_cast<CallInst>(use.getUser());
            if (!call || cast->getNextNode() != call || !call->isArgOperand(&use) ||
                !call->getCalledFunction() || (automatic ? !candidate(call->getCalledFunction(), words, true) :
                 !requested.count(call->getCalledFunction()->getName().str())) ||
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
            auto* array = localArray(block);
            if (!array) fail("invalid physical locals in " + method->getName());
            unsigned count = array->getNumElements();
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
