// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_AVX512_H
#define LLVM_AVX512_H

#include "llvmrecipes.h"

namespace
{
#include "llvmavx512recipepack.inl"
}

static llvm::Value* lowerAvx512(llvm::IRBuilder<>& builder,
                                IntrinsicRecipeCache& cache,
                                llvm::StringRef op,
                                llvm::ArrayRef<llvm::Value*> args)
{
    static IntrinsicRecipePack pack(Avx512Blocks, std::size(Avx512Blocks));
    std::string_view ir, alias;
    return pack.find(op, ir, alias) ? emitIntrinsicRecipe(builder, cache, ir, args) : nullptr;
}

#endif // LLVM_AVX512_H
