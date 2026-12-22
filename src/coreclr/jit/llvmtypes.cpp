// Licensed to the .NET FFoundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                     "Type system" for the LLVM backend                                       |
// ================================================================================================================

#include "llvm.h"

StructDesc* Llvm::getStructDesc(CORINFO_CLASS_HANDLE structHandle)
{
    StructDesc* structDesc;
    if (!m_context->StructDescMap.Lookup(structHandle, &structDesc))
    {
        TypeDescriptor type;
        GetTypeDescriptor(structHandle, &type);

        unsigned structSize = type.Size;
        unsigned sparseFieldsCount = type.ElementCount != 0 ? structSize / type.ElementCount : structSize;
        jitstd::vector<CORINFO_FIELD_HANDLE> sparseFields(
            sparseFieldsCount, NO_FIELD_HANDLE, _compiler->getAllocator(CMK_Codegen));
        jitstd::vector<unsigned> sparseFieldSizes(sparseFieldsCount, 0, _compiler->getAllocator(CMK_Codegen));

        // determine the largest field for unions, and get fields in order of offset
        for (unsigned i = 0; i < type.FieldCount; i++)
        {
            CORINFO_FIELD_HANDLE fieldHandle = type.Fields[i];
            unsigned             fldOffset   = m_info->compCompHnd->getFieldOffset(fieldHandle);

            assert(fldOffset < structSize);

            CORINFO_CLASS_HANDLE fieldClass;
            CorInfoType corInfoType = m_info->compCompHnd->getFieldType(fieldHandle, &fieldClass);

            unsigned fieldSize = getElementSize(fieldClass, corInfoType);

            // store the biggest field at the offset for unions
            if (sparseFields[fldOffset] == nullptr || fieldSize > sparseFieldSizes[fldOffset])
            {
                sparseFields[fldOffset] = fieldHandle;
                sparseFieldSizes[fldOffset] = fieldSize;
            }
        }

        // count the struct fields after replacing fields with equal offsets
        unsigned fieldCount = 0;
        unsigned i          = 0;
        while (i < sparseFieldsCount)
        {
            if (sparseFields[i] != nullptr)
            {
                fieldCount++;
                // clear out any fields that are covered by this field
                for (unsigned j = 1; j < sparseFieldSizes[i]; j++)
                {
                    sparseFields[i + j] = nullptr;
                }
                i += sparseFieldSizes[i];
            }
            else
            {
                i++;
            }
        }

        FieldDesc* fields = new FieldDesc[fieldCount];
        unsigned   fieldIx = 0;
        for (unsigned fldOffset = 0; fldOffset < sparseFieldsCount; fldOffset++)
        {
            if (sparseFields[fldOffset] == nullptr)
            {
                continue;
            }

            CORINFO_FIELD_HANDLE fieldHandle = sparseFields[fldOffset];
            CORINFO_CLASS_HANDLE fieldClassHandle = NO_CLASS_HANDLE;

            const CorInfoType corInfoType = m_info->compCompHnd->getFieldType(fieldHandle, &fieldClassHandle);
            fields[fieldIx] = FieldDesc(fldOffset, corInfoType, fieldClassHandle);
            fieldIx++;
        }

        if (type.ElementCount != 0)
        {
            structDesc = StructDesc::ForInlineArray(structSize, type.ElementCount, fields, type.HasSignificantPadding);
        }
        else
        {
            structDesc = StructDesc::ForStruct(structSize, fieldCount, fields, type.HasSignificantPadding);
        }
        m_context->StructDescMap.Set(structHandle, structDesc);
    }

    return structDesc;
}

Type* Llvm::getLlvmTypeForStruct(ClassLayout* classLayout)
{
    // Layouts of stack-allocated objects are not layouts of structs; in particular, a class
    // with a single field must not be treated like a trivial struct.
    if (classLayout->IsBlockLayout() || !classLayout->IsValueClass())
    {
        return llvm::ArrayType::get(Type::getInt8Ty(m_context->Context), classLayout->GetSize());
    }

    return getLlvmTypeForStruct(classLayout->GetClassHandle());
}

Type* Llvm::getLlvmTypeForStruct(CORINFO_CLASS_HANDLE structHandle)
{
    Type* llvmStructType;
    if (!m_context->LlvmStructTypesMap.Lookup(structHandle, &llvmStructType))
    {
        // Storage always uses the managed representation. Coerce at native call boundaries only.
        CorInfoType primitiveType = GetStructAbiType(structHandle, CORINFO_LLVM_MANAGED);
#ifdef FEATURE_HW_INTRINSICS
        // Preserve the packed managed layout, but give SROA one vector field instead of scalar halves.
        unsigned size = m_info->compCompHnd->getClassSize(structHandle);
        if (IsWideVector(structHandle, size))
        {
            Type* fields[] = {llvm::FixedVectorType::get(_builder.getInt64Ty(), size / 8)};
            llvmStructType = llvm::StructType::get(m_context->Context, fields, /* isPacked */ true);
        }
        else
#endif
        if (primitiveType != CORINFO_TYPE_UNDEF)
        {
            llvmStructType = getLlvmTypeForCorInfoType(primitiveType, NO_CLASS_HANDLE);
        }
        else
        {
            StructDesc* structDesc = getStructDesc(structHandle);
            size_t fieldCount = structDesc->getFieldCount();

            unsigned lastOffset = 0;
            unsigned totalSize = 0;
            ArrayStack<Type*> llvmFields(_compiler->getAllocator(CMK_Codegen));

            unsigned prevElementSize = 0;
            for (unsigned fieldIx = 0; fieldIx < fieldCount; fieldIx++)
            {
                FieldDesc fieldDesc = structDesc->getFieldDesc(fieldIx);

                // Pad to this field if necessary
                unsigned paddingSize = fieldDesc.getFieldOffset() - lastOffset - prevElementSize;
                if (paddingSize > 0)
                {
                    addPaddingFields(paddingSize, llvmFields);
                    totalSize += paddingSize;
                }

                CorInfoType fieldCorType = fieldDesc.getCorType();

                unsigned fieldSize = getElementSize(fieldDesc.getClassHandle(), fieldCorType);
                Type* fieldLlvmType = getLlvmTypeForCorInfoType(fieldCorType, fieldDesc.getClassHandle());
                llvmFields.Push(fieldLlvmType);

                totalSize += fieldSize;
                lastOffset = fieldDesc.getFieldOffset();
                prevElementSize = fieldSize;
            }

            // If explicit layout is greater than the sum of fields, add padding
            unsigned structSize = structDesc->getSize();
            if (totalSize < structSize)
            {
                addPaddingFields(structSize - totalSize, llvmFields);
            }

            llvmStructType = llvm::StructType::get(m_context->Context, AsRef(llvmFields), /* isPacked */ true);
        }

        m_context->LlvmStructTypesMap.Set(structHandle, llvmStructType);
    }

    return llvmStructType;
}

// The JIT represents a direct aggregate as one value. LLVM assigns the individual
// components to physical registers. Packed fields preserve a possible short last lane.
Type* Llvm::getLlvmAbiType(CorInfoType type, CORINFO_CLASS_HANDLE cls, bool vectorCall, bool isReturn)
{
    if (type != CORINFO_TYPE_VALUECLASS)
    {
        return getLlvmTypeForCorInfoType(type, cls);
    }

    CorInfoType fields[4] = {};
    // NAOT-LLVM: a result can be classified differently than an argument (Windows x64 returns Int128 in XMM0).
    CorInfoLlvmStructUse use = isReturn ? (vectorCall ? CORINFO_LLVM_VECTORCALL_RETURN : CORINFO_LLVM_NATIVE_RETURN)
                                        : (vectorCall ? CORINFO_LLVM_VECTORCALL_ARG : CORINFO_LLVM_NATIVE_ARG);
    CorInfoType aggregate = GetStructAbiType(cls, use, fields);
    assert(aggregate == CORINFO_TYPE_VALUECLASS);
    if (fields[0] == static_cast<CorInfoType>(CORINFO_LLVM_FIELD_I128))
    {
        // NAOT-LLVM: Int128 is passed like "__int128". The backend assigns it as the target's C ABI requires.
        return Type::getInt128Ty(m_context->Context);
    }
    if (fields[0] == CORINFO_TYPE_VALUECLASS)
    {
        // A homogeneous vector aggregate consists entirely of equal-width short
        // vectors. Keep each vector intact so the target allocates one SIMD register.
        unsigned count = 1;
        while ((count < 4) && (fields[count] == CORINFO_TYPE_VALUECLASS))
        {
            count++;
        }
        unsigned size = m_info->compCompHnd->getClassSize(cls) / count;
        assert((size == 8) || (size == 16));
        Type* element = llvm::FixedVectorType::get(_builder.getInt32Ty(), size / 4);
        if (count == 1)
        {
            return element;
        }
        Type* vectors[] = {element, element, element, element};
        return llvm::StructType::get(m_context->Context, ArrayRef<Type*>(vectors, count), /* isPacked */ true);
    }
    ArrayStack<Type*> types(_compiler->getAllocator(CMK_Codegen));
    for (CorInfoType field : fields)
    {
        if (field == CORINFO_TYPE_UNDEF)
        {
            break;
        }
        types.Push(getLlvmTypeForCorInfoType(field, NO_CLASS_HANDLE));
    }
    return llvm::StructType::get(m_context->Context, AsRef(types), /* isPacked */ true);
}

Type* Llvm::getLlvmTypeForVarType(var_types type)
{
    switch (type)
    {
        case TYP_VOID:
            return Type::getVoidTy(m_context->Context);
        case TYP_BYTE:
        case TYP_UBYTE:
            return Type::getInt8Ty(m_context->Context);
        case TYP_SHORT:
        case TYP_USHORT:
            return Type::getInt16Ty(m_context->Context);
        case TYP_INT:
        case TYP_UINT:
            return Type::getInt32Ty(m_context->Context);
        case TYP_LONG:
        case TYP_ULONG:
            return Type::getInt64Ty(m_context->Context);
        case TYP_FLOAT:
            return Type::getFloatTy(m_context->Context);
        case TYP_DOUBLE:
            return Type::getDoubleTy(m_context->Context);
        case TYP_REF:
        case TYP_BYREF:
            // LLVM's coreclr GC strategy tracks both object and interior pointers in AS1.
            // Raw addresses (including the shadow stack) retain address space zero.
            if (m_context->NativeGcMaps)
                return llvm::PointerType::get(m_context->Context, 1);
            return getPtrLlvmType();
#ifdef FEATURE_SIMD
        case TYP_SIMD8:
        case TYP_SIMD12:
        case TYP_SIMD16:
            // Note: the element type is not part of "var_types"; users bitcast this to "<N x T>" as needed.
            // Vector2 and Vector3 (TYP_SIMD8 and TYP_SIMD12) are operated on as TYP_SIMD16 (see llvmsimd.cpp).
            return llvm::FixedVectorType::get(Type::getInt8Ty(m_context->Context), genTypeSize(type));
#endif // FEATURE_SIMD
        default:
            unreached();
    }
}

Type* Llvm::getLlvmTypeForLclVar(LclVarDsc* varDsc)
{
    if (varDsc->TypeGet() == TYP_STRUCT)
    {
        return getLlvmTypeForStruct(varDsc->GetLayout());
    }
    if ((varDsc->lvCorInfoType != CORINFO_TYPE_UNDEF) && !varTypeIsSIMD(varDsc))
    {
        return getLlvmTypeForCorInfoType(varDsc->lvCorInfoType, NO_CLASS_HANDLE);
    }

    return getLlvmTypeForVarType(varDsc->TypeGet());
}

Type* Llvm::getLlvmTypeForCorInfoType(CorInfoType corInfoType, CORINFO_CLASS_HANDLE classHnd)
{
    switch (corInfoType)
    {
        case CORINFO_TYPE_PTR:
            return getPtrLlvmType();

        case CORINFO_TYPE_VALUECLASS:
            return getLlvmTypeForStruct(classHnd);

        default:
            return getLlvmTypeForVarType(JITtype2varType(corInfoType));
    }
}

unsigned Llvm::getElementSize(CORINFO_CLASS_HANDLE classHandle, CorInfoType corInfoType)
{
    if (classHandle != NO_CLASS_HANDLE)
    {
        return m_info->compCompHnd->getClassSize(classHandle);
    }

    return genTypeSize(JITtype2varType(corInfoType));
}

void Llvm::addPaddingFields(unsigned paddingSize, ArrayStack<Type*>& llvmFields)
{
    unsigned numInts = paddingSize / 4;
    unsigned numBytes = paddingSize - numInts * 4;
    for (unsigned i = 0; i < numInts; i++)
    {
        llvmFields.Push(Type::getInt32Ty(m_context->Context));
    }
    for (unsigned i = 0; i < numBytes; i++)
    {
        llvmFields.Push(Type::getInt8Ty(m_context->Context));
    }
}

Type* Llvm::getPtrLlvmType()
{
    return llvm::PointerType::getUnqual(m_context->Context);
}

Type* Llvm::getIntPtrLlvmType()
{
#ifdef TARGET_64BIT
    return Type::getInt64Ty(m_context->Context);
#else
    return Type::getInt32Ty(m_context->Context);
#endif
}
