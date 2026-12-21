// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                The native (C) ABI of the non-WASM LLVM targets                               |
// ================================================================================================================

#pragma once

// NAOT-LLVM: the System V AMD64 ABI (x64 other than Windows).
inline bool isSysVAmd64(const llvm::Triple& triple)
{
    return (triple.getArch() == llvm::Triple::x86_64) && !triple.isOSWindows();
}

// SysV AMD64 must place a whole aggregate on the stack when either register
// class runs out. LLVM would otherwise split it between registers and memory.
class SysVArgumentRegisters
{
    bool m_active;
    int m_gp;
    int m_sse = 8;

public:
    SysVArgumentRegisters(const llvm::Triple& triple, bool native, int hiddenPointers = 0)
        : m_active(native && isSysVAmd64(triple))
        , m_gp(6 - hiddenPointers)
    {
    }

    Type* Classify(Type* type, bool byVal)
    {
        if (!m_active || byVal)
        {
            return type;
        }

        if (auto* aggregate = llvm::dyn_cast<llvm::StructType>(type))
        {
            int gp = 0;
            int sse = 0;
            for (Type* field : aggregate->elements())
            {
                if (field->isFloatingPointTy())
                {
                    sse++;
                }
                else
                {
                    gp++;
                }
            }

            if ((gp > m_gp) || (sse > m_sse))
            {
                return llvm::PointerType::getUnqual(type->getContext());
            }
            m_gp -= gp;
            m_sse -= sse;
        }
        else if (type->isIntegerTy(128))
        {
            // An i128 takes two general registers, or goes on the stack as a whole and leaves them to later arguments.
            if (m_gp >= 2)
            {
                m_gp -= 2;
            }
        }
        else
        {
            int& count = type->isFloatingPointTy() ? m_sse : m_gp;
            if (count != 0)
            {
                count--;
            }
        }
        return type;
    }
};

FunctionType* vectorCallFunctionType(Type* result, ArrayRef<Type*> args, bool x86);
AllocaInst* allocateNativeTemp(llvm::IRBuilderBase::InsertPoint prolog, Type* type);
