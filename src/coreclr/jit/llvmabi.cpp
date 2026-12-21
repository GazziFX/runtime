// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                The native (C) ABI of the non-WASM LLVM targets                               |
// ================================================================================================================

#include "llvm.h"
#include "llvmabi.h"

using InsertPoint = llvm::IRBuilderBase::InsertPoint;

// Vectorcall first assigns scalar floating-point and vector arguments, then
// distributes the remaining XMM registers to homogeneous aggregates as a unit.
FunctionType* vectorCallFunctionType(Type* result, ArrayRef<Type*> args, bool x86)
{
    unsigned available = 6;
    for (unsigned i = 0; (i < args.size()) && (x86 || (i < 6)) && (available != 0); i++)
    {
        if (args[i]->isFloatingPointTy() || args[i]->isVectorTy())
        {
            available--;
        }
    }

    llvm::SmallVector<Type*, 16> parameters(args);
    for (Type*& arg : parameters)
    {
        if (auto* aggregate = llvm::dyn_cast<llvm::StructType>(arg))
        {
            if (aggregate->getNumElements() <= available)
            {
                available -= aggregate->getNumElements();
            }
            else
            {
                arg = llvm::PointerType::getUnqual(arg->getContext());
            }
        }
    }
    return FunctionType::get(result, parameters, /* isVarArg */ false);
}

// ABI attributes belong on both the call (including calli) and the function. For a
// reverse P/Invoke definition use the method's own argument descriptors.
template <typename T>
void Llvm::annotateNativeSignature(T* value, GenTreeCall* call, CORINFO_SIG_INFO* declaration,
                                   CorInfoCallConvExtension convention)
{
    const llvm::Triple& triple = m_context->Module.getTargetTriple();
    if (triple.isWasm())
    {
        return;
    }

    unsigned fastcallRegisters = 0;
    if (declaration == nullptr)
    {
        convention = call != nullptr ? call->GetUnmanagedCallConv() : m_info->compCallConv;
    }
    bool vectorCall = isVectorCall(convention);
    bool x86 = triple.getArch() == llvm::Triple::x86;
    if (vectorCall)
    {
        value->setCallingConv(llvm::CallingConv::X86_VectorCall);
        fastcallRegisters = x86 ? 2 : 0;
    }
    else if (x86)
    {
        switch (convention)
        {
            case CorInfoCallConvExtension::Stdcall:
            case CorInfoCallConvExtension::StdcallMemberFunction:
                value->setCallingConv(llvm::CallingConv::X86_StdCall);
                break;
            case CorInfoCallConvExtension::Fastcall:
            case CorInfoCallConvExtension::FastcallMemberFunction:
                value->setCallingConv(llvm::CallingConv::X86_FastCall);
                fastcallRegisters = 2;
                break;
            case CorInfoCallConvExtension::Thiscall:
                value->setCallingConv(llvm::CallingConv::X86_ThisCall);
                break;
            default:
                break;
        }
    }

    const bool arm32 = triple.isARM() || triple.isThumb();
    const bool ppc32 = triple.getArch() == llvm::Triple::ppc;
    const bool o32 = triple.getArch() == llvm::Triple::mipsel;
    if (arm32 && triple.isOSWindows())
    {
        value->setCallingConv(llvm::CallingConv::ARM_AAPCS_VFP);
    }

    const bool extend = (triple.getArch() == llvm::Triple::x86) ||
                        isSysVAmd64(triple) ||
                        arm32 || ppc32 || o32 || (triple.isAArch64() && triple.isOSDarwin());
    auto extension = [extend](CorInfoType type) {
        if (extend)
        {
            switch (type)
            {
                case CORINFO_TYPE_BYTE:
                case CORINFO_TYPE_SHORT:
                    return llvm::Attribute::SExt;
                case CORINFO_TYPE_BOOL:
                case CORINFO_TYPE_CHAR:
                case CORINFO_TYPE_UBYTE:
                case CORINFO_TYPE_USHORT:
                    return llvm::Attribute::ZExt;
                default:
                    break;
            }
        }
        return llvm::Attribute::None;
    };

    auto addParam = [&](unsigned index, CorInfoType type, CORINFO_CLASS_HANDLE retBuf, CORINFO_CLASS_HANDLE byRefStruct) {
        bool optional = index >= value->getFunctionType()->getNumParams();
        Type* llvmType;
        if (optional)
        {
            // Variadic arguments can still require byval, but exist at the call site only.
            if constexpr (std::is_base_of_v<llvm::CallBase, T>)
                llvmType = value->getArgOperand(index)->getType();
            else
                return;
        }
        else
        {
            llvmType = value->getFunctionType()->getParamType(index);
        }
        if (retBuf != NO_CLASS_HANDLE)
        {
            Type* buffer = llvm::ArrayType::get(_builder.getInt8Ty(), m_info->compCompHnd->getClassSize(retBuf));
            value->addParamAttr(index, llvm::Attribute::getWithStructRetType(m_context->Context, buffer));
        }
        else if (vectorCall && (llvmType->isStructTy() || (x86 && (llvmType->isFloatingPointTy() || llvmType->isVectorTy()))))
        {
            value->addParamAttr(index, llvm::Attribute::InReg);
        }
        else if (llvmType->isPointerTy() && (byRefStruct != NO_CLASS_HANDLE) &&
                 (!vectorCall || (GetStructAbiType(byRefStruct, CORINFO_LLVM_VECTORCALL_ARG) == CORINFO_TYPE_UNDEF)) &&
                 (arm32 || ppc32 || o32 || (triple.getArch() == llvm::Triple::x86) ||
                  isSysVAmd64(triple)))
        {
            unsigned size = m_info->compCompHnd->getClassSize(byRefStruct);
            unsigned required = m_info->compCompHnd->getClassAlignmentRequirement(byRefStruct);
            unsigned align = ppc32 ? required : ((arm32 || o32) && required >= 8 ? 8 : TARGET_POINTER_SIZE);
            Type* buffer = llvm::ArrayType::get(_builder.getInt8Ty(), size);
            value->addParamAttr(index, llvm::Attribute::getWithByValType(m_context->Context, buffer));
            value->addParamAttr(index, llvm::Attribute::getWithAlignment(m_context->Context, llvm::Align(align)));
        }
        else
        {
            llvm::Attribute::AttrKind attr = optional ? llvm::Attribute::None : extension(type);
            if (attr != llvm::Attribute::None)
            {
                value->addParamAttr(index, attr);
            }
            if ((fastcallRegisters != 0) && (llvmType->isPointerTy() || llvmType->isIntegerTy(32) ||
                                             llvmType->isIntegerTy(16) || llvmType->isIntegerTy(8)))
            {
                value->addParamAttr(index, llvm::Attribute::InReg);
                fastcallRegisters--;
            }
        }
    };

    CorInfoType result;
    if (call != nullptr)
    {
        result = call->gtRetClsHnd == NO_CLASS_HANDLE ? call->gtCorInfoType : CORINFO_TYPE_VALUECLASS;
        unsigned index = 0;
        for (CallArg& arg : call->gtArgs.Args())
        {
            addParam(index++, arg.GetSignatureCorInfoType(),
                     arg.GetWellKnownArg() == WellKnownArg::RetBuffer ? call->gtRetClsHnd : NO_CLASS_HANDLE,
                     arg.GetSignatureType() == TYP_STRUCT ? arg.GetSignatureClassHandle() : NO_CLASS_HANDLE);
        }
    }
    else if (declaration != nullptr)
    {
        // Taking a callback address can introduce the declaration in a different
        // LLVM module. Its COFF decoration also depends on the ABI attributes.
        result = declaration->retType;
        unsigned index = 0;
        bool returnByRef;
        getLlvmReturnType(result, declaration->retTypeClass, &returnByRef, convention);
        if (returnByRef)
        {
            addParam(index++, CORINFO_TYPE_PTR, declaration->retTypeClass, NO_CLASS_HANDLE);
        }
        CORINFO_ARG_LIST_HANDLE args = declaration->args;
        for (unsigned i = 0; i < declaration->numArgs; i++, args = m_info->compCompHnd->getArgNext(args))
        {
            CORINFO_CLASS_HANDLE cls;
            CorInfoType type = strip(m_info->compCompHnd->getArgType(declaration, args, &cls));
            addParam(index++, type, NO_CLASS_HANDLE, type == CORINFO_TYPE_VALUECLASS ? cls : NO_CLASS_HANDLE);
        }
    }
    else
    {
        CORINFO_SIG_INFO& sig = m_info->compMethodInfo->args;
        result = sig.retType;
        for (unsigned i = 0; i < m_info->compArgsCount; i++)
        {
            LclVarDsc* varDsc = _compiler->lvaGetDesc(i);
            addParam(varDsc->lvLlvmArgNum, varDsc->lvCorInfoType,
                     i == m_info->compRetBuffArg ? sig.retTypeClass : NO_CLASS_HANDLE,
                     _compiler->lvaIsImplicitByRefLocal(i) || varDsc->TypeIs(TYP_STRUCT)
                         ? varDsc->GetLayout()->GetClassHandle() : NO_CLASS_HANDLE);
        }
    }

    llvm::Attribute::AttrKind attr = extension(result);
    if (attr != llvm::Attribute::None)
    {
        value->addRetAttr(attr);
    }
}

// The prolog has no source location. Use a separate builder so inserting the alloca
// there doesn't drop the debug location of the call currently being emitted.
AllocaInst* allocateNativeTemp(InsertPoint prolog, Type* type)
{
    llvm::IRBuilder<> builder(type->getContext());
    builder.restoreIP(prolog);
    builder.SetCurrentDebugLocation(nullptr);
    return builder.CreateAlloca(type);
}

// The C ABI can pass a struct as a scalar with the same bits but a different LLVM type.
// Use a fixed temporary in the prolog (including for calls in loops). SROA usually eliminates it.
Value* Llvm::reinterpretStructValue(Value* value, Type* targetType)
{
    Type* sourceType = value->getType();
    if (sourceType == targetType)
    {
        return value;
    }

    const llvm::DataLayout& layout = m_context->Module.getDataLayout();
    auto sourceSize = layout.getTypeStoreSize(sourceType);
    auto targetSize = layout.getTypeStoreSize(targetType);
    if ((sourceSize == targetSize) && !sourceType->isAggregateType() && !targetType->isAggregateType())
    {
        return _builder.CreateBitOrPointerCast(value, targetType);
    }

    // Pad out a short final register without reading past the managed struct. In the
    // opposite direction load just the bytes that belong to the managed value.
    Type* slotType = sourceSize < targetSize ? targetType : sourceType;
    AllocaInst* slot = allocateNativeTemp(getOrCreateEarlyPrologForFunction(getCurrentLlvmFunctionIndex()), slotType);
    if (sourceSize < targetSize)
    {
        _builder.CreateStore(llvm::Constant::getNullValue(targetType), slot);
    }
    // PowerPC EABI returns small structs in the low bits of r3 or r3:r4.
    // On big endian the managed bytes follow the register padding.
    if ((sourceSize != targetSize) && (m_context->Module.getTargetTriple().getArch() == llvm::Triple::ppc))
    {
        uint64_t padding = sourceSize < targetSize ? targetSize - sourceSize : sourceSize - targetSize;
        Value* bytes = _builder.CreateConstGEP1_64(_builder.getInt8Ty(), slot, padding);
        _builder.CreateAlignedStore(value, sourceSize < targetSize ? bytes : slot, llvm::Align(1));
        return _builder.CreateAlignedLoad(targetType, sourceSize < targetSize ? slot : bytes, llvm::Align(1));
    }
    _builder.CreateAlignedStore(value, slot, slot->getAlign());
    return _builder.CreateAlignedLoad(targetType, slot, slot->getAlign());
}

// Native callees may write to their by-value arguments. Even if morph omitted a last-use
// copy, a Windows x64 indirect argument must point to a 16-byte aligned, private copy.
Value* Llvm::copyNativeStructArg(Value* address, CORINFO_CLASS_HANDLE structHnd)
{
    const llvm::Triple& triple = m_context->Module.getTargetTriple();
    if (!((triple.isOSWindows() && (triple.getArch() == llvm::Triple::x86_64)) || triple.isAArch64()))
    {
        return address;
    }

    unsigned size = m_info->compCompHnd->getClassSize(structHnd);
    Type* type = llvm::ArrayType::get(_builder.getInt8Ty(), size);
    AllocaInst* copy = allocateNativeTemp(getOrCreateEarlyPrologForFunction(getCurrentLlvmFunctionIndex()), type);
    copy->setAlignment(llvm::Align(16));
    _builder.CreateMemCpy(copy, copy->getAlign(), address, llvm::Align(1), size);
    return copy;
}

template void Llvm::annotateNativeSignature<Function>(Function*, GenTreeCall*, CORINFO_SIG_INFO*, CorInfoCallConvExtension);
template void Llvm::annotateNativeSignature<llvm::CallBase>(llvm::CallBase*, GenTreeCall*, CORINFO_SIG_INFO*,
                                                             CorInfoCallConvExtension);
