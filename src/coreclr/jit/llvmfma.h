// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVMFMA_H
#define LLVMFMA_H

#include "llvmavx.h"

static llvm::Value* lowerFma(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> storage)
{
    using namespace llvm;
    llvmavx::Arguments args(builder, op, storage);
    StringRef name = args.name;
    bool scalar = name.consume_back("Scalar");
    bool negate = name.consume_back("Negated");
    Value* a = args[0];
    Value* b = args[1];
    Value* c = args[2];
    Value* result;

    if (name == "MultiplyAddSubtract" || name == "MultiplySubtractAdd")
    {
        bool wide = a->getType()->getPrimitiveSizeInBits() == 256;
        bool single = a->getType()->getScalarType()->isFloatTy();
        Intrinsic::ID id = single ? (wide ? Intrinsic::x86_fma_vfmaddsub_ps_256 : Intrinsic::x86_fma_vfmaddsub_ps)
                                  : (wide ? Intrinsic::x86_fma_vfmaddsub_pd_256 : Intrinsic::x86_fma_vfmaddsub_pd);
        if (name == "MultiplySubtractAdd")
            c = builder.CreateFNeg(c);
        result = builder.CreateIntrinsic(id, {}, {a, b, c});
    }
    else
    {
        if (name != "MultiplyAdd" && name != "MultiplySubtract")
            return nullptr;

        if (scalar)
        {
            a = builder.CreateExtractElement(a, uint64_t(0));
            b = builder.CreateExtractElement(b, uint64_t(0));
            c = builder.CreateExtractElement(c, uint64_t(0));
        }
        if (negate)
            a = builder.CreateFNeg(a);
        if (name == "MultiplySubtract")
            c = builder.CreateFNeg(c);

        // A separate multiply and add would round twice. Scalar forms retain
        // all upper lanes of the original first operand, even when negated.
        result = builder.CreateIntrinsic(Intrinsic::fma, {a->getType()}, {a, b, c});
        if (scalar)
            result = builder.CreateInsertElement(args[0], result, uint64_t(0));
    }
    return builder.CreateAlignedStore(result, storage[0], Align(1));
}

#endif // LLVMFMA_H
