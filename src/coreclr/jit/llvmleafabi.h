// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The closed-world call graph is still available here, before the JIT
// serializes independent modules. An old caller must not link to a new
// definition. Non-leaves are lowered after optimization and frame selection.
namespace
{
bool IsLeafScalar(llvm::Type* type)
{
    return type->isIntegerTy(32) || type->isIntegerTy(64) || type->isFloatTy() || type->isDoubleTy();
}

bool HasLeafSignature(llvm::Function& fn, bool managed = false)
{
    auto parameter = [managed](llvm::Type* t) {
        return IsLeafScalar(t) || (managed && t->isPointerTy() && t->getPointerAddressSpace() == 1);
    };
    if (fn.isVarArg() || fn.arg_empty() || !fn.getArg(0)->getType()->isPointerTy() ||
        fn.getArg(0)->getType()->getPointerAddressSpace() != 0 ||
        !(parameter(fn.getReturnType()) || (managed && fn.getReturnType()->isVoidTy())) ||
        fn.hasComdat() || fn.hasPersonalityFn() || fn.hasPrefixData() || fn.hasPrologueData() ||
        fn.hasFnAttribute(llvm::Attribute::AllocSize) || fn.hasAddressTaken())
        return false;
    for (unsigned i = 1; i < fn.arg_size(); ++i)
        if (!parameter(fn.getArg(i)->getType()))
            return false;
    return true;
}

std::string LeafTypeKey(llvm::Function& fn)
{
    // LLVM types from different compilation contexts cannot be compared
    // by address. With only scalars and an opaque pointer this is canonical.
    std::string type;
    llvm::raw_string_ostream out(type);
    fn.getFunctionType()->print(out);
    return out.str();
}

llvm::AttributeList DropHiddenAttributes(llvm::LLVMContext& ctx, llvm::AttributeList attrs, size_t before)
{
    llvm::SmallVector<llvm::AttributeSet, 8> params;
    for (unsigned i = 1; i < before; ++i)
        params.push_back(attrs.getParamAttrs(i));
    return llvm::AttributeList::get(ctx, attrs.getFnAttrs(), attrs.getRetAttrs(), params);
}

void RewriteScalarLeaf(llvm::Function& fn)
{
    auto& ctx = fn.getContext();
    auto* type = llvm::FunctionType::get(fn.getReturnType(), fn.getFunctionType()->params().drop_front(), false);
    auto* replacement = llvm::Function::Create(type, fn.getLinkage(), fn.getAddressSpace(),
                                               "__naot_leaf_v1_" + fn.getName(), fn.getParent());
    replacement->copyAttributesFrom(&fn);
    replacement->copyMetadata(&fn, 0);
    replacement->setAttributes(DropHiddenAttributes(ctx, fn.getAttributes(), fn.arg_size()));
    replacement->setCallingConv(llvm::CallingConv::C);
    replacement->addFnAttr("gc-leaf-function");
    replacement->addFnAttr("dotnet.native-leaf");
    for (unsigned i = 1; i < fn.arg_size(); ++i)
    {
        auto* arg = replacement->getArg(i - 1);
        arg->takeName(fn.getArg(i));
        fn.getArg(i)->replaceAllUsesWith(arg);
    }
    replacement->splice(replacement->end(), &fn);
    while (!fn.use_empty())
    {
        auto* call = llvm::cast<llvm::CallInst>(fn.user_back());
        llvm::SmallVector<llvm::Value*, 8> args;
        for (unsigned i = 1; i < call->arg_size(); ++i)
            args.push_back(call->getArgOperand(i));
        auto* direct = llvm::CallInst::Create(type, replacement, args, "", call);
        direct->setCallingConv(llvm::CallingConv::C);
        direct->setAttributes(DropHiddenAttributes(ctx, call->getAttributes(), call->arg_size()));
        direct->setTailCallKind(call->getTailCallKind());
        direct->copyMetadata(*call);
        direct->setDebugLoc(call->getDebugLoc());
        direct->takeName(call);
        call->replaceAllUsesWith(direct);
        call->eraseFromParent();
    }
    fn.eraseFromParent();
}

void SelectScalarLeafAbi(SingleThreadedCompilationContext** contexts, int count,
                         const llvm::StringSet<>& candidates)
{
    llvm::StringMap<std::string> leaves;
    llvm::StringSet<> direct;
    bool extended = (JitConfig.JitLlvmCompact() & 0x100) != 0;
    llvm::StringSet<> rejected;
    for (int i = 0; i < count; ++i)
    {
        for (auto& fn : contexts[i]->Module)
        {
            if (fn.isDeclaration() || !candidates.contains(fn.getName()) ||
                !fn.hasGC() || fn.getGC() != "coreclr" || !fn.getAttributes().hasParamAttr(0, "dotnet.shadow"))
                continue;
            if (extended && fn.hasFnAttribute("dotnet.gc-prefix") && HasLeafSignature(fn, true) &&
                !fn.hasFnAttribute(llvm::Attribute::AlwaysInline) && !fn.getArg(0)->use_empty())
            {
                if (!leaves.try_emplace(fn.getName(), LeafTypeKey(fn)).second)
                    rejected.insert(fn.getName());
                direct.insert(fn.getName());
                continue;
            }
            if (!HasLeafSignature(fn) || !fn.getArg(0)->use_empty() || fn.hasFnAttribute("dotnet.gc-prefix"))
                continue;
            bool leaf = true;
            for (auto& block : fn)
                for (auto& inst : block)
                    if (llvm::isa<llvm::CallBase>(inst))
                        leaf = false;
            if (leaf && !leaves.try_emplace(fn.getName(), LeafTypeKey(fn)).second)
                rejected.insert(fn.getName());
        }
    }

    llvm::StringSet<> called;
    for (int i = 0; i < count; ++i)
    {
        for (auto& fn : contexts[i]->Module)
        {
            auto match = leaves.find(fn.getName());
            if (match == leaves.end())
                continue;
            bool managed = direct.contains(fn.getName());
            llvm::StringRef prefix = managed ? "__naot_direct_v2_" : "__naot_leaf_v1_";
            if (!HasLeafSignature(fn, managed) || LeafTypeKey(fn) != match->second ||
                fn.getParent()->getNamedValue((prefix + fn.getName()).str()))
            {
                rejected.insert(fn.getName());
                continue;
            }
            for (auto* use : fn.users())
            {
                auto* call = llvm::dyn_cast<llvm::CallBase>(use);
                if (!call || (!llvm::isa<llvm::CallInst>(call) && !(managed && llvm::isa<llvm::InvokeInst>(call))) ||
                    call->getCalledFunction() != &fn || call->isMustTailCall() ||
                    call->hasOperandBundles() || call->getFunctionType() != fn.getFunctionType() ||
                    call->getAttributes().hasFnAttr(llvm::Attribute::AllocSize))
                {
                    rejected.insert(fn.getName());
                    break;
                }
                called.insert(fn.getName());
            }
        }
    }

    for (int i = 0; i < count; ++i)
    {
        llvm::SmallVector<llvm::Function*, 32> work;
        for (auto& fn : contexts[i]->Module)
            if (called.contains(fn.getName()) && !rejected.contains(fn.getName()))
                work.push_back(&fn);
        for (auto* fn : work)
        {
            if (direct.contains(fn->getName()))
            {
                // Preserve both the call boundary and the original shadow
                // operand through Clang and physical slot analysis.
                fn->addFnAttr("dotnet.direct-abi");
                fn->addFnAttr(llvm::Attribute::NoInline);
            }
            else
                RewriteScalarLeaf(*fn);
        }
    }
}
}
