// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef _LLVM_BMI_H_
#define _LLVM_BMI_H_

#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvmtargetfeatures.h"

// Keep portable arithmetic in the caller. Only the instructions requiring
// a specific ISA need a separate function behind a runtime feature test.
static llvm::Value* emitBmiInstruction(llvm::IRBuilder<>& builder, llvm::Intrinsic::ID id, llvm::Value* value,
                                       llvm::Value* control, llvm::StringRef feature, bool optional)
{
    using namespace llvm;
    if (!optional)
        return builder.CreateIntrinsic(id, {value, control});

    // Pass scalar values across the feature boundary so no managed argument
    // or result slot escapes to the leaf.
    Module* module = builder.GetInsertBlock()->getModule();
    std::string symbol = ("__llvm_optional_" + Intrinsic::getBaseName(id)).str();
    Function* leaf = module->getFunction(symbol);
    if (leaf == nullptr)
    {
        leaf = Function::Create(Intrinsic::getType(builder.getContext(), id), Function::InternalLinkage, symbol, module);
        leaf->addFnAttr(Attribute::InlineHint);
        addTargetFeatures(leaf, feature);
        IRBuilder<> body(llvm::BasicBlock::Create(builder.getContext(), "entry", leaf));
        body.CreateRet(body.CreateIntrinsic(id, {leaf->getArg(0), leaf->getArg(1)}));
    }
    return builder.CreateCall(leaf, {value, control});
}

static llvm::Value* lowerBmi(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> args,
                             bool optional = false)
{
    using namespace llvm;
    bool bmi2 = op.consume_front("Bmi2_");
    if (!bmi2 && !op.consume_front("Bmi1_"))
        return nullptr;
    StringRef feature = bmi2 ? "+bmi2" : "+bmi";
    if (!optional)
        addTargetFeatures(builder.GetInsertBlock()->getParent(), feature);

    bool wide = op.consume_front("X64_");
    IntegerType* type = wide ? builder.getInt64Ty() : builder.getInt32Ty();
    auto load = [&](unsigned index, Type* ty) {
        return builder.CreateAlignedLoad(ty, args[index], Align(1));
    };
    Value* value = load(1, type);
    Value* result;
    if (op.starts_with("AndNot_"))
        result = builder.CreateAnd(builder.CreateNot(value), load(2, type));
    else if (op.starts_with("ExtractLowestSetBit_"))
        result = builder.CreateAnd(value, builder.CreateNeg(value));
    else if (op.starts_with("GetMaskUpToLowestSetBit_"))
        result = builder.CreateXor(value, builder.CreateSub(value, ConstantInt::get(type, 1)));
    else if (op.starts_with("ResetLowestSetBit_"))
        result = builder.CreateAnd(value, builder.CreateSub(value, ConstantInt::get(type, 1)));
    else if (op.starts_with("TrailingZeroCount_"))
        result = builder.CreateBinaryIntrinsic(Intrinsic::cttz, value, builder.getFalse());
    else if (op.starts_with("BitFieldExtract_"))
    {
        Value* control;
        if (args.size() == 4)
        {
            Value* start = builder.CreateZExt(load(2, builder.getInt8Ty()), type);
            Value* length = builder.CreateZExt(load(3, builder.getInt8Ty()), type);
            control = builder.CreateOr(start, builder.CreateShl(length, 8));
        }
        else
            control = builder.CreateZExt(load(2, builder.getInt16Ty()), type);

        result = emitBmiInstruction(builder, wide ? Intrinsic::x86_bmi_bextr_64 : Intrinsic::x86_bmi_bextr_32,
                                    value, control, feature, optional);
    }
    else if (op.starts_with("MultiplyNoFlags_"))
    {
        // The managed API returns the high half and optionally writes the low half.
        Type* productType = builder.getIntNTy(type->getBitWidth() * 2);
        Value* product = builder.CreateMul(builder.CreateZExt(value, productType),
                                           builder.CreateZExt(load(2, type), productType));
        if (args.size() == 4)
            builder.CreateAlignedStore(builder.CreateTrunc(product, type), load(3, builder.getPtrTy()), Align(1));
        result = builder.CreateTrunc(builder.CreateLShr(product, type->getBitWidth()), type);
    }
    else
    {
        Intrinsic::ID instruction;
        if (op.starts_with("ZeroHighBits_"))
            instruction = wide ? Intrinsic::x86_bmi_bzhi_64 : Intrinsic::x86_bmi_bzhi_32;
        else if (op.starts_with("ParallelBitDeposit_"))
            instruction = wide ? Intrinsic::x86_bmi_pdep_64 : Intrinsic::x86_bmi_pdep_32;
        else if (op.starts_with("ParallelBitExtract_"))
            instruction = wide ? Intrinsic::x86_bmi_pext_64 : Intrinsic::x86_bmi_pext_32;
        else
            return nullptr;

        result = emitBmiInstruction(builder, instruction, value, load(2, type), feature, optional);
    }

    return builder.CreateAlignedStore(result, args[0], Align(1));
}

#endif
