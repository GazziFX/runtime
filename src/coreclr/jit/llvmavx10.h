// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_AVX10_H
#define LLVM_AVX10_H

#include "llvmavx512.h"

namespace
{
#include "llvmavx10recipepack.inl"
}

static llvm::Value* lowerAvx10(llvm::IRBuilder<>& builder,
                               IntrinsicRecipeCache& cache,
                               llvm::StringRef op,
                               llvm::ArrayRef<llvm::Value*> args)
{
    static IntrinsicRecipePack pack(Avx10Blocks, std::size(Avx10Blocks));
    std::string_view ir, alias;
    if (!pack.find(op, ir, alias))
    {
        return nullptr;
    }
    // An operation that is the same as an AVX-512 one has no recipe of its own.
    return alias.empty() ? emitIntrinsicRecipe(builder, cache, ir, args)
                         : lowerAvx512(builder, cache, toStringRef(alias), args);
}

#endif // LLVM_AVX10_H
