// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_TARGET_FEATURES_H
#define LLVM_TARGET_FEATURES_H

#include "llvm/IR/Function.h"

inline void addTargetFeatures(llvm::Function* function, llvm::StringRef features)
{
    llvm::Attribute attr = function->getFnAttribute("target-features");
    if (!attr.isValid())
    {
        function->addFnAttr("target-features", features);
        return;
    }
    llvm::StringRef current = attr.getValueAsString();
    if (("," + current + ",").str().find(("," + features + ",").str()) == std::string::npos)
        function->addFnAttr("target-features", (current + "," + features).str());
}

#endif // LLVM_TARGET_FEATURES_H
