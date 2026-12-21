// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_X86_BASE_H
#define LLVM_X86_BASE_H

#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicsX86.h"

static llvm::Value* lowerX86Base(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> slots)
{
    using namespace llvm;
    op.consume_front("X64_");
    if (op == "Pause")
        return builder.CreateIntrinsic(Intrinsic::x86_sse2_pause, ArrayRef<Type*>(), {});

    auto load = [&](Type* type, unsigned i) { return builder.CreateAlignedLoad(type, slots[i], Align(1)); };
    if (op == "CpuId_Int32_Int32")
    {
        Type* word = builder.getInt32Ty();
        auto* signature = FunctionType::get(StructType::get(word, word, word, word), {word, word}, false);
        InlineAsm* cpuid = InlineAsm::get(signature, "cpuid", "={ax},={bx},={cx},={dx},0,2,~{memory}", true);
        Value* result = builder.CreateCall(cpuid, {load(word, 1), load(word, 2)});
        return builder.CreateAlignedStore(result, slots[0], Align(1));
    }

    bool isSigned = op.ends_with("_Int32") || op.ends_with("_Int64") || op.ends_with("_IntPtr");
    unsigned bits = op.ends_with("Ptr") ? builder.GetInsertBlock()->getModule()->getDataLayout().getPointerSizeInBits()
                                         : op.ends_with("32") ? 32 : 64;
    Type* word = builder.getIntNTy(bits);
    Type* wide = builder.getIntNTy(bits * 2);
    Value* low = load(word, 1);
    Value* high = load(word, 2);
    if (op.starts_with("BigMul_"))
    {
        Value* product = builder.CreateMul(builder.CreateIntCast(low, wide, isSigned),
                                           builder.CreateIntCast(high, wide, isSigned));
        // On little-endian x86 the tuple stores the low word first.
        return builder.CreateAlignedStore(product, slots[0], Align(1));
    }

    if (!op.starts_with("DivRem_"))
        return nullptr;

    // The managed stub checks for zero. Divide magnitudes so even signed
    // overflow can be reported as a managed exception without a hardware fault.
    Value* divisor = load(word, 3);
    divisor = builder.CreateSelect(builder.CreateIsNull(divisor), ConstantInt::get(word, 1), divisor);
    Value* negative = nullptr;
    Value* negateQuotient = nullptr;
    if (isSigned)
    {
        negative = builder.CreateICmpSLT(high, ConstantInt::get(word, 0));
        Value* negativeDivisor = builder.CreateICmpSLT(divisor, ConstantInt::get(word, 0));
        negateQuotient = builder.CreateXor(negative, negativeDivisor);
        divisor = builder.CreateSelect(negativeDivisor, builder.CreateNeg(divisor), divisor);
        Value* dividend = builder.CreateOr(builder.CreateShl(builder.CreateZExt(high, wide), bits),
                                           builder.CreateZExt(low, wide));
        dividend = builder.CreateSelect(negative, builder.CreateNeg(dividend), dividend);
        low = builder.CreateTrunc(dividend, word);
        high = builder.CreateTrunc(builder.CreateLShr(dividend, bits), word);
    }

    Value* overflow = builder.CreateICmpUGE(high, divisor);
    high = builder.CreateSelect(overflow, ConstantInt::get(word, 0), high);
    auto* pair = StructType::get(word, word);
    auto* signature = FunctionType::get(pair, {word, word, word}, false);
    InlineAsm* divide = InlineAsm::get(signature, bits == 32 ? "divl $4" : "divq $4",
                                        "={ax},={dx},0,1,r,~{flags}", false);
    Value* result = builder.CreateCall(divide, {low, high, divisor});
    if (isSigned)
    {
        Value* quotient = builder.CreateExtractValue(result, 0);
        Value* remainder = builder.CreateExtractValue(result, 1);
        Value* limit = builder.CreateAdd(ConstantInt::get(word, APInt::getSignedMaxValue(bits)),
                                         builder.CreateZExt(negateQuotient, word));
        overflow = builder.CreateOr(overflow, builder.CreateICmpUGT(quotient, limit));
        result = builder.CreateInsertValue(result, builder.CreateSelect(negateQuotient, builder.CreateNeg(quotient), quotient), 0);
        result = builder.CreateInsertValue(result, builder.CreateSelect(negative, builder.CreateNeg(remainder), remainder), 1);
    }
    builder.CreateAlignedStore(builder.CreateZExt(overflow, builder.getInt32Ty()), slots[4], Align(1));
    return builder.CreateAlignedStore(result, slots[0], Align(1));
}

#endif // LLVM_X86_BASE_H
