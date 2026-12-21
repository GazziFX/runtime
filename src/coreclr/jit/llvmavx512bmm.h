// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_AVX512BMM_H
#define LLVM_AVX512BMM_H

#include "llvm/IR/IRBuilder.h"

// LLVM 22 has no BMM intrinsics. Represent each 16x16 matrix as 16 rows
// of i16, with two independent matrices in a 512-bit operand.
static llvm::Value* lowerAvx512Bmm(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> args)
{
    using namespace llvm;
    auto [name, types] = op.split('_');
    unsigned width = types.starts_with("V512") ? 512 : types.starts_with("V256") ? 256 : 128;
    if (name == "ReverseBits")
    {
        auto* type = FixedVectorType::get(builder.getInt8Ty(), width / 8);
        Value* bytes = builder.CreateAlignedLoad(type, args[1], Align(1));
        Value* reversed = builder.CreateIntrinsic(Intrinsic::bitreverse, {type}, {bytes});
        return builder.CreateAlignedStore(reversed, args[0], Align(1));
    }

    bool xorReduction = name == "BitMultiplyMatrix16x16WithXorReduction";
    if (!xorReduction && name != "BitMultiplyMatrix16x16WithOrReduction")
        return nullptr;

    unsigned rows = width / 16;
    auto* type = FixedVectorType::get(builder.getInt16Ty(), rows);
    Value* result = builder.CreateAlignedLoad(type, args[1], Align(1));
    Value* left = builder.CreateAlignedLoad(type, args[2], Align(1));
    Value* right = builder.CreateAlignedLoad(type, args[3], Align(1));
    for (unsigned k = 0; k < 16; k++)
    {
        // Bit k of each left row selects row k of the matching right matrix.
        SmallVector<int, 32> indices;
        for (unsigned row = 0; row < rows; row++)
            indices.push_back((row & ~15u) + k);
        Value* rightRow = builder.CreateShuffleVector(right, indices);
        Value* mask = builder.CreateAShr(builder.CreateShl(left, 15 - k), 15);
        Value* product = builder.CreateAnd(mask, rightRow);
        result = xorReduction ? builder.CreateXor(result, product) : builder.CreateOr(result, product);
    }
    return builder.CreateAlignedStore(result, args[0], Align(1));
}

#endif // LLVM_AVX512BMM_H
