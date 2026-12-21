// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

// LLVM headers trigger these MSVC warnings, as in llvm.h.
#pragma warning(push)
#pragma warning(disable : 4005)
#pragma warning(disable : 4146)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
#pragma warning(disable : 4459)
#pragma warning(disable : 4702)
#include "llvm/IR/Module.h"
#pragma warning(pop)

enum class ConsoleCpu
{
    None,
    PowerPC750,
    Allegrex,
    Arm9,
    Arm11,
    CortexA9
};

// Match the complete bare-metal triple. Desktop ARM and WebAssembly must not
// pick up console features merely because their pointer width matches.
inline ConsoleCpu GetConsoleCpu(const llvm::Triple& triple)
{
    const llvm::StringRef name = triple.str();
    if (name == "powerpc-unknown-unknown-eabi")
        return ConsoleCpu::PowerPC750;
    if (name == "mipsel-unknown-unknown-elf")
        return ConsoleCpu::Allegrex;
    if (name == "armv5te-unknown-none-eabi")
        return ConsoleCpu::Arm9;
    if (name == "armv6k-unknown-none-eabihf")
        return ConsoleCpu::Arm11;
    if (name == "thumbv7-unknown-none-eabihf")
        return ConsoleCpu::CortexA9;
    return ConsoleCpu::None;
}

// External Clang builds use the Linux hard-float triple for Horizon bitcode.
// Require the console size switch there to leave ordinary Linux builds alone.
inline bool IsHorizonTarget(const llvm::Triple& triple, bool consoleSize)
{
    return (GetConsoleCpu(triple) == ConsoleCpu::Arm11) ||
           (consoleSize && (triple.str() == "armv6k-unknown-linux-gnueabihf"));
}

std::string EmitConsoleObject(llvm::Module& module, llvm::raw_pwrite_stream& output, bool optimizeSize,
                              bool ndsThumb, bool disableCrBits, bool horizonThumb, bool mergeFunctions,
                              bool movableCode);
