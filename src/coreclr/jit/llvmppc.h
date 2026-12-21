// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IRBuilder.h"

// The 750 backend has no paired-single register class. Keep both halves
// inside one asm block, including all loads before any (possibly aliasing)
// stores. GQR0 holds the SDK's default two-float format.
static void TryPairedSingle(llvm::StoreInst* store)
{
    using namespace llvm;
    auto* type = dyn_cast<FixedVectorType>(store->getValueOperand()->getType());
    if (!store->isSimple() || !type || !type->getElementType()->isFloatTy() ||
        (type->getNumElements() != 2 && type->getNumElements() != 4))
        return;
    unsigned pairs = type->getNumElements() / 2;

    // Accept a straight-line expression of two vector loads. Each value
    // uses at most two of the fourteen volatile floating-point registers.
    SmallVector<Instruction*, 7> values;
    Instruction* first = dyn_cast<Instruction>(store->getValueOperand());
    if (!first)
        return;

    // Inlined Vector64 operators can leave exception and null checks
    // between the arithmetic and store. Sink the expression past those
    // guards only on a single path with no writes or synchronization.
    Instruction* cursor = store;
    for (unsigned budget = 12; cursor != first; --budget)
    {
        if (budget == 0)
            return;
        if (Instruction* prev = cursor->getPrevNode())
        {
            cursor = prev;
            if (cursor != first && !isa<ICmpInst>(cursor))
            {
                auto* load = dyn_cast<LoadInst>(cursor);
                if (!load || !load->isSimple() || !load->getType()->isIntegerTy())
                    return;
            }
        }
        else
        {
            BasicBlock* pred = cursor->getParent()->getSinglePredecessor();
            if (!pred || !isa<BranchInst>(pred->getTerminator()))
                return;
            cursor = pred->getTerminator();
        }
    }

    while (first && values.size() < 5 && first->getType() == type && first->hasMetadata("naot.paired") &&
           (first->getOpcode() == Instruction::FAdd || first->getOpcode() == Instruction::FSub ||
            first->getOpcode() == Instruction::FMul || first->getOpcode() == Instruction::FDiv ||
            (isa<IntrinsicInst>(first) && cast<IntrinsicInst>(first)->getIntrinsicID() == Intrinsic::fma)))
    {
        values.push_back(first);
        first = first->getPrevNode();
    }
    auto* right = dyn_cast_or_null<LoadInst>(first);
    auto* left = right ? dyn_cast_or_null<LoadInst>(right->getPrevNode()) : nullptr;
    if (values.empty() || !left || !left->isSimple() || !right->isSimple() ||
        left->getType() != type || right->getType() != type || store->getValueOperand() != values.front())
        return;

    values.push_back(right);
    values.push_back(left);
    std::reverse(values.begin(), values.end());
    // No intermediate value can escape to the join block.
    for (auto* value : values)
    {
        for (auto* user : value->users())
        {
            if (user != store && !is_contained(values, user))
                return;
        }
    }

    // LLVM MC does not recognize Gekko mnemonics. The b constraint excludes
    // r0, which would mean a zero base address in psq_l and psq_st.
    std::string code;
    std::string constraints = "b,b,b,~{memory}";
    for (unsigned i = 0; i < values.size() * pairs; i++)
        constraints += ",~{f" + std::to_string(i) + "}";
    for (unsigned half = 0; half < pairs; half++)
    {
        for (unsigned i = 0; i < values.size(); i++)
        {
            unsigned dst = (i * pairs + half) << 21;
            if (i < 2)
            {
                code += ".long " + std::to_string(0xe0000000 | dst | (half * 8)) +
                        " | ($" + std::to_string(i) + " << 16)\n"; // psq_l
                continue;
            }

            auto* op = values[i];
            unsigned a = static_cast<unsigned>(llvm::find(values, op->getOperand(0)) - values.begin());
            unsigned b = static_cast<unsigned>(llvm::find(values, op->getOperand(1)) - values.begin());
            if (a >= i || b >= i)
                return;
            unsigned word = dst | ((a * pairs + half) << 16);
            unsigned rhs = b * pairs + half;
            if (isa<IntrinsicInst>(op))
            {
                // Only an explicit llvm.fma may contract into a paired multiply-add.
                unsigned c = static_cast<unsigned>(llvm::find(values, op->getOperand(2)) - values.begin());
                if (c >= i)
                    return;
                word |= 0x1000003a | (rhs << 6) | ((c * pairs + half) << 11); // ps_madd
            }
            else if (op->getOpcode() == Instruction::FMul)
                word |= 0x10000032 | (rhs << 6); // ps_mul
            else if (op->getOpcode() == Instruction::FDiv)
                word |= 0x10000024 | (rhs << 11); // ps_div
            else
                word |= (op->getOpcode() == Instruction::FAdd ? 0x1000002a : 0x10000028) | (rhs << 11);
            code += ".long " + std::to_string(word) + "\n";
        }
    }
    for (unsigned half = 0; half < pairs; half++)
    {
        unsigned src = ((static_cast<unsigned>(values.size()) - 1) * pairs + half) << 21;
        code += ".long " + std::to_string(0xf0000000 | src | (half * 8)) + " | ($2 << 16)\n"; // psq_st
    }

    // LoadUnsafe and StoreUnsafe allow unaligned addresses. Quantized
    // float accesses require word alignment, so keep the original path.
    Value* args[] = {left->getPointerOperand(), right->getPointerOperand(), store->getPointerOperand()};
    IRBuilder<> builder(store);
    if (llvm::any_of(args, [&](Value* arg) { return arg->getType() != builder.getPtrTy(); }))
        return;
    for (auto* value : values)
        value->moveBefore(store->getIterator());
    builder.SetInsertPoint(left);
    Value* bits = builder.getInt32(0);
    for (auto* arg : args)
        bits = builder.CreateOr(bits, builder.CreatePtrToInt(arg, builder.getInt32Ty()));
    Value* aligned = builder.CreateIsNull(builder.CreateAnd(bits, builder.getInt32(3)));
    BasicBlock* entry = left->getParent();
    BasicBlock* slow = entry->splitBasicBlock(left);
    BasicBlock* done = slow->splitBasicBlock(store->getNextNode());
    BasicBlock* fast = BasicBlock::Create(store->getContext(), "paired", entry->getParent(), slow);
    entry->getTerminator()->eraseFromParent();
    builder.SetInsertPoint(entry);
    builder.CreateCondBr(aligned, fast, slow);
    builder.SetInsertPoint(fast);
    auto* ptr = builder.getPtrTy();
    auto* signature = FunctionType::get(builder.getVoidTy(), {ptr, ptr, ptr}, false);
    builder.CreateCall(InlineAsm::get(signature, code, constraints, true), args);
    builder.CreateBr(done);
}

static void LowerPairedSingles(llvm::Module& module)
{
    // Splitting the block invalidates instruction iteration.
    llvm::SmallVector<llvm::StoreInst*> stores;
    for (auto& function : module)
    {
        for (auto& block : function)
        {
            for (auto& inst : block)
            {
                auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                auto* op = store ? llvm::dyn_cast<llvm::Instruction>(store->getValueOperand()) : nullptr;
                if (op && op->hasMetadata("naot.paired"))
                    stores.push_back(store);
            }
        }
    }
    for (auto* store : stores)
        TryPairedSingle(store);
}
