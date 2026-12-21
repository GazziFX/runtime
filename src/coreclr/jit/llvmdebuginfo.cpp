// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                            DWARF debug info generation for the LLVM backend                                  |
// ================================================================================================================

#include "llvm.h"

// TODO-LLVM-Upstream: figure out how to fix these warnings in LLVM headers.
#pragma warning(push)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
#include "llvm/IR/DIBuilder.h"
#pragma warning(pop)
#include "llvmjitassert.h"

// LLVM 23 renamed DITypeRefArray to DITypeArray.
#if LLVM_VERSION_MAJOR >= 23
namespace llvm
{
using DITypeRefArray = DITypeArray;
}
#endif

using namespace llvm::dwarf;

using llvm::DIBuilder;
using llvm::Metadata;
using llvm::DINode;
using llvm::DINodeArray;
using llvm::DICompileUnit;
using llvm::DIFile;
using llvm::DIType;
using llvm::DICompositeType;
using llvm::DIDerivedType;
using llvm::DISubroutineType;
using llvm::DISubprogram;
using llvm::DIScope;
using llvm::DILocation;
using llvm::DIExpression;

// Stubs and blobs have no managed source locations. Describe them using their actual linker names
// and sizes. An artificial scope and line zero keep the debugger out of generated instructions.
void SingleThreadedCompilationContext::EmitObjectDebugInfo(llvm::Module& module, StringRef fileName)
{
    DIBuilder builder(module);
    DIFile* file = builder.createFile(fileName, "");
    DICompileUnit* unit = builder.createCompileUnit(DW_LANG_C_plus_plus, file, "ILC", false, "", 0);
    DISubroutineType* signature = builder.createSubroutineType(builder.getOrCreateTypeArray({}));
    for (llvm::Function& function : module)
    {
        if (function.isDeclaration())
        {
            continue;
        }
        StringRef name = function.getName();
        DISubprogram* scope = builder.createFunction(file, name, name, file, 0, signature, 0,
            DINode::FlagArtificial, DISubprogram::SPFlagDefinition);
        function.setSubprogram(scope);
        DILocation* location = DILocation::get(module.getContext(), 0, 0, scope);
        for (llvm::BasicBlock& block : function)
        {
            for (llvm::Instruction& instruction : block)
            {
                instruction.setDebugLoc(location);
            }
        }
    }

    DIType* byteType = builder.createBasicType("unsigned char", 8, DW_ATE_unsigned_char);
    for (llvm::GlobalVariable& global : module.globals())
    {
        if (global.isDeclaration() || global.getName().starts_with("llvm."))
        {
            continue;
        }
        uint64_t size = module.getDataLayout().getTypeAllocSize(global.getValueType()).getFixedValue();
        auto bounds = builder.getOrCreateArray({builder.getOrCreateSubrange(0, static_cast<int64_t>(size))});
        DIType* type = builder.createArrayType(size * 8, 8, byteType, bounds);
        StringRef name = global.getName();
        global.addDebugInfo(builder.createGlobalVariableExpression(unit, name, name, file, 0, type,
            global.hasLocalLinkage(), true));
    }
    builder.finalize();
}

struct CORINFO_LLVM_STRING
{
    const char* Data;
    size_t Length;
};

struct CORINFO_LLVM_INSTANCE_FIELD_DEBUG_INFO
{
    const char* Name;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE Type;
    unsigned Offset;
};

struct CORINFO_LLVM_STATIC_FIELD_DEBUG_INFO
{
    const char* Name;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE Type;
    const char* BaseSymbolName;
    unsigned StaticOffset;
    int IsStaticDataInObject;
};

struct CORINFO_LLVM_COMPOSITE_TYPE_DEBUG_INFO
{
    const char* Name;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE BaseClass;
    unsigned Size;

    unsigned InstanceFieldCount;
    CORINFO_LLVM_INSTANCE_FIELD_DEBUG_INFO* InstanceFields;

    unsigned StaticFieldCount;
    CORINFO_LLVM_STATIC_FIELD_DEBUG_INFO* StaticFields;
};

struct CORINFO_LLVM_ENUM_ELEMENT_DEBUG_INFO
{
    const char* Name;
    unsigned long long Value;
};

struct CORINFO_LLVM_ENUM_TYPE_DEBUG_INFO
{
    const char* Name;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE ElementType;
    unsigned long long ElementCount;
    CORINFO_LLVM_ENUM_ELEMENT_DEBUG_INFO* Elements;
};

struct CORINFO_LLVM_ARRAY_TYPE_DEBUG_INFO
{
    const char* Name;
    unsigned Rank;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE ElementType;
    int IsMultiDimensional;
};

struct CORINFO_LLVM_POINTER_TYPE_DEBUG_INFO
{
    CORINFO_LLVM_DEBUG_TYPE_HANDLE ElementType;
    int IsReference;
};

struct CORINFO_LLVM_FORWARD_TYPE_DEBUG_INFO
{
    const char* Name;
    CorInfoLlvmDebugTypeForwardKind Kind;
};

struct CORINFO_LLVM_FUNCTION_TYPE_DEBUG_INFO
{
    CORINFO_LLVM_DEBUG_TYPE_HANDLE TypeOfThisPointer;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE ReturnType;
    unsigned NumberOfArguments;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE* ArgumentTypes;
};

struct CORINFO_LLVM_TYPE_DEBUG_INFO
{
    CorInfoLlvmDebugTypeKind Kind;

    union
    {
        CorInfoType PrimitiveType;
        CORINFO_LLVM_COMPOSITE_TYPE_DEBUG_INFO CompositeInfo;
        CORINFO_LLVM_ENUM_TYPE_DEBUG_INFO EnumInfo;
        CORINFO_LLVM_ARRAY_TYPE_DEBUG_INFO ArrayInfo;
        CORINFO_LLVM_POINTER_TYPE_DEBUG_INFO PointerInfo;
        CORINFO_LLVM_FORWARD_TYPE_DEBUG_INFO ForwardInfo;
        CORINFO_LLVM_FUNCTION_TYPE_DEBUG_INFO FunctionInfo;
    };
};

struct CORINFO_LLVM_VARIABLE_DEBUG_INFO
{
    const char* Name;
    unsigned VarNumber;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE Type;
};

struct CORINFO_LLVM_DOCUMENT_DEBUG_INFO
{
    const char* Directory;
    const char* FileName;
};

struct CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO
{
    unsigned ILOffset;
    unsigned LineNumber;
    unsigned DocumentIndex; // Index into "CORINFO_LLVM_METHOD_DEBUG_INFO::Documents".
};

struct CORINFO_LLVM_METHOD_DECL_DEBUG_INFO
{
    const char* Name;
    CORINFO_LLVM_STRING LinkageName;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE Type;
    CORINFO_LLVM_DEBUG_TYPE_HANDLE OwnerType;
};

struct CORINFO_LLVM_METHOD_DEBUG_INFO
{
    CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE Decl;
    unsigned DocumentCount; // Zero if there is no line info. The first document is the "primary" one.
    CORINFO_LLVM_DOCUMENT_DEBUG_INFO* Documents;
    unsigned LineNumberCount;
    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* SortedLineNumbers;
    unsigned VariableCount;
    CORINFO_LLVM_VARIABLE_DEBUG_INFO* Variables;
};

static StringRef AsRef(CORINFO_LLVM_STRING string)
{
    return StringRef(string.Data, string.Length);
}

struct InlineeDebugInfo
{
    DISubprogram* Subprogram;
    DIFile** Files; // Indexed by "CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO::DocumentIndex".
    unsigned LineNumberCount;
    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* LineNumbers;
    unsigned VariableCount;
    CORINFO_LLVM_VARIABLE_DEBUG_INFO* Variables;
};

class TypeDebugInfoModule
{
    SingleThreadedCompilationContext* m_context;
    DIBuilder m_diBuilder;
    jitstd::vector<DIType*, MallocAllocator> m_diTypes;
    jitstd::vector<DISubprogram*, MallocAllocator> m_methodDecls;
    jitstd::vector<DISubprogram*, MallocAllocator> m_inlineeDefinitions; // Indexed by the declaration handle.
    llvm::SmallVector<llvm::Constant*> m_staticBaseSymbols;
    DICompileUnit* m_diCompileUnit = nullptr;

public:
    TypeDebugInfoModule(SingleThreadedCompilationContext* context)
        : m_context(context)
        , m_diBuilder(context->Module, /* AllowUnresolved */ true)
        , m_diTypes({})
        , m_methodDecls({})
        , m_inlineeDefinitions({})
    {
        m_diTypes.push_back(nullptr);
        m_methodDecls.push_back(nullptr);
        InitializeCompileUnit();
    }

    DIBuilder* GetDIBuilder()
    {
        return &m_diBuilder;
    }

    void Finish()
    {
        EmitDebugInfoRootFunction();
        EmitStaticBaseSymbolsRoot();
        m_diBuilder.finalize();
    }

    CORINFO_LLVM_DEBUG_TYPE_HANDLE EmitType(CORINFO_LLVM_TYPE_DEBUG_INFO* pInfo)
    {
        DIType* debugType;
        switch (pInfo->Kind)
        {
            case CORINFO_LLVM_DEBUG_TYPE_PRIMITIVE:
                debugType = EmitPrimitiveType(pInfo->PrimitiveType);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_COMPOSITE:
                debugType = EmitCompositeType(&pInfo->CompositeInfo);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_ENUM:
                debugType = EmitEnumType(&pInfo->EnumInfo);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_ARRAY:
                debugType = EmitArrayType(&pInfo->ArrayInfo);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_POINTER:
                debugType = EmitPointerType(&pInfo->PointerInfo);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_FORWARD:
                debugType = EmitForwardType(&pInfo->ForwardInfo);
                break;
            case CORINFO_LLVM_DEBUG_TYPE_FUNCTION:
                debugType = EmitFunctionType(&pInfo->FunctionInfo);
                break;
            default:
                unreached();
        }

        unsigned index = static_cast<unsigned>(m_diTypes.size());
        m_diTypes.push_back(debugType);
        return index;
    }

    CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE EmitMethodDecl(CORINFO_LLVM_METHOD_DECL_DEBUG_INFO* pInfo)
    {
        DICompositeType* debugOwnerType = llvm::cast<DICompositeType>(GetEmittedType(pInfo->OwnerType));
        DISubroutineType* debugFuncType = llvm::cast<DISubroutineType>(GetEmittedType(pInfo->Type));
        llvm::DITypeRefArray debugFuncParamTypes = debugFuncType->getTypeArray();

        DINode::DIFlags diFlags = DINode::FlagPrototyped;
        if (debugFuncParamTypes.size() < 2 || !debugFuncParamTypes[1]->isObjectPointer())
        {
            diFlags |= DINode::FlagStaticMember;
        }
        DISubprogram* debugDecl = m_diBuilder.createMethod(debugOwnerType, pInfo->Name, AsRef(pInfo->LinkageName),
            nullptr, 0, debugFuncType, 0, 0, nullptr, diFlags);

        if (!debugOwnerType->isForwardDecl())
        {
            // We've previously made the elements distinct, hence we can add to them.
            debugOwnerType->getElements()->push_back(debugDecl);
        }

        unsigned index = static_cast<unsigned>(m_methodDecls.size());
        m_methodDecls.push_back(debugDecl);
        return index;
    }

    DIType* GetEmittedType(CORINFO_LLVM_DEBUG_TYPE_HANDLE handle)
    {
        unsigned index = handle;
        assert(index < m_diTypes.size());
        return m_diTypes[index];
    }

    DISubprogram* GetEmittedMethodDecl(CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE handle)
    {
        unsigned index = handle;
        assert((index != 0) && (index < m_methodDecls.size()));
        return m_methodDecls[index];
    }

    // Get the (abstract) definition used as the scope of code inlined from the method declared by "handle". Shared
    // by all of the inlined instances of this method in the module, like the definition of an inline C++ function.
    DISubprogram* GetOrCreateInlineeDefinition(
        CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE handle, DIFile* debugFile, unsigned lineNo)
    {
        unsigned index = handle;
        if (index >= m_inlineeDefinitions.size())
        {
            m_inlineeDefinitions.resize(m_methodDecls.size(), nullptr);
        }

        DISubprogram* debugFunc = m_inlineeDefinitions[index];
        if (debugFunc == nullptr)
        {
            DISubprogram* debugDecl = GetEmittedMethodDecl(handle);
            debugFunc = m_diBuilder.createFunction(nullptr, debugDecl->getName(), debugDecl->getLinkageName(),
                debugFile, lineNo, debugDecl->getType(), lineNo, debugDecl->getFlags(),
                DISubprogram::SPFlagDefinition, nullptr, debugDecl);
            m_diBuilder.finalizeSubprogram(debugFunc);
            m_inlineeDefinitions[index] = debugFunc;
        }

        return debugFunc;
    }

private:
    DICompileUnit* InitializeCompileUnit()
    {
        StringRef path = m_context->Module.getName();
        StringRef name;
        size_t dirEnd = path.find_last_of("\\/");
        if (dirEnd != StringRef::npos)
        {
            name = path.substr(dirEnd + 1);
        }
        else
        {
            name = path;
        }

        DIFile* debugFile = m_diBuilder.createFile(name, "");
        return m_diCompileUnit = m_diBuilder.createCompileUnit(DW_LANG_C_plus_plus, debugFile, "ILC", false, "", 1, "",
            DICompileUnit::FullDebug, 0, false);
    }

    DIType* EmitPrimitiveType(CorInfoType type)
    {
        switch (type)
        {
            case CORINFO_TYPE_VOID:
                return nullptr;
            case CORINFO_TYPE_BOOL:
                return m_diBuilder.createBasicType("bool", 8, DW_ATE_boolean);
            case CORINFO_TYPE_CHAR:
                return m_diBuilder.createBasicType("char16_t", 16, DW_ATE_UTF);
            case CORINFO_TYPE_BYTE:
                return m_diBuilder.createBasicType("signed char", 8, DW_ATE_signed);
            case CORINFO_TYPE_UBYTE:
                return m_diBuilder.createBasicType("unsigned char", 8, DW_ATE_unsigned);
            case CORINFO_TYPE_SHORT:
                return m_diBuilder.createBasicType("short", 16, DW_ATE_signed);
            case CORINFO_TYPE_USHORT:
                return m_diBuilder.createBasicType("unsigned short", 16, DW_ATE_unsigned);
            case CORINFO_TYPE_INT:
                return m_diBuilder.createBasicType("int", 32, DW_ATE_signed);
            case CORINFO_TYPE_UINT:
                return m_diBuilder.createBasicType("unsigned int", 32, DW_ATE_unsigned);
            case CORINFO_TYPE_LONG:
                return m_diBuilder.createBasicType("long long", 64, DW_ATE_signed);
            case CORINFO_TYPE_ULONG:
                return m_diBuilder.createBasicType("unsigned long long", 64, DW_ATE_unsigned);
            case CORINFO_TYPE_NATIVEINT:
                return m_diBuilder.createBasicType("long", TARGET_POINTER_BITS, DW_ATE_signed);
            case CORINFO_TYPE_NATIVEUINT:
                return m_diBuilder.createBasicType("unsigned long", TARGET_POINTER_BITS, DW_ATE_unsigned);
            case CORINFO_TYPE_FLOAT:
                return m_diBuilder.createBasicType("float", 32, DW_ATE_float);
            case CORINFO_TYPE_DOUBLE:
                return m_diBuilder.createBasicType("double", 64, DW_ATE_float);
            default:
                unreached();
        }
    }

    DIType* EmitCompositeType(CORINFO_LLVM_COMPOSITE_TYPE_DEBUG_INFO* pInfo)
    {
        // Forward-declare our structure to handle inheritance.
        llvm::TempDIType declType = llvm::TempDIType(
            m_diBuilder.createReplaceableCompositeType(DW_TAG_structure_type, "", nullptr, nullptr, 0));
        llvm::SmallVector<Metadata*, 32> debugElements;
        if (pInfo->BaseClass != NO_DEBUG_TYPE)
        {
            DIType* baseDebugType = GetEmittedType(pInfo->BaseClass);
            DIDerivedType* inheritance =
                m_diBuilder.createInheritance(declType.get(), baseDebugType, 0, 0, DINode::FlagZero);
            debugElements.push_back(inheritance);
        }

        for (size_t i = 0; i < pInfo->InstanceFieldCount; i++)
        {
            CORINFO_LLVM_INSTANCE_FIELD_DEBUG_INFO* pFieldInfo = &pInfo->InstanceFields[i];
            DIType* fieldDebugType = GetEmittedType(pFieldInfo->Type);
            DIDerivedType* debugField = CreateMember(pFieldInfo->Name, fieldDebugType, pFieldInfo->Offset);
            debugElements.push_back(debugField);
        }

        // Static fields are described like C++ static data members: a declaration in the class and a definition
        // (with the location) at the CU level.
        llvm::SmallVector<DIDerivedType*, 8> staticFieldDecls;
        for (size_t i = 0; i < pInfo->StaticFieldCount; i++)
        {
            CORINFO_LLVM_STATIC_FIELD_DEBUG_INFO* pFieldInfo = &pInfo->StaticFields[i];
            DIType* fieldDebugType = GetEmittedType(pFieldInfo->Type);
            DIDerivedType* debugFieldDecl =
                m_diBuilder.createStaticMemberType(declType.get(), pFieldInfo->Name, nullptr, 0, fieldDebugType,
                                                   DINode::FlagStaticMember, nullptr, DW_TAG_member);
            debugElements.push_back(debugFieldDecl);
            staticFieldDecls.push_back(debugFieldDecl);
        }

        DIType* debugType = EmitClassTypeWithMembers(pInfo->Name, pInfo->Size, debugElements);
        m_diBuilder.replaceTemporary(std::move(declType), debugType);

        for (size_t i = 0; i < pInfo->StaticFieldCount; i++)
        {
            EmitStaticFieldDefinition(&pInfo->StaticFields[i], staticFieldDecls[i]);
        }

        return debugType;
    }

    void EmitStaticFieldDefinition(CORINFO_LLVM_STATIC_FIELD_DEBUG_INFO* pFieldInfo, DIDerivedType* debugFieldDecl)
    {
        // The EE does not give us a base for fields whose address we cannot describe statically (thread statics).
        if (pFieldInfo->BaseSymbolName == nullptr)
        {
            return;
        }

        // The base symbol is defined by the data object file; reference it with an external declaration.
        llvm::GlobalVariable* baseSymbol = m_context->Module.getNamedGlobal(pFieldInfo->BaseSymbolName);
        if (baseSymbol == nullptr)
        {
            Type* int8LlvmType = Type::getInt8Ty(m_context->Context);
            baseSymbol = new llvm::GlobalVariable(m_context->Module, int8LlvmType, /* isConstant */ false,
                                                  llvm::GlobalValue::ExternalLinkage, nullptr,
                                                  pFieldInfo->BaseSymbolName);
            m_staticBaseSymbols.push_back(baseSymbol);
        }

        // GC statics live in a (pinned) object, the base symbol holds the reference to it. Field offsets include
        // the object header. See also "StartupCodeHelpers.InitializeStatics" and the "GetGCStaticBase" helpers.
        llvm::SmallVector<uint64_t, 4> diExpression;
        if (pFieldInfo->IsStaticDataInObject != 0)
        {
            diExpression.push_back(DW_OP_deref);
        }
        if (pFieldInfo->StaticOffset != 0)
        {
            diExpression.push_back(DW_OP_plus_uconst);
            diExpression.push_back(pFieldInfo->StaticOffset);
        }

        llvm::DIGlobalVariableExpression* debugGlobal = m_diBuilder.createGlobalVariableExpression(
            m_diCompileUnit, debugFieldDecl->getName(), "", nullptr, 0, debugFieldDecl->getBaseType(),
            /* IsLocalToUnit */ false, /* isDefined */ true, m_diBuilder.createExpression(diExpression),
            debugFieldDecl);
        baseSymbol->addDebugInfo(debugGlobal);
    }

    DIType* EmitEnumType(CORINFO_LLVM_ENUM_TYPE_DEBUG_INFO* pInfo)
    {
        llvm::SmallVector<Metadata*, 32> elements(static_cast<size_t>(pInfo->ElementCount));
        for (size_t i = 0; i < pInfo->ElementCount; i++)
        {
            CORINFO_LLVM_ENUM_ELEMENT_DEBUG_INFO* pElementInfo = &pInfo->Elements[i];
            llvm::DIEnumerator* element = m_diBuilder.createEnumerator(pElementInfo->Name, pElementInfo->Value);
            elements[i] = element;
        }

        DINodeArray elementsArray = m_diBuilder.getOrCreateArray(elements);
        DIType* underlyingDebugType = GetEmittedType(pInfo->ElementType);
        DIType* enumDebugType =
            m_diBuilder.createEnumerationType(nullptr, pInfo->Name, nullptr, 0,
                underlyingDebugType->getSizeInBits(), underlyingDebugType->getAlignInBits(),
                elementsArray, underlyingDebugType);
        return enumDebugType;
    }

    DIType* EmitArrayType(CORINFO_LLVM_ARRAY_TYPE_DEBUG_INFO* pInfo)
    {
        // Array layout: [void* m_pEEType, int32 Length, [int32 padding on 64 bit], <bounds>, Data].
        // Where <bounds> (for an MD array) is an array of [LowerBound..., Length...].
        unsigned rank = pInfo->Rank;
        bool isMDArray = pInfo->IsMultiDimensional != 0;
        llvm::SmallVector<Metadata*> members;

        DIType* lengthDebugType = EmitPrimitiveType(CORINFO_TYPE_INT);
        DIDerivedType* lengthDebugField = CreateMember("Length", lengthDebugType, OFFSETOF__CORINFO_Array__length);
        members.push_back(lengthDebugField);

        if (isMDArray)
        {
            unsigned lowerBoundsOffset = Compiler::eeGetMDArrayLowerBoundOffset(rank, 0);
            DIType* boundsDebugType = CreateFixedArrayType(lengthDebugType, rank);
            DIDerivedType* lowerBoundsDebugField = CreateMember("LowerBounds", boundsDebugType, lowerBoundsOffset);
            members.push_back(lowerBoundsDebugField);

            unsigned lengthsOffset = Compiler::eeGetMDArrayLengthOffset(rank, 0);
            DIDerivedType* lengthsDebugField = CreateMember("Lengths", boundsDebugType, lengthsOffset);
            members.push_back(lengthsDebugField);
        }

        unsigned dataOffset = isMDArray ? Compiler::eeGetMDArrayDataOffset(rank) : Compiler::eeGetArrayDataOffset();
        DIType* elementDebugType = GetEmittedType(pInfo->ElementType);
        DIType* dataDebugType = CreateFixedArrayType(elementDebugType, 0);
        DIDerivedType* dataDebugField = CreateMember("Data", dataDebugType, dataOffset);
        members.push_back(dataDebugField);

        DIType* debugType = EmitClassTypeWithMembers(pInfo->Name, dataOffset, members);
        return debugType;
    }

    DIType* EmitPointerType(CORINFO_LLVM_POINTER_TYPE_DEBUG_INFO* pInfo)
    {
        DIType* debugPointeeType = GetEmittedType(pInfo->ElementType);
        DIType* debugPointerType;
        if (pInfo->IsReference != 0)
        {
            // Reference to a reference is not valid C++; our target debuggers cannot handle it. Emit reference to
            // a pointer instead.
            if (debugPointeeType->getTag() == DW_TAG_reference_type)
            {
                debugPointeeType = llvm::cast<DIDerivedType>(debugPointeeType)->getBaseType();
                debugPointeeType = m_diBuilder.createPointerType(debugPointeeType, TARGET_POINTER_BITS);
            }

            debugPointerType =
                m_diBuilder.createReferenceType(DW_TAG_reference_type, debugPointeeType, TARGET_POINTER_BITS);
        }
        else
        {
            debugPointerType = m_diBuilder.createPointerType(debugPointeeType, TARGET_POINTER_BITS);
        }

        return debugPointerType;
    }

    DIType* EmitForwardType(CORINFO_LLVM_FORWARD_TYPE_DEBUG_INFO* pInfo)
    {
        unsigned tag;
        switch (pInfo->Kind)
        {
            case CORINFO_LLVM_DEBUG_TYPE_FORWARD_STRUCT:
                tag = DW_TAG_structure_type;
                break;
            case CORINFO_LLVM_DEBUG_TYPE_FORWARD_ENUM:
                tag = DW_TAG_enumeration_type;
                break;
            default:
                unreached();
        }
        return m_diBuilder.createForwardDecl(tag, pInfo->Name, nullptr, nullptr, 0);
    }

    DIType* EmitFunctionType(CORINFO_LLVM_FUNCTION_TYPE_DEBUG_INFO* pInfo)
    {
        llvm::SmallVector<Metadata*> debugParameters;
        debugParameters.push_back(GetEmittedType(pInfo->ReturnType));
        if (pInfo->TypeOfThisPointer != NO_DEBUG_TYPE)
        {
            DIType* objPtrType = GetEmittedType(pInfo->TypeOfThisPointer);
            debugParameters.push_back(m_diBuilder.createObjectPointerType(objPtrType, /* Implicit */ true));
        }
        for (size_t i = 0; i < pInfo->NumberOfArguments; i++)
        {
            debugParameters.push_back(GetEmittedType(pInfo->ArgumentTypes[i]));
        }

        llvm::DITypeRefArray debugParametersArray = m_diBuilder.getOrCreateTypeArray(debugParameters);
        DIType* debugFuncType = m_diBuilder.createSubroutineType(debugParametersArray);
        return debugFuncType;
    }

    DIType* EmitClassTypeWithMembers(StringRef name, unsigned size, ArrayRef<Metadata*> elements)
    {
        // We create a distinct array here because we may later need to append declared methods to it.
        DINodeArray members = llvm::MDTuple::getDistinct(m_context->Context, elements);
        DIType* debugType = m_diBuilder.createClassType(nullptr, name, nullptr, 0, size * BITS_PER_BYTE, 0, 0,
            DINode::FlagZero, nullptr, members);
        return debugType;
    }

    DIDerivedType* CreateMember(StringRef name, llvm::DIType* debugType, unsigned offset)
    {
        return m_diBuilder.createMemberType(nullptr, name, nullptr, 0, debugType->getSizeInBits(),
            debugType->getAlignInBits(), offset * BITS_PER_BYTE, DINode::FlagZero, debugType);
    }

    DIType* CreateFixedArrayType(DIType* elementDebugType, unsigned size)
    {
        uint64_t sizeInBits = elementDebugType->getSizeInBits() * size;
        llvm::DISubrange* boundsRange = m_diBuilder.getOrCreateSubrange(0, size);
        DINodeArray boundsArray = m_diBuilder.getOrCreateArray(boundsRange);
        DIType* debugType =
            m_diBuilder.createArrayType(sizeInBits, elementDebugType->getAlignInBits(), elementDebugType, boundsArray);

        return debugType;
    }

    void EmitStaticBaseSymbolsRoot()
    {
        if (m_staticBaseSymbols.empty())
        {
            return;
        }

        // The static base declarations are only referenced from debug info; keep the compiler (but not the linker,
        // which will resolve the references to the actual definitions) from deleting them as unused.
        llvm::ArrayType* usedType = llvm::ArrayType::get(llvm::PointerType::getUnqual(m_context->Context),
                                                         static_cast<uint64_t>(m_staticBaseSymbols.size()));
        llvm::Constant* usedValue = llvm::ConstantArray::get(usedType, m_staticBaseSymbols);
        llvm::GlobalVariable* usedVar = new llvm::GlobalVariable(m_context->Module, usedType, false,
            llvm::GlobalValue::AppendingLinkage, usedValue, "llvm.compiler.used");
        usedVar->setSection("llvm.metadata");
    }

    void EmitDebugInfoRootFunction()
    {
        if ((m_context->Flags & CORINFO_LLVM_STCC_ROOT_DEBUG_TYPES) == 0)
        {
            // This is a code module, all the necessary types are already referenced.
            return;
        }

        // Create our no-op defined function.
        Type* llvmPtrType = llvm::PointerType::getUnqual(m_context->Context);
        FunctionType* llvmFuncType = FunctionType::get(llvmPtrType, /* isVarArg */ true);
        Function* llvmFunc = Function::Create(
            llvmFuncType, llvm::GlobalValue::ExternalLinkage, "dotnet_debug_types_root", m_context->Module);
        llvm::BasicBlock* llvmBlock = llvm::BasicBlock::Create(m_context->Context, "", llvmFunc);
        llvm::ReturnInst::Create(m_context->Context, llvm::Constant::getNullValue(llvmPtrType), llvmBlock);

        // Make sure it's preserved by the linker.
        llvm::ArrayType* usedType = llvm::ArrayType::get(llvmFunc->getType(), 1);
        llvm::Constant* usedValue = llvm::ConstantArray::get(usedType, {llvmFunc});
        new llvm::GlobalVariable(m_context->Module, usedType, true, llvm::GlobalValue::AppendingLinkage, usedValue, "llvm.used");

        // TODO-LLVM: workaround for consumers not resolving type forward declarations; remove once LLVM emits
        // DW_FORM_ref_addr relocations or the consumers handle them. See issue #404.
        // Now for the last step - pretend it's got a huge function pointer containing all of the types we've emitted.
        // This way, our consumers (wasmtime's DI GC) will preserve the types. This is a workaround which wouldn't be
        // needed had LLVM had a way to emit DWARF's DW_FORM_ref_addr relocations directly. Alas, we have to rely on
        // forward declarations, which won't be resolved by the simple-minded GC algorithm in wasmtime.
        // TODO-LLVM-DI: make this into a linked list of some kind to avoid algorithmic problems in consumers.
        llvm::DITypeRefArray diRootedTypes = llvm::DINode::getDistinct(m_context->Context, {nullptr});
        for (int i = 0; i < m_diTypes.size(); i++)
        {
            DIType* diType = m_diTypes[i];
            if ((diType != nullptr) &&
                (diType->getTag() == DW_TAG_structure_type || diType->getTag() == DW_TAG_class_type ||
                 diType->getTag() == DW_TAG_enumeration_type) &&
                !diType->isForwardDecl())
            {
                // We could optimize this by only including roots of strongly connected components.
                diRootedTypes->push_back(diType);
            }
        }
        DIType* diRootTypes = m_diBuilder.createSubroutineType(diRootedTypes);
        diRootTypes = m_diBuilder.createPointerType(diRootTypes, TARGET_POINTER_BITS);

        DISubroutineType* debugFuncType = m_diBuilder.createSubroutineType(m_diBuilder.getOrCreateTypeArray({diRootTypes}));
        DISubprogram* debugFunc = m_diBuilder.createFunction(
            nullptr, llvmFunc->getName(), "", nullptr, 0, debugFuncType, 0, DINode::FlagZero, DISubprogram::SPFlagDefinition);
        llvmFunc->setSubprogram(debugFunc);
    }
};

//------------------------------------------------------------------------
// createDebugFiles: Create the DWARF files for the documents of a method.
//
// Return Value:
//    The files, indexed by the document index of the line numbers of "pInfo".
//
static DIFile** createDebugFiles(DIBuilder* diBuilder, CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo, CompAllocator allocator)
{
    DIFile** files = new (allocator) DIFile*[pInfo->DocumentCount];
    for (unsigned i = 0; i < pInfo->DocumentCount; i++)
    {
        files[i] = diBuilder->createFile(pInfo->Documents[i].FileName, pInfo->Documents[i].Directory);
    }

    return files;
}

void Llvm::initializeDebugInfo()
{
    if (!_compiler->opts.compDbgInfo)
    {
        return;
    }

    CORINFO_LLVM_METHOD_DEBUG_INFO info;
    GetDebugInfoForCurrentMethod(&info);

    if (info.DocumentCount == 0 || info.LineNumberCount == 0)
    {
        return;
    }

    assert((info.Documents != nullptr) && (info.SortedLineNumbers != nullptr));
    m_lineNumberCount = info.LineNumberCount;
    m_lineNumbers = info.SortedLineNumbers;

    TypeDebugInfoModule* debugTypes = m_context->GetDebugTypes();
    m_diBuilder = debugTypes->GetDIBuilder();
    m_diFiles = createDebugFiles(m_diBuilder, &info, _compiler->getAllocator(CMK_DebugInfo));

    // For debug type unification across compile units to work, we need to first declare our methods. This is not
    // really specified anywhere, but it is how C++ DI is emitted and how LLDB expects these things to be shaped.
    DISubprogram* debugDecl = debugTypes->GetEmittedMethodDecl(info.Decl);
    unsigned lineNo = m_lineNumbers[0].LineNumber;
    DISubprogram::DISPFlags funcFlags = DISubprogram::SPFlagDefinition;

    DIFile* debugFile = m_diFiles[m_lineNumbers[0].DocumentIndex];
    m_diFunction = m_diBuilder->createFunction(nullptr, debugDecl->getName(), debugDecl->getLinkageName(),
        debugFile, lineNo, debugDecl->getType(), 0, debugDecl->getFlags(), funcFlags, nullptr, debugDecl);

    initializeDebugVariables(&info);

    getRootLlvmFunction()->setSubprogram(m_diFunction);
    initializeDebugFunclets();
}

//------------------------------------------------------------------------
// initializeDebugFunclets: Create the subprograms for funclets.
//
// Funclets are separate LLVM (and thus WASM) functions, so they need their own
// subprograms: locations whose scope is the root's subprogram are not valid in
// them. We describe each funclet as an outlined part of the root method, named
// "<method>$<kind>", much like Clang does for outlined SEH filters/finallys.
//
void Llvm::initializeDebugFunclets()
{
    unsigned funcCount = _compiler->compFuncCount();
    m_diFunctions = new (_compiler->getAllocator(CMK_DebugInfo)) DISubprogram*[funcCount]();
    m_diFunctions[ROOT_FUNC_IDX] = m_diFunction;

    DISubroutineType* debugFuncType = nullptr;
    for (unsigned funcIdx = 1; funcIdx < funcCount; funcIdx++)
    {
        if (!isLlvmFunctionReachable(funcIdx))
        {
            continue;
        }

        FuncInfoDsc* funcInfo = _compiler->funGetFunc(funcIdx);
        EHblkDsc* ehDsc = _compiler->ehGetDsc(funcInfo->funEHIndex);
        const char* kindName;
        if (funcInfo->funKind == FUNC_FILTER)
        {
            kindName = "$Filter";
        }
        else if (ehDsc->HasFinallyHandler())
        {
            kindName = "$Finally";
        }
        else
        {
            kindName = "$Fault";
        }

        unsigned lineNo = m_diFunction->getLine();
        DIFile* debugFile = m_diFunction->getFile();
        BasicBlock* firstBlock = getFirstBlockForFunction(funcIdx);
        if (!firstBlock->HasFlag(BBF_INTERNAL) && (firstBlock->bbCodeOffs != BAD_IL_OFFSET))
        {
            CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumber =
                getLineNumberForILOffset(m_lineNumbers, m_lineNumberCount, firstBlock->bbCodeOffs);
            lineNo = lineNumber->LineNumber;
            debugFile = m_diFiles[lineNumber->DocumentIndex];
        }

        if (debugFuncType == nullptr)
        {
            debugFuncType = m_diBuilder->createSubroutineType(m_diBuilder->getOrCreateTypeArray({nullptr}));
        }

        Function* llvmFunc = getLlvmFunctionForIndex(funcIdx);
        DISubprogram::DISPFlags spFlags = DISubprogram::SPFlagDefinition;
        if (llvmFunc->hasLocalLinkage())
        {
            spFlags |= DISubprogram::SPFlagLocalToUnit;
        }
        DISubprogram* debugFunc = m_diBuilder->createFunction(nullptr, (m_diFunction->getName() + kindName).str(),
            llvmFunc->getName(), debugFile, lineNo, debugFuncType, lineNo, DINode::FlagZero, spFlags);

        llvmFunc->setSubprogram(debugFunc);
        m_diFunctions[funcIdx] = debugFunc;
    }
}

void Llvm::initializeDebugVariables(CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo)
{
    DIFile* debugFile = m_diFunction->getFile();
    TypeDebugInfoModule* debugTypes = m_context->GetDebugTypes();
    for (size_t i = 0; i < pInfo->VariableCount; i++)
    {
        CORINFO_LLVM_VARIABLE_DEBUG_INFO* pVariableInfo = &pInfo->Variables[i];
        DIType* debugType = debugTypes->GetEmittedType(pVariableInfo->Type);
        unsigned num = pVariableInfo->VarNumber;
        unsigned lclNum = _compiler->compMapILvarNum(num);

        llvm::DILocalVariable* debugVariable;
        if (num < m_info->compILargsCount)
        {
            bool isThis = m_info->compThisArg == lclNum;
            DINode::DIFlags flags = isThis ? (DINode::FlagObjectPointer | DINode::FlagArtificial) : DINode::FlagZero;

            debugVariable = m_diBuilder->createParameterVariable(m_diFunction, pVariableInfo->Name, num + 1, debugFile,
                                                                 0, debugType, false, flags);
        }
        else
        {
            debugVariable = m_diBuilder->createAutoVariable(m_diFunction, pVariableInfo->Name, debugFile, 0, debugType);
        }
        m_debugVariablesMap.Set(lclNum, debugVariable);
    }

    initializeInlineeDebugVariables();
}

//------------------------------------------------------------------------
// RecordInlineeLocals: Remember which locals of the root stand for the locals of an inlinee.
//
// Called by the inliner once an inline succeeded; the temporaries (and the arguments that got one) are described
// for the debugger as variables of the inlined method, see "initializeInlineeDebugVariables".
//
// Arguments:
//    inlineInfo - Information about the inline
//
void Llvm::RecordInlineeLocals(InlineInfo* inlineInfo)
{
    if (!_compiler->opts.compDbgInfo)
    {
        return;
    }

    if (m_inlineeLocals == nullptr)
    {
        m_inlineeLocals = new (_compiler->getAllocator(CMK_DebugInfo)) ArrayStack<InlineeLocalInfo>(
            _compiler->getAllocator(CMK_DebugInfo));
    }

    InlineContext* inlineContext = inlineInfo->inlineContext;
    for (unsigned argNum = 0; argNum < inlineInfo->argCnt; argNum++)
    {
        const InlArgInfo& argInfo = inlineInfo->inlArgInfo[argNum];
        if (argInfo.argHasTmp)
        {
            m_inlineeLocals->Push({inlineContext, argNum, argInfo.argTmpNum, /* IsParameter */ true, 0});
        }
        else if (argInfo.argIsInvariant && (argInfo.arg != nullptr) && argInfo.arg->GetNode()->IsCnsIntOrI())
        {
            // The constant takes the place of the parameter in the body of the inlinee.
            int64_t constant = argInfo.arg->GetNode()->AsIntConCommon()->IntegralValue();
            m_inlineeLocals->Push({inlineContext, argNum, BAD_VAR_NUM, /* IsParameter */ true, constant});
        }
    }

    unsigned localCount = inlineInfo->inlineCandidateInfo->methInfo.locals.numArgs;
    for (unsigned localNum = 0; localNum < localCount; localNum++)
    {
        unsigned tmpNum = inlineInfo->lclTmpNum[localNum];
        if (tmpNum != BAD_VAR_NUM)
        {
            m_inlineeLocals->Push({inlineContext, inlineInfo->argCnt + localNum, tmpNum, /* IsParameter */ false, 0});
        }
    }
}

//------------------------------------------------------------------------
// initializeInlineeDebugVariables: Create the variables for the locals of inlined methods.
//
// The variables are scoped to the subprogram of the inlinee, and get located like those of the root: the locals
// of the inlinee are locals of the root as far as the code is concerned.
//
void Llvm::initializeInlineeDebugVariables()
{
    if (m_inlineeLocals == nullptr)
    {
        return;
    }

    CompAllocator alloc = _compiler->getAllocator(CMK_DebugInfo);
    m_inlineeLocalContextMap = new (alloc) InlineeLocalContextMap(alloc);

    TypeDebugInfoModule* debugTypes = m_context->GetDebugTypes();
    for (int i = 0; i < m_inlineeLocals->Height(); i++)
    {
        const InlineeLocalInfo& local = m_inlineeLocals->BottomRef(i);
        InlineeDebugInfo* inlineeInfo = getInlineeDebugInfo(local.Context);
        if (inlineeInfo == nullptr)
        {
            continue;
        }

        for (unsigned varIdx = 0; varIdx < inlineeInfo->VariableCount; varIdx++)
        {
            CORINFO_LLVM_VARIABLE_DEBUG_INFO* pVariableInfo = &inlineeInfo->Variables[varIdx];
            if (pVariableInfo->VarNumber != local.VarNum)
            {
                continue;
            }

            DIType* debugType = debugTypes->GetEmittedType(pVariableInfo->Type);
            DIFile* debugFile = inlineeInfo->Subprogram->getFile();
            llvm::DILocalVariable* debugVariable;
            if (local.IsParameter)
            {
                bool isThis = (local.VarNum == 0) && !strcmp(pVariableInfo->Name, "this");
                DINode::DIFlags flags =
                    isThis ? (DINode::FlagObjectPointer | DINode::FlagArtificial) : DINode::FlagZero;
                debugVariable = m_diBuilder->createParameterVariable(
                    inlineeInfo->Subprogram, pVariableInfo->Name, local.VarNum + 1, debugFile, 0, debugType, false, flags);
            }
            else
            {
                debugVariable = m_diBuilder->createAutoVariable(
                    inlineeInfo->Subprogram, pVariableInfo->Name, debugFile, 0, debugType);
            }

            if (local.LclNum == BAD_VAR_NUM)
            {
                if (m_inlineeConstantParameters == nullptr)
                {
                    m_inlineeConstantParameters = new (alloc) ArrayStack<InlineeConstantParameter>(alloc);
                }

                m_inlineeConstantParameters->Push({debugVariable, local.Context, local.Constant});
            }
            else
            {
                m_debugVariablesMap.Set(local.LclNum, debugVariable);
                m_inlineeLocalContextMap->Set(local.LclNum, local.Context);
            }
            break;
        }
    }
}

void Llvm::declareDebugVariables()
{
    // We only expect to declare variables in prologs.
    assert(_builder.getCurrentDebugLocation().get() == nullptr);

    if (m_diFunction == nullptr)
    {
        return;
    }

    declareDebugVariables(ROOT_FUNC_IDX, m_diFunction);
    declareInlineeConstantParameters();
}

//------------------------------------------------------------------------
// declareInlineeConstantParameters: Give the parameters of inlinees that were replaced by constants their values.
//
// The value holds in the whole of the inlined code: LLVM limits the range of the variable to that of its scope.
//
void Llvm::declareInlineeConstantParameters()
{
    if (m_inlineeConstantParameters == nullptr)
    {
        return;
    }

    llvm::Type* constantLlvmType = Type::getInt64Ty(m_context->Context);
    for (int i = 0; i < m_inlineeConstantParameters->Height(); i++)
    {
        const InlineeConstantParameter& parameter = m_inlineeConstantParameters->BottomRef(i);
        DISubprogram* inlineeFunction = getInlineeDebugInfo(parameter.Context)->Subprogram;
        DILocation* callSite = getInlineeCallSiteLocation(parameter.Context);
        DILocation* debugLocation = DILocation::get(m_context->Context, 0, 0, inlineeFunction,
                                                    (callSite != nullptr) ? callSite : getArtificialDebugLocation());
        llvm::DbgRecord* debugRecord = llvm::cast<llvm::DbgRecord*>(m_diBuilder->insertDbgValueIntrinsic(
            llvm::ConstantInt::get(constantLlvmType, parameter.Constant, /* isSigned */ true), parameter.Variable,
            m_diBuilder->createExpression(), debugLocation, _builder.GetInsertPoint()));
        JITDUMPEXEC(displayValue(debugRecord));
    }
}

//------------------------------------------------------------------------
// declareDebugVariablesInFunclets: Declare variables visible in funclets.
//
// Funclets can only see the locals that live on the shadow frame. We give
// each funclet its own copies of the variables (scoped to its subprogram),
// located via the shadow stack the funclet was called with. The other locals
// are described without a location: the funclet cannot know their values, but
// the debugger lists them as optimized out.
//
void Llvm::declareDebugVariablesInFunclets()
{
    for (unsigned funcIdx = 1; funcIdx < _compiler->compFuncCount(); funcIdx++)
    {
        DISubprogram* diFunction = m_diFunctions[funcIdx];
        if (diFunction == nullptr)
        {
            continue;
        }

        llvm::IRBuilderBase::InsertPoint ambientIp = _builder.saveIP();
        _builder.restoreIP(getOrCreateEarlyPrologForFunction(funcIdx));
        _builder.SetCurrentDebugLocation(nullptr); // By convention, prologs have no debug info.

        declareDebugVariables(funcIdx, diFunction);

        _builder.restoreIP(ambientIp);
    }
}

void Llvm::declareDebugVariables(unsigned funcIdx, DISubprogram* diFunction)
{
    bool isFunclet = funcIdx != ROOT_FUNC_IDX;
    bool isFilter = isFunclet && (_compiler->funGetFunc(funcIdx)->funKind == FUNC_FILTER);
    Function* llvmFunc = getLlvmFunctionForIndex(funcIdx);

    DILocation* rootDebugLocation = DILocation::get(m_context->Context, 0, 0, diFunction);
    Value* spilledShadowStackAddr = nullptr;
    for (auto lcl : decltype(m_debugVariablesMap)::KeyValueIteration(&m_debugVariablesMap))
    {
        unsigned lclNum = lcl->GetKey();
        LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);
        if (!isFunclet && _compiler->lvaInSsa(lclNum))
        {
            // Managed with "assignDebugVariable". Funclets only see the locals with a home on the shadow frame,
            // which includes the ones in SSA that the root spills to it.
            continue;
        }

        // The locals of inlinees belong to the root, and are located in the scope of the inlined call.
        DILocation* debugLocation = rootDebugLocation;
        InlineContext* inlineeContext;
        if ((m_inlineeLocalContextMap != nullptr) && m_inlineeLocalContextMap->Lookup(lclNum, &inlineeContext))
        {
            if (isFunclet)
            {
                continue;
            }

            DILocation* callSite = getInlineeCallSiteLocation(inlineeContext);
            debugLocation = DILocation::get(m_context->Context, 0, 0, getInlineeDebugInfo(inlineeContext)->Subprogram,
                                            (callSite != nullptr) ? callSite : getArtificialDebugLocation());
        }

        Value* addressValue;
        ArrayStack<uint64_t> diExpression(_compiler->getAllocator(CMK_DebugInfo));
        if (isShadowFrameLocal(varDsc))
        {
            // TODO-LLVM: remove once dbg.declare accepts the shadow stack directly downstream. See issue #404.
            // The obvious way to implement this (by just passing the shadow stack to dbg.declare) does not
            // work due to downstream issues. We use a workaround of spilling the shadow stack to an alloca.
            if (spilledShadowStackAddr == nullptr)
            {
                // Filters access the frame via the "original" shadow stack (see LSSA), other funclets via the
                // shadow stack argument, which for them points at the frame of the root.
                Value* shadowStackValue;
                if (!isFunclet)
                {
                    shadowStackValue = getShadowStack();
                }
                else if (isFilter)
                {
                    shadowStackValue = llvmFunc->getArg(ORIGINAL_SHADOW_STACK_ARG_INDEX);
                }
                else
                {
                    shadowStackValue = llvmFunc->getArg(SHADOW_STACK_ARG_INDEX);
                }

                spilledShadowStackAddr = _builder.CreateAlloca(getPtrLlvmType());
                JITDUMPEXEC(displayValue(spilledShadowStackAddr));
                Instruction* storeInst = _builder.CreateStore(shadowStackValue, spilledShadowStackAddr);
                if (isFunclet)
                {
                    // The LLVM optimizations would otherwise promote the alloca to its value, the argument of the
                    // funclet, which is not live in all of its code: the variables would have no location there.
                    llvm::cast<llvm::StoreInst>(storeInst)->setVolatile(true);
                }
                JITDUMPEXEC(displayValue(storeInst));
            }

            unsigned lclOffset = varDsc->GetStackOffset();
            if (isFilter && (m_sparseVirtualUnwindFrameLclNum != BAD_VAR_NUM))
            {
                // In the sparse model, the original shadow stack pointer is the address of the virtual uwnind frame.
                lclOffset -= _compiler->lvaGetDesc(m_sparseVirtualUnwindFrameLclNum)->GetStackOffset();
            }

            addressValue = spilledShadowStackAddr;
            diExpression.Push(DW_OP_deref);
            diExpression.Push(DW_OP_plus_uconst);
            diExpression.Push(lclOffset);
        }
        else if (!isFunclet && (varDsc->lvRefCnt() != 0))
        {
            addressValue = getLocalAddr(lclNum);
        }
        else if (isFunclet)
        {
            // Not on the shadow frame: the local is out of reach of the funclet.
            addressValue = nullptr;
        }
        else
        {
            continue;
        }
        if ((addressValue != nullptr) && _compiler->lvaIsImplicitByRefLocal(lclNum))
        {
            diExpression.Push(DW_OP_deref);
        }

        llvm::DILocalVariable* debugVariable = lcl->GetValue();
        if (isFunclet)
        {
            if (debugVariable->getArg() != 0)
            {
                debugVariable = m_diBuilder->createParameterVariable(diFunction, debugVariable->getName(),
                    debugVariable->getArg(), debugVariable->getFile(), 0, debugVariable->getType(),
                    /* AlwaysPreserve */ true, debugVariable->getFlags());
            }
            else
            {
                debugVariable = m_diBuilder->createAutoVariable(diFunction, debugVariable->getName(),
                    debugVariable->getFile(), 0, debugVariable->getType(), /* AlwaysPreserve */ true,
                    debugVariable->getFlags());
            }
        }

        DIExpression* debugExpression = m_diBuilder->createExpression(AsRef(diExpression));
        llvm::DbgRecord* debugRecord;
        if (addressValue == nullptr)
        {
            // A poison value is "optimized out" in the DWARF.
            debugRecord = llvm::cast<llvm::DbgRecord*>(m_diBuilder->insertDbgValueIntrinsic(
                llvm::PoisonValue::get(getPtrLlvmType()), debugVariable, debugExpression, debugLocation,
                _builder.GetInsertPoint()));
        }
        else
        {
            debugRecord = llvm::cast<llvm::DbgRecord*>(m_diBuilder->insertDeclare(
                addressValue, debugVariable, debugExpression, debugLocation, _builder.GetInsertPoint()));
        }
        JITDUMP("Declaring V%02u:\n", lclNum);
        JITDUMPEXEC(displayValue(debugRecord));
    }
}

void Llvm::assignDebugVariable(unsigned lclNum, Value* value)
{
    assert(_compiler->lvaInSsa(lclNum));

    // The variables we have belong to the root's subprogram; funclets only see the shadow frame ones.
    llvm::DILocalVariable* debugVariable;
    if ((getCurrentLlvmFunctionIndex() == ROOT_FUNC_IDX) && m_debugVariablesMap.Lookup(lclNum, &debugVariable))
    {
        DIExpression* diExpression = _compiler->lvaIsImplicitByRefLocal(lclNum)
            ? m_diBuilder->createExpression({DW_OP_deref})
            : m_diBuilder->createExpression();

        // The location must be in the same subprogram as the variable. That is the root, or the inlinee that the
        // variable is a local of: its location is the one of the inlinee's code, if the current one is.
        DILocation* debugLocation = getCurrentOrArtificialDebugLocation();
        InlineContext* inlineeContext;
        if ((m_inlineeLocalContextMap != nullptr) && m_inlineeLocalContextMap->Lookup(lclNum, &inlineeContext))
        {
            DISubprogram* inlineeFunction = getInlineeDebugInfo(inlineeContext)->Subprogram;
            DILocation* callSite = getInlineeCallSiteLocation(inlineeContext);
            callSite = (callSite != nullptr) ? callSite : getArtificialDebugLocation();
            DILocation* inlineeLocation = nullptr;
            for (DILocation* location = debugLocation; location != nullptr; location = location->getInlinedAt())
            {
                if ((location->getScope()->getSubprogram() == inlineeFunction) && (location->getInlinedAt() == callSite))
                {
                    inlineeLocation = location;
                    break;
                }
            }

            debugLocation = (inlineeLocation != nullptr)
                ? inlineeLocation
                : DILocation::get(m_context->Context, 0, 0, inlineeFunction, callSite);
        }
        else
        {
            while (debugLocation->getInlinedAt() != nullptr)
            {
                debugLocation = debugLocation->getInlinedAt();
            }
        }

        llvm::DbgRecord* debugRecord;
        debugRecord = llvm::cast<llvm::DbgRecord*>(m_diBuilder->insertDbgValueIntrinsic(
            value, debugVariable, diExpression, debugLocation, _builder.GetInsertPoint()));
        DBEXEC(CurrentBlock() == nullptr, JITDUMPEXEC(displayValue(debugRecord)));
    }
}

void Llvm::finalizeDebugInfo()
{
    if (m_diFunction != nullptr)
    {
        declareDebugVariablesInFunclets();

        for (unsigned funcIdx = 0; funcIdx < _compiler->compFuncCount(); funcIdx++)
        {
            if (m_diFunctions[funcIdx] != nullptr)
            {
                m_diBuilder->finalizeSubprogram(m_diFunctions[funcIdx]);
            }
        }
    }
}

CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* Llvm::getLineNumberForILOffset(
    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumbers, unsigned lineNumberCount, unsigned ilOffset)
{
    // The line number array we have is sorted; we'll use a blend of binary and linear search to find the mapping.
    const int LINEAR_SEARCH_THRESHOLD = 8;
    assert(lineNumberCount != 0);

    unsigned lowIndex = 0;
    unsigned highIndex = lineNumberCount;
    while ((highIndex - lowIndex) > LINEAR_SEARCH_THRESHOLD)
    {
        unsigned middleIndex = (lowIndex + highIndex) / 2;
        if (ilOffset < lineNumbers[middleIndex].ILOffset)
        {
            highIndex = middleIndex;
        }
        else
        {
            lowIndex = middleIndex;
        }
    }

    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumber = &lineNumbers[lowIndex];
    for (unsigned index = lowIndex; index < highIndex; index++)
    {
        if (ilOffset < lineNumbers[index].ILOffset)
        {
            break;
        }

        lineNumber = &lineNumbers[index];
    }

    return lineNumber;
}

//------------------------------------------------------------------------
// getInlineeDebugInfo: Get the debug info for code inlined into this method.
//
// Arguments:
//    inlineContext - The (non-root) inline context
//
// Return Value:
//    The subprogram and line table to use for "inlineContext", or "nullptr"
//    if the inlinee has no debug info (its code is then attributed to the
//    call site).
//
InlineeDebugInfo* Llvm::getInlineeDebugInfo(InlineContext* inlineContext)
{
    assert(!inlineContext->IsRoot());
    if (m_inlineeDebugInfoMap == nullptr)
    {
        CompAllocator alloc = _compiler->getAllocator(CMK_DebugInfo);
        m_inlineeDebugInfoMap = new (alloc) InlineeDebugInfoMap(alloc);
    }

    InlineeDebugInfo* pInlineeInfo;
    if (m_inlineeDebugInfoMap->Lookup(inlineContext, &pInlineeInfo))
    {
        return pInlineeInfo;
    }

    pInlineeInfo = nullptr;
    CORINFO_LLVM_METHOD_DEBUG_INFO info;
    GetDebugInfoForInlinee(inlineContext->GetCallee(), &info);
    if ((info.DocumentCount != 0) && (info.LineNumberCount != 0))
    {
        TypeDebugInfoModule* debugTypes = m_context->GetDebugTypes();
        DIFile** debugFiles = createDebugFiles(debugTypes->GetDIBuilder(), &info, _compiler->getAllocator(CMK_DebugInfo));
        unsigned lineNo = info.SortedLineNumbers[0].LineNumber;
        DISubprogram* debugFunc = debugTypes->GetOrCreateInlineeDefinition(
            info.Decl, debugFiles[info.SortedLineNumbers[0].DocumentIndex], lineNo);

        pInlineeInfo = new (_compiler->getAllocator(CMK_DebugInfo)) InlineeDebugInfo();
        pInlineeInfo->Subprogram = debugFunc;
        pInlineeInfo->Files = debugFiles;
        pInlineeInfo->LineNumberCount = info.LineNumberCount;
        pInlineeInfo->LineNumbers = info.SortedLineNumbers;
        pInlineeInfo->VariableCount = info.VariableCount;
        pInlineeInfo->Variables = info.Variables;
    }

    m_inlineeDebugInfoMap->Set(inlineContext, pInlineeInfo);
    return pInlineeInfo;
}

DISubprogram* Llvm::getCurrentDebugFunction()
{
    assert(m_diFunction != nullptr);
    DISubprogram* diFunction = m_diFunctions[getCurrentLlvmFunctionIndex()];
    assert(diFunction != nullptr);
    return diFunction;
}

//------------------------------------------------------------------------
// resetDebugLocationForFunction: Reset the current location when switching functions.
//
// Locations are function-specific; we must not carry them over from code in
// another function (e. g. from the root to a funclet).
//
void Llvm::resetDebugLocationForFunction(unsigned funcIdx)
{
    if (m_diFunctions != nullptr)
    {
        _builder.SetCurrentDebugLocation(DILocation::get(m_context->Context, 0, 0, m_diFunctions[funcIdx]));
    }
}

//------------------------------------------------------------------------
// getDebugLocation: Get the DWARF location for a (possibly inlined) IL location.
//
// For code from inlinees, this builds the "inlinedAt" chain of call sites,
// which LLVM turns into "DW_TAG_inlined_subroutine" DIEs. Inlinees without
// debug info, and IL locations that are not valid, are attributed to their
// call site (as was the case for all inlinees before this was supported).
//
// Arguments:
//    debugInfo - The debug info
//
// Return Value:
//    The location, or "nullptr" if "debugInfo" has no meaningful location.
//
DILocation* Llvm::getDebugLocation(const DebugInfo& debugInfo)
{
    InlineContext* inlineContext = debugInfo.GetInlineContext();
    if (inlineContext == nullptr)
    {
        return nullptr;
    }

    ILLocation ilLocation = debugInfo.GetLocation();
    if (inlineContext->IsRoot())
    {
        if (!ilLocation.IsValid())
        {
            return nullptr;
        }

        CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumber =
            getLineNumberForILOffset(m_lineNumbers, m_lineNumberCount, ilLocation.GetOffset());
        return getDebugLocation(
            lineNumber->LineNumber, getCurrentDebugFunction(), m_diFiles[lineNumber->DocumentIndex]);
    }

    InlineeDebugInfo* pInlineeInfo = getInlineeDebugInfo(inlineContext);
    DILocation* callSiteLocation = getInlineeCallSiteLocation(inlineContext);
    if ((pInlineeInfo == nullptr) || !ilLocation.IsValid())
    {
        return callSiteLocation;
    }

    // "inlinedAt" must be present for code in inlinees. The call does not always have a valid location; in that
    // case, use the current location if it is in the caller (it then usually is that of the enclosing statement),
    // otherwise fall back to an artificial location.
    if (callSiteLocation == nullptr)
    {
        InlineContext* callerContext = inlineContext->GetParent();
        while (!callerContext->IsRoot() && (getInlineeDebugInfo(callerContext) == nullptr))
        {
            callerContext = callerContext->GetParent();
        }

        DISubprogram* callerDebugFunc = callerContext->IsRoot() ? getCurrentDebugFunction()
                                                                : getInlineeDebugInfo(callerContext)->Subprogram;
        for (DILocation* location = _builder.getCurrentDebugLocation(); location != nullptr;
             location = location->getInlinedAt())
        {
            if (location->getScope()->getSubprogram() == callerDebugFunc)
            {
                callSiteLocation = location;
                break;
            }
        }

        if (callSiteLocation == nullptr)
        {
            callSiteLocation = getArtificialDebugLocation();
        }
    }

    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumber =
        getLineNumberForILOffset(pInlineeInfo->LineNumbers, pInlineeInfo->LineNumberCount, ilLocation.GetOffset());
    return getDebugLocation(lineNumber->LineNumber, pInlineeInfo->Subprogram, pInlineeInfo->Files[lineNumber->DocumentIndex],
                            callSiteLocation);
}

//------------------------------------------------------------------------
// getInlineeCallSiteLocation: Get the DWARF location of the call that was inlined.
//
// This is the "inlinedAt" of the inlinee's code and variables. It is the location of the statement that contains
// the call: the IL offset of the call itself that the inliner has is not reliably set (see "InlineCandidateInfo").
//
// Arguments:
//    inlineContext - The (non-root) inline context
//
// Return Value:
//    The location, or "nullptr" if the call has no meaningful location.
//
DILocation* Llvm::getInlineeCallSiteLocation(InlineContext* inlineContext)
{
    assert(!inlineContext->IsRoot());
    return getDebugLocation(DebugInfo(inlineContext->GetParent(), inlineContext->GetLocation()));
}

//------------------------------------------------------------------------
// getCallDebugLocation: Get the DWARF location of a call.
//
// Arguments:
//    call - The call
//
// Return Value:
//    The location of the call instruction, which can differ from the one of the statement containing it;
//    "nullptr" if the call has none.
//
DILocation* Llvm::getCallDebugLocation(GenTreeCall* call)
{
    if ((m_diFunction == nullptr) || (call->gtCallILOffset == BAD_IL_OFFSET))
    {
        return nullptr;
    }

    return getDebugLocation(
        DebugInfo(call->gtInlineContext, ILLocation(call->gtCallILOffset, ICorDebugInfo::CALL_INSTRUCTION)));
}

//------------------------------------------------------------------------
// getDebugLocationForHandler: Get the DWARF location to use for the code that runs a handler.
//
// This is the location of the first code of the handler. It must not be line zero ("not user code"): when LLVM
// inlines a funclet into the code that calls it, the call site is where the funclet's frame is attributed to.
//
// Arguments:
//    ehDsc - The EH region
//
// Return Value:
//    The location; artificial if the handler has none.
//
DILocation* Llvm::getDebugLocationForHandler(EHblkDsc* ehDsc)
{
    for (BasicBlock* block : _compiler->Blocks(ehDsc->ebdHndBeg, ehDsc->ebdHndLast))
    {
        for (GenTree* node : LIR::AsRange(block))
        {
            if (node->OperIs(GT_IL_OFFSET))
            {
                DILocation* location = getDebugLocation(node->AsILOffset()->gtStmtDI);
                if (location != nullptr)
                {
                    return location;
                }
            }
        }
    }

    return getArtificialDebugLocation();
}

//------------------------------------------------------------------------
// getDebugLocation: Get the DWARF location for a line in a file.
//
// Locations in a file other than that of the subprogram (e. g. due to "#line" directives) are scoped to a
// "DILexicalBlockFile", which LLVM turns into the file index of the line table row.
//
// Arguments:
//    lineNo     - The line number
//    function   - The subprogram the location belongs to
//    file       - The file the line is in
//    inlinedAt  - The call site, if the location is in an inlinee
//
DILocation* Llvm::getDebugLocation(unsigned lineNo, DISubprogram* function, DIFile* file, DILocation* inlinedAt)
{
    DIScope* scope = function;
    if (file != function->getFile())
    {
        scope = m_diBuilder->createLexicalBlockFile(function, file);
    }

    return DILocation::get(m_context->Context, lineNo, 0, scope, inlinedAt);
}

DILocation* Llvm::getDebugLocation(unsigned lineNo)
{
    return DILocation::get(m_context->Context, lineNo, 0, getCurrentDebugFunction());
}

DILocation* Llvm::getArtificialDebugLocation()
{
    if (m_diFunction == nullptr)
    {
        return nullptr;
    }

    // Line number "0" is used to represent non-user code in DWARF.
    return getDebugLocation(0);
}

DILocation* Llvm::getCurrentOrArtificialDebugLocation()
{
    DILocation* debugLocation = _builder.getCurrentDebugLocation();
    if (debugLocation == nullptr)
    {
        debugLocation = getArtificialDebugLocation();
    }

    return debugLocation;
}

CORINFO_LLVM_DEBUG_TYPE_HANDLE SingleThreadedCompilationContext::EmitDebugTypeInfo(
    SingleThreadedCompilationContext* context, CORINFO_LLVM_TYPE_DEBUG_INFO* pInfo)
{
    return context->GetDebugTypes()->EmitType(pInfo);
}

CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE SingleThreadedCompilationContext::EmitDebugMethodDecl(
    SingleThreadedCompilationContext* context, CORINFO_LLVM_METHOD_DECL_DEBUG_INFO* pInfo)
{
    return context->GetDebugTypes()->EmitMethodDecl(pInfo);
}

TypeDebugInfoModule* SingleThreadedCompilationContext::GetDebugTypes()
{
    if (DebugTypes == nullptr)
    {
        DebugTypes = new TypeDebugInfoModule(this);
    }
    return DebugTypes;
}

void SingleThreadedCompilationContext::FinishDebugInfo()
{
    if (DebugTypes != nullptr)
    {
        DebugTypes->Finish();
        delete DebugTypes;
        DebugTypes = nullptr;
    }
}
