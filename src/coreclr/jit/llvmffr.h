// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_FFR_H
#define LLVM_FFR_H

#include "llvm/IR/IRBuilder.h"

inline bool isSveFfrEntry(llvm::Function* function)
{
    return function->getName().starts_with("__naot_ffr_");
}

// The managed ABI has no predicate arguments. Transfer the logical FFR by
// value across calls that the importer leaves out of line, including MinOpts.
inline llvm::GlobalVariable* sveFfrTransfer(llvm::IRBuilder<>& builder)
{
    llvm::Module* module = builder.GetInsertBlock()->getModule();
    constexpr const char* name = "__naot_sve_ffr";
    llvm::GlobalVariable* slot = module->getGlobalVariable(name);
    if (slot == nullptr)
    {
        llvm::Type* type = builder.getInt128Ty();
        slot = new llvm::GlobalVariable(*module, type, false, llvm::GlobalValue::LinkOnceODRLinkage,
                                        llvm::ConstantInt::getAllOnesValue(type), name);
        slot->setThreadLocal(true);
        slot->setVisibility(llvm::GlobalValue::HiddenVisibility);
        if (module->getTargetTriple().isOSBinFormatCOFF())
            slot->setComdat(module->getOrInsertComdat(name));
    }
    return slot;
}

inline llvm::Value* sveFfrLocal(llvm::IRBuilder<>& builder)
{
    llvm::Function* function = builder.GetInsertBlock()->getParent();
    // Preserve the logical first-fault register across calls in this method.
    llvm::AllocaInst* state = nullptr;
    for (auto& instruction : function->getEntryBlock())
    {
        if (instruction.getMetadata("sve.ffr"))
        {
            state = llvm::cast<llvm::AllocaInst>(&instruction);
            break;
        }
    }
    if (state == nullptr)
    {
        llvm::IRBuilder<> entry(&function->getEntryBlock(), function->getEntryBlock().begin());
        state = entry.CreateAlloca(entry.getInt128Ty());
        state->setMetadata("sve.ffr", llvm::MDNode::get(entry.getContext(), {}));
        entry.CreateStore(llvm::ConstantInt::getAllOnesValue(entry.getInt128Ty()), state);
    }
    return state;
}

#endif // LLVM_FFR_H
