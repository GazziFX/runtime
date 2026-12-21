// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_SVE_H
#define LLVM_SVE_H

#include "llvmrecipes.h"

namespace
{
#include "llvmsverecipepack.inl"
}

static bool sveUsesFfr(llvm::StringRef op)
{
    return op.contains("Ffr") || op.contains("FirstFaulting") || op.contains("NonFaulting");
}

// The caller must guarantee that SVE vector length is 128 bits, as the
// managed Vector<T> slots, tuple strides and saved FFR are all 16 bytes.
static llvm::Value* lowerSve(llvm::IRBuilder<>& builder,
                             IntrinsicRecipeCache& cache,
                             llvm::StringRef op,
                             llvm::ArrayRef<llvm::Value*> args)
{
    static IntrinsicRecipePack pack(SveBlocks, std::size(SveBlocks));
    std::string_view ir, alias;
    return pack.find(op, ir, alias) ? emitIntrinsicRecipe(builder, cache, ir, args) : nullptr;
}

#endif // LLVM_SVE_H
