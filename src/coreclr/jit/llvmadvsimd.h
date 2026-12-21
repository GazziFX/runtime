// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_ADVSIMD_H
#define LLVM_ADVSIMD_H

#include "llvmrecipes.h"

namespace
{
#include "llvmadvsimdrecipepack.inl"
}

static llvm::Value* lowerAdvSimd(llvm::IRBuilder<>& builder,
                                 IntrinsicRecipeCache& cache,
                                 llvm::StringRef op,
                                 llvm::ArrayRef<llvm::Value*> args)
{
    static IntrinsicRecipePack pack(AdvSimdBlocks, std::size(AdvSimdBlocks));
    std::string_view ir, alias;
    return pack.find(op, ir, alias) ? emitIntrinsicRecipe(builder, cache, ir, args) : nullptr;
}

#endif // LLVM_ADVSIMD_H
