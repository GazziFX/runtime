// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

/*****************************************************************************/
#ifndef _LLVM_H_
#define _LLVM_H_
#undef __PLACEMENT_NEW_INLINE

#include "alloc.h"
#include "jitpch.h"
#include "sideeffects.h"
#include "jitgcinfo.h"
#include "llvmtypes.h"
#include "JitEEApi.Shared.cspp"
#include <new>

// TODO-LLVM-Upstream: figure out how to fix these warnings in LLVM headers.
#pragma warning(push)
#pragma warning(disable : 4005)
#pragma warning(disable : 4146)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
#pragma warning(disable : 4459)
#pragma warning(disable : 4702)
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#pragma warning(pop)
#include "llvmjitassert.h"

// Forward-declare some LLVM types to avoid including the corresponding header into each compilation unit.
namespace llvm
{
    class DIBuilder;
    class DbgRecord;
};

using llvm::LLVMContext;
using llvm::Module;
using llvm::Function;
using llvm::FunctionType;
using llvm::Value;
using llvm::Type;
using llvm::Instruction;
using llvm::AllocaInst;
using llvm::ArrayRef;
using llvm::StringRef;
using llvm::Twine;

using SSAName = Compiler::SSAName;
using structPassingKind = Compiler::structPassingKind;

const int TARGET_POINTER_BITS = TARGET_POINTER_SIZE * BITS_PER_BYTE;

// Part of the Jit/EE interface, must be kept in sync with the managed versions in "CorInfoImpl.Llvm.cs".
//
struct CORINFO_LLVM_EH_CLAUSE
{
    CORINFO_EH_CLAUSE_FLAGS Flags;
    unsigned EnclosingIndex;
    mdToken ClauseTypeToken;
    unsigned FilterIndex;
};

struct CORINFO_LLVM_JIT_TEST_INFO
{
    const char* ExpectedLssaAllocation;
};

typedef unsigned CORINFO_LLVM_DEBUG_TYPE_HANDLE;
typedef unsigned CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE;

const CORINFO_LLVM_DEBUG_TYPE_HANDLE NO_DEBUG_TYPE = 0;

struct CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO;
struct CORINFO_LLVM_METHOD_DECL_DEBUG_INFO;
struct CORINFO_LLVM_METHOD_DEBUG_INFO;
struct CORINFO_LLVM_TYPE_DEBUG_INFO;

template <typename T>
struct JitStdMallocAllocator;
struct MallocAllocator
{
    template <typename T>
    T* allocate(size_t count)
    {
        void* p = malloc(count * sizeof(T));
        if (p == nullptr)
        {
            NOMEM();
        }
        return static_cast<T*>(p);
    }

    void deallocate(void* p)
    {
        free(p);
    }

    template <typename U>
    struct rebind
    {
        typedef struct JitStdMallocAllocator<U> allocator;
    };
};

template <typename T>
struct JitStdMallocAllocator
{
    MallocAllocator m_alloc;
    JitStdMallocAllocator(MallocAllocator alloc) : m_alloc(alloc) {}

    T* allocate(size_t count)
    {
        return m_alloc.allocate<T>(count);
    }

    void deallocate(void* p, size_t size)
    {
        m_alloc.deallocate(p);
    }
};

template <typename T>
inline ArrayRef<T> AsRef(ArrayStack<T>& stack)
{
    return stack.Empty() ? ArrayRef<T>() : ArrayRef<T>(&stack.BottomRef(0), static_cast<size_t>(stack.Height()));
}

template <typename T>
inline ArrayRef<T> AsRef(const jitstd::vector<T>& vec)
{
    return vec.empty() ? ArrayRef<T>() : ArrayRef<T>(&vec[0], vec.size());
}

// LLVM 23 made getTerminator() assume a terminated block.
inline Instruction* getTerminatorOrNull(llvm::BasicBlock* block)
{
#if LLVM_VERSION_MAJOR >= 23
    return block->getTerminatorOrNull();
#else
    return block->getTerminator();
#endif
}

enum HelperFuncInfoFlags
{
    HFIF_NONE = 0,
    HFIF_SS_ARG = 1, // The helper has shadow stack arg.
    HFIF_VAR_ARG = 1 << 1, // The helper has a variable number of args and must be treated specially.
    HFIF_NO_RPI_OR_GC = 1 << 2, // The helper will not call (back) into managed code or trigger GC.
    HFIF_THROW_OR_NO_RPI_OR_GC = 1 << 3, // The helper either throws or does not call into managed code / trigger GC.
    HFIF_NO_VIRTUAL_UNWIND = 1 << 4, // The helper will not throw or invoke stack trace collection logic.
};

struct HelperFuncInfo
{
    static const int MAX_SIG_ARG_COUNT = 4;

    INDEBUG(unsigned char Func);
    unsigned char SigReturnType;
    unsigned char SigArgTypes[MAX_SIG_ARG_COUNT + 1];
    unsigned char Flags;

    bool IsInitialized() const
    {
        return SigReturnType != CORINFO_TYPE_UNDEF;
    }

    bool HasFlag(HelperFuncInfoFlags flags) const
    {
        return (Flags & flags) == flags;
    }

    CorInfoType GetSigReturnType() const;
    CORINFO_CLASS_HANDLE GetSigReturnClass(Compiler* compiler) const;
    CorInfoType GetSigArgType(size_t index) const;
    CORINFO_CLASS_HANDLE GetSigArgClass(Compiler* compiler, size_t index) const;
    size_t GetSigArgCount(unsigned* callArgCount = nullptr) const;
};

enum class BooleanFact : unsigned char
{
    Unknown,
    False,
    True
};

enum class ValueInitOpts
{
    None,
    IncludeImplicitGcUse
};

enum class ValueInitKind
{
    None,
    Param,
    Zero,
    Uninit
};

enum CallSiteFacts
{
    CSF_NONE = 0,
    CSF_NO_THROW = 1,
    CSF_NO_VIRTUAL_UNWIND = 1 << 1,
    CSF_FUNCLET = 1 << 16,
};

//------------------------------------------------------------------------
// FirstNonPhiNode: The first node of a block's range after its PHI
// definitions, ignoring IL offset nodes among them.
//
inline GenTree* FirstNonPhiNode(LIR::Range& range)
{
    for (GenTree* node : range)
    {
        if (!node->IsPhiNode() && !node->OperIs(GT_IL_OFFSET))
        {
            return node;
        }
    }

    return nullptr;
}

//------------------------------------------------------------------------
// FirstNonPhiOrCatchArgNode: The first node of a block's range after its
// PHI definitions and catch argument (and its store), ignoring IL offset
// nodes among them.
//
inline GenTree* FirstNonPhiOrCatchArgNode(LIR::Range& range)
{
    for (GenTree* node : range)
    {
        bool isCatchArg = node->OperIs(GT_CATCH_ARG) ||
                          (node->OperIs(GT_STORE_LCL_VAR) && node->gtGetOp1()->OperIs(GT_CATCH_ARG));
        if (!node->IsPhiNode() && !isCatchArg && !node->OperIs(GT_IL_OFFSET))
        {
            return node;
        }
    }

    return nullptr;
}

inline CallSiteFacts& operator |=(CallSiteFacts& a, CallSiteFacts b)
{
    return a = static_cast<CallSiteFacts>(static_cast<int>(a) | static_cast<int>(b));
}

enum NodeOptimizationRequirement
{
    NOR_NONE = 0,
    NOR_SHADOW_TAILCALL = 1
};

inline NodeOptimizationRequirement& operator |=(NodeOptimizationRequirement& a, NodeOptimizationRequirement b)
{
    return a = static_cast<NodeOptimizationRequirement>(static_cast<int>(a) | static_cast<int>(b));
}

inline NodeOptimizationRequirement& operator &=(NodeOptimizationRequirement& a, NodeOptimizationRequirement b)
{
    return a = static_cast<NodeOptimizationRequirement>(static_cast<int>(a) & static_cast<int>(b));
}

inline NodeOptimizationRequirement operator ~(NodeOptimizationRequirement a)
{
    return static_cast<NodeOptimizationRequirement>(~static_cast<int>(a));
}

struct ThrowHelperKey
{
    unsigned ThrowIndex;
    CorInfoHelpFunc HelperFunc;

    static unsigned GetHashCode(ThrowHelperKey key)
    {
        return key.ThrowIndex + static_cast<unsigned>(key.HelperFunc);
    }

    static bool Equals(ThrowHelperKey keyOne, ThrowHelperKey keyTwo)
    {
        return (keyOne.ThrowIndex == keyTwo.ThrowIndex) && (keyOne.HelperFunc == keyTwo.HelperFunc);
    }
};

struct ThrowHelperCode
{
    llvm::BasicBlock* LlvmBlock;
#ifdef DEBUG
    bool ShadowTailCalledThrowHelper;
#endif // DEBUG
};

struct PhiPair
{
    GenTreeLclVar* StoreNode;
    llvm::PHINode* LlvmPhiNode;
};

struct LlvmBlockRange;
struct EHRegionInfo;
struct FunctionInfo;
struct InlineeDebugInfo;
struct InlineInfo;

// A local of an inlined method that has a temporary in the root: the IL variable number is that of the inlinee.
struct InlineeLocalInfo
{
    InlineContext* Context;
    unsigned VarNum;
    unsigned LclNum; // BAD_VAR_NUM for a constant parameter, which has no local.
    bool IsParameter;
    int64_t Constant;
};

// A parameter of an inlined method that the inliner replaced by a constant.
struct InlineeConstantParameter
{
    llvm::DILocalVariable* Variable;
    InlineContext* Context;
    int64_t Constant;
};

class TypeDebugInfoModule;
// The regions of memory that LLVM is told apart by type-based alias metadata. Two accesses tagged with different
// regions never alias. Only accesses whose region is known are tagged, the rest may alias anything.
enum class LlvmMemoryRegion : uint8_t
{
    Heap,        // Memory managed code reaches through a pointer: objects, statics, and the frame of an address-exposed local
    Shadow,      // The slot of a local on the shadow frame whose address is never taken
    RuntimeData, // Runtime state that managed code does not reach through a pointer: the stack limit, the exception flag
    GcTable,     // The globals the write barrier reads: the heap bounds and the card, bundle and write watch tables
    GcCard,      // The card, card bundle and write watch table bytes
    Count
};

llvm::MDNode* GetMemoryRegionTag(llvm::LLVMContext& context, LlvmMemoryRegion region);

class SingleThreadedCompilationContext
{
public:
    CorInfoLlvmSingleThreadedCompilationContextFlags Flags;
    LLVMContext Context;
    Module Module;
    // The parsed intrinsic recipes (see llvmrecipes.h) by the address of their IR. They belong to the context.
    llvm::DenseMap<const char*, std::unique_ptr<llvm::Module>> IntrinsicRecipes;
    JitHashTable<CORINFO_CLASS_HANDLE, JitPtrKeyFuncs<CORINFO_CLASS_STRUCT_>, Type*, MallocAllocator> LlvmStructTypesMap = {{}};
    JitHashTable<CORINFO_CLASS_HANDLE, JitPtrKeyFuncs<CORINFO_CLASS_STRUCT_>, StructDesc*, MallocAllocator> StructDescMap = {{}};
    llvm::DenseMap<llvm::Value*, unsigned> CompactAllocationSizes;
    TypeDebugInfoModule* DebugTypes = nullptr;
    bool ImplicitChecks = false;
    bool NativeGcMaps = false;
    // The shadow stack of each thread ends in a no-access page, and the runtime reports a fault in it as a stack
    // overflow (see "Thread::InitializeShadowStack" and "IsStackFault"), so small frames need no explicit check.
    bool ShadowStackGuardPage = false;
    // Move the initialization of shadow frames from the prolog to the paths that use them.
    bool ShrinkWrapShadowFrame = true;
    // Poll on entry to recursive methods only on the paths that call.
    bool SinkEntryGcPoll = true;
    // Test the trap flag before calling the GC poll helper on entry to recursive methods, like loops do.
    bool GuardGcPolls = false;
    // Check the shadow stack only on the paths that pass it on, see "sinkShadowStackOverflowCheck".
    bool SinkShadowStackCheck = true;
    // The CPU and the features that all of the functions are compiled for. Empty for the target's default.
    std::string TargetCpu;
    std::string TargetFeatures;
    // The module is linked into an executable, together with the runtime that defines the thread locals it uses.
    bool Executable = false;

    SingleThreadedCompilationContext(CorInfoLlvmSingleThreadedCompilationContextFlags flags, StringRef name)
        : Flags(flags)
        , Module(name, Context)
    {
    }

    // NAOT-LLVM: the struct descriptors are owned by the context.
    ~SingleThreadedCompilationContext();

    static CORINFO_LLVM_DEBUG_TYPE_HANDLE EmitDebugTypeInfo(SingleThreadedCompilationContext* context, CORINFO_LLVM_TYPE_DEBUG_INFO* pInfo);
    static CORINFO_LLVM_DEBUG_METHOD_DECL_HANDLE EmitDebugMethodDecl(SingleThreadedCompilationContext* context, CORINFO_LLVM_METHOD_DECL_DEBUG_INFO* pInfo);
    TypeDebugInfoModule* GetDebugTypes();
    void FinishDebugInfo();
    static void EmitObjectDebugInfo(llvm::Module& module, StringRef fileName);
    void InlineRuntimeHelpers();
    void AlignTightLoops();
};

class Llvm
{
private:
    static const unsigned SHADOW_STACK_ARG_INDEX = 0;
    static const unsigned ORIGINAL_SHADOW_STACK_ARG_INDEX = 1;
    static const unsigned MIN_HEAP_OBJ_SIZE = TARGET_POINTER_SIZE * 2;

    void* const m_pEECorInfo; // TODO-LLVM: workaround for not changing the JIT/EE interface. Remove once these are JIT-EE methods. See issue #397.
    SingleThreadedCompilationContext* const m_context;
    Compiler* const _compiler;
    Compiler::Info* const m_info;
    GCInfo* _gcInfo = nullptr;
    CorInfoLlvmVirtualUnwindModel m_virtualUnwindModel;

    // Used by all of lowering, allocator and codegen.
    BasicBlock* m_currentBlock = nullptr;

    // Lowering members.
    LIR::Range* m_currentRange = nullptr;
    SideEffectSet m_scratchSideEffects; // Used for IsInvariantInRange.

    // Optimization facts provided by lowering.
    BooleanFact m_anyVirtuallyUnwindableCalleesViaLowering = BooleanFact::Unknown;
    bool m_anyReturnsViaLowering = false;

    // Set by "InsertEntryGcPoll" for codegen: this method calls but does not poll on entry.
    bool m_disableTailCalls = false;

    // Shared between virtual unwind frame insertion and LSSA.
    unsigned m_initialUnwindIndex = UNWIND_INDEX_NONE;
    CORINFO_GENERIC_HANDLE m_ehInfoSymbol = nullptr;

    // Shared between unwind index insertion and EH codegen.
    ArrayStack<unsigned>* m_unwindIndexMap = nullptr;
    BitVec m_blocksInFilters = BitVecOps::UninitVal();

    // Shared between LSSA and codegen.
    bool m_anyAddressExposedOrPinnedShadowLocals = false;
    GenTree* m_prologEnd = nullptr; // First 'user' node after the prolog.
    unsigned m_shadowFrameAlignment = TARGET_POINTER_SIZE;
    GenTree* m_reversePInvokeShadowStackDef = nullptr; // Defines the shadow stack from the reverse P/Invoke helper.
    unsigned* m_asyncResumeCallSiteIndices = nullptr; // Indexed by the async state number.

    // Codegen members.
    llvm::IRBuilder<> _builder;
    JitHashTable<GenTree*, JitPtrKeyFuncs<GenTree>, Value*> _sdsuMap;
    JitHashTable<SSAName, SSAName, Value*> _localsMap;
    JitHashTable<ThrowHelperKey, ThrowHelperKey, ThrowHelperCode> m_throwHelperBlocksMap;
    JitHashTable<GenTree*, JitPtrKeyFuncs<GenTree>, bool> m_hostImportCalls; // Calls to imports the host may not provide.
    JitHashTable<GenTree*, JitPtrKeyFuncs<GenTree>, bool> m_arrayLengthLoads; // Loads of an array or string length.
    JitHashTable<GenTree*, JitPtrKeyFuncs<GenTree>, LlvmMemoryRegion> m_indirRegions; // Known regions of indirections.
    jitstd::vector<PhiPair> m_phiPairs;
    jitstd::vector<std::pair<llvm::CallInst*, llvm::BasicBlock*>> m_tailCalls;
    FunctionInfo* m_functions;

    CorInfoLlvmEHModel m_ehModel;
    EHRegionInfo* m_EHRegionsInfo;
    Value* m_exceptionThrownAddressValue = nullptr;
    Value* m_asyncContinuationAddressValue = nullptr;
    Value** m_asyncResumeInfoValues = nullptr; // Indexed by the async state number.
    Value* m_lastAsyncCallContinuationValue = nullptr; // Returned by the last async call in the current block.

    // Codegen emit context.
    unsigned m_currentLlvmFunctionIndex = ROOT_FUNC_IDX;
    unsigned m_currentProtectedRegionIndex = EHblkDsc::NO_ENCLOSING_INDEX;
    unsigned m_currentHandlerIndex = EHblkDsc::NO_ENCLOSING_INDEX;
    LlvmBlockRange* m_currentLlvmBlocks = nullptr;

    // DWARF debug info.
    llvm::DIBuilder* m_diBuilder = nullptr;
    llvm::DISubprogram* m_diFunction = nullptr;
    llvm::DISubprogram** m_diFunctions = nullptr; // Indexed by funcIdx; "m_diFunctions[ROOT_FUNC_IDX] == m_diFunction".
    JitHashTable<unsigned, JitSmallPrimitiveKeyFuncs<unsigned>, llvm::DILocalVariable*> m_debugVariablesMap;
    using InlineeDebugInfoMap = JitHashTable<InlineContext*, JitPtrKeyFuncs<InlineContext>, InlineeDebugInfo*>;
    InlineeDebugInfoMap* m_inlineeDebugInfoMap = nullptr;
    ArrayStack<InlineeLocalInfo>* m_inlineeLocals = nullptr; // Recorded by the inliner, see "RecordInlineeLocals".
    using InlineeLocalContextMap = JitHashTable<unsigned, JitSmallPrimitiveKeyFuncs<unsigned>, InlineContext*>;
    InlineeLocalContextMap* m_inlineeLocalContextMap = nullptr; // Root local number -> the inline context of the local.
    ArrayStack<InlineeConstantParameter>* m_inlineeConstantParameters = nullptr;
    unsigned m_lineNumberCount;
    CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* m_lineNumbers;
    llvm::DIFile** m_diFiles = nullptr; // Indexed by "CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO::DocumentIndex".

    unsigned _shadowStackLocalsSize = 0;
    unsigned m_shadowStackSsaNum = SsaConfig::RESERVED_SSA_NUM;
    unsigned m_shadowStackLclNum = BAD_VAR_NUM;
    unsigned m_sparseVirtualUnwindFrameLclNum = BAD_VAR_NUM;
    unsigned m_preciseVirtualUnwindFrameLclNum = BAD_VAR_NUM;
    unsigned m_physicalFrameWords = 0; // GC prefix plus the precise unwind token, if eligible.
    char* m_nativeRoots = nullptr; // One kind per Win64 local word, including explicit pins.
    bool m_preciseVirtualUnwindFrameHasCallSite = false;
    unsigned _llvmArgCount = 0;

#ifdef DEBUG
    JitHashTable<GenTree*, JitPtrKeyFuncs<GenTree>, NodeOptimizationRequirement> m_optimizationRequirements;
#endif // DEBUG

    // ================================================================================================================
    // |                                                   General                                                    |
    // ================================================================================================================

public:
    Llvm(Compiler* compiler);

    int CompactOptions() const
    {
        const auto& triple = m_context->Module.getTargetTriple();
        return triple.isOSWindows() && triple.getArch() == llvm::Triple::x86_64 ? JitConfig.JitLlvmCompact() : 0;
    }

    static void ConfigureDiagnosticOutput();
    bool EnableVerboseDump();

    var_types GetArgTypeForStruct(CORINFO_CLASS_HANDLE structHnd, CorInfoCallConvExtension callConv, structPassingKind* pPassKind);
    var_types GetReturnTypeForStruct(CORINFO_CLASS_HANDLE structHnd, CorInfoCallConvExtension callConv, structPassingKind* pPassKind);

private:
    LIR::Range& CurrentRange()
    {
        return *m_currentRange;
    }
    BasicBlock* CurrentBlock() const
    {
        return m_currentBlock;
    }

    GCInfo* getGCInfo();

    bool callHasShadowStackArg(const GenTreeCall* call) const;
    bool helperCallHasShadowStackArg(CorInfoHelpFunc helperFunc) const;
    bool callHasManagedCallingConvention(const GenTreeCall* call) const;
    bool helperCallHasManagedCallingConvention(CorInfoHelpFunc helperFunc) const;
    bool helperCallMayPhysicallyThrow(CorInfoHelpFunc helperFunc) const;
    bool helperCallMayVirtuallyUnwind(CorInfoHelpFunc helperFunc) const;

    static const HelperFuncInfo& getHelperFuncInfo(CorInfoHelpFunc helperFunc);

    CorInfoType getLlvmArgTypeForArg(CorInfoType argSigType, CORINFO_CLASS_HANDLE argSigClass,
                                     bool* pIsByRef = nullptr, CorInfoCallConvExtension convention = CorInfoCallConvExtension::Managed);
    CorInfoType getLlvmReturnType(CorInfoType sigRetType, CORINFO_CLASS_HANDLE sigRetClass,
                                  bool* pIsByRef = nullptr, CorInfoCallConvExtension convention = CorInfoCallConvExtension::Managed);

    static CorInfoType toCorInfoType(var_types varType);
    static CorInfoType getLlvmArgTypeForCallArg(CallArg* arg);

    CORINFO_GENERIC_HANDLE getSymbolHandleForHelperFunc(CorInfoHelpFunc helperFunc);
    CORINFO_GENERIC_HANDLE getSymbolHandleForClassToken(mdToken token);

    // Raw Jit-EE interface functions.
    //
    const char* GetMangledMethodName(CORINFO_METHOD_HANDLE methodHandle);
    const char* GetMangledSymbolName(void* symbol);
    const char* GetMangledFilterFuncletName(unsigned index);
    bool GetSignatureForMethodSymbol(CORINFO_GENERIC_HANDLE symbolHandle, CORINFO_SIG_INFO* pSig,
                                     CorInfoCallConvExtension* convention);
    void AddCodeReloc(void* handle);
    int GetSymbolOffset(void* handle);
    int GetCompactAllocationSize(void* handle);
    static bool isVectorCall(CorInfoCallConvExtension convention)
    {
        return convention == static_cast<CorInfoCallConvExtension>(CORINFO_LLVM_VECTORCALL);
    }
    struct NativeCallInfo
    {
        int fixedCount = -1;
        int isDllImport = 0;
    };
    NativeCallInfo getNativeCallInfo(GenTreeCall* call);
    CorInfoType GetStructAbiType(CORINFO_CLASS_HANDLE structHandle, CorInfoLlvmStructUse use,
                                  CorInfoType* fields = nullptr);
    Type* getLlvmAbiType(CorInfoType type, CORINFO_CLASS_HANDLE cls, bool vectorCall = false, bool isReturn = false);
    void GetTypeDescriptor(CORINFO_CLASS_HANDLE typeHandle, TypeDescriptor* pTypeDescriptor);
    const char* GetAlternativeFunctionName(int* isExported);
    bool GetExternalMethodAddress(CORINFO_METHOD_HANDLE methodHandle, CORINFO_CONST_LOOKUP* pLookup);
    void GetDebugInfoForCurrentMethod(CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo);
    void GetDebugInfoForInlinee(CORINFO_METHOD_HANDLE inlineeHandle, CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo);
    SingleThreadedCompilationContext* GetSingleThreadedCompilationContext();
    CorInfoLlvmEHModel GetExceptionHandlingModel();
    CORINFO_GENERIC_HANDLE GetExceptionThrownVariable();
    CorInfoLlvmVirtualUnwindModel GetVirtualUnwindModel();
    CORINFO_GENERIC_HANDLE GetSparseVirtualUnwindInfo(CORINFO_LLVM_EH_CLAUSE* pClauses, int count);
    CORINFO_GENERIC_HANDLE GetPreciseVirtualUnwindInfo(
        unsigned* pAbsoluteValue, unsigned shadowFrameSize, CORINFO_LLVM_EH_CLAUSE* pClauses, int clauseCount, const uint8_t* gcMap);
    bool IsVirtualUnwindFrameVisible();
    bool IsStackTraceCallSiteTrackingEnabled();
    unsigned GetStackTraceCallSiteIndex(unsigned ilOffset);
    CORINFO_GENERIC_HANDLE GetStackTraceIpForCallSite(unsigned callSiteIndex, unsigned* pOffset);
    void GetJitTestInfo(CorInfoLlvmJitTestKind kind, CORINFO_LLVM_JIT_TEST_INFO* pInfo);

    void ImposeOptimizationRequirement(GenTree* node, NodeOptimizationRequirement requirement);
    void SatisfyOptimizationRequirement(GenTree* node, NodeOptimizationRequirement requirement);
    void VerifyAllOptimizationRequirementsSatisfied();

    // ================================================================================================================
    // |                                                 Type system                                                  |
    // ================================================================================================================

private:
    StructDesc* getStructDesc(CORINFO_CLASS_HANDLE structHandle);

    Type* getLlvmTypeForStruct(ClassLayout* classLayout);
    Type* getLlvmTypeForStruct(CORINFO_CLASS_HANDLE structHandle);
    Type* getLlvmTypeForVarType(var_types type);
    Type* getLlvmTypeForLclVar(LclVarDsc* varDsc);
    Type* getLlvmTypeForCorInfoType(CorInfoType corInfoType, CORINFO_CLASS_HANDLE classHnd);

    unsigned getElementSize(CORINFO_CLASS_HANDLE fieldClassHandle, CorInfoType corInfoType);
    void addPaddingFields(unsigned paddingSize, ArrayStack<Type*>& llvmFields);

    Type* getPtrLlvmType();
    Type* getIntPtrLlvmType();

    // ================================================================================================================
    // |                                                   Lowering                                                   |
    // ================================================================================================================

public:
    void AddUnhandledExceptionHandler();
    bool NeedsSingleEntryTryRegions() const;
    void RecordInlineeLocals(InlineInfo* inlineInfo);
    void MarkLoopsForGcPolls();
    bool isBoundedLoopWithoutCalls(FlowGraphNaturalLoop* loop, FlowGraphDominatorTree* domTree);
    void InsertEntryGcPoll();
    BasicBlock* getEntryGcPollBlock(ArrayStack<BasicBlock*>& callBlocks);
    void Lower();

private:
    void initializeFunclets();
    void initializeLlvmArgInfo();

    void lowerBlocks();
    void lowerBlock(BasicBlock* block);
    void lowerRange(BasicBlock* block, LIR::Range& range);
    void lowerNode(GenTree* node);
    void lowerLocal(GenTreeLclVarCommon* node);
    void lowerStoreLcl(GenTreeLclVarCommon* storeLclNode);
    void lowerFieldOfDependentlyPromotedStruct(GenTree* node);
    void lowerCall(GenTreeCall* callNode);
    bool tryUnrollSpanHelper(GenTreeCall* callNode);
    void lowerRethrow(GenTreeCall* callNode);
    void lowerIndir(GenTreeIndir* indirNode);
    void lowerIndirAlignment(GenTreeIndir* indir);
    void lowerStoreBlk(GenTreeBlk* storeBlkNode);
    void lowerArrLength(GenTreeArrCommon* node);
    void lowerReturn(GenTreeUnOp* retNode);
    void lowerReturnSuspend(GenTreeUnOp* retNode);

    void lowerVirtualStubCall(GenTreeCall* callNode);
    void insertNullCheckForCall(GenTreeCall* callNode);
    void lowerDelegateInvoke(GenTreeCall* callNode);
    void lowerUnmanagedCall(GenTreeCall* callNode);
    void lowerCallToShadowStack(GenTreeCall* callNode);
    void lowerCallReturn(GenTreeCall* callNode);
    bool hasCalleeReturnType(GenTreeCall* callNode, CorInfoType* pRetType);

    void lowerAddressToAddressMode(GenTreeIndir* indir);
    bool isAddressInBounds(GenTree* addr, FieldSeq* fieldSeq, target_size_t offset);
    unsigned getObjectSizeBound(GenTree* obj);

    GenTree* normalizeStructUse(LIR::Use& use, ClassLayout* layout);

    unsigned representAsLclVar(LIR::Use& use);
    GenTreeAddrMode* createAddrModeNode(GenTree* base, unsigned offset);

    void lowerCollectOptimizationFacts(GenTree* node);

    bool isInvariantInRange(GenTree* node, GenTree* endExclusive);

    void lowerDissolveDependentlyPromotedLocals();
    void dissolvePromotedLocal(unsigned lclNum);

    bool isFirstBlockCanonical();
    GenTree* lowerAndInsertIntoFirstBlock(LIR::Range&& range, GenTree* insertAfter = nullptr);

public:
    PhaseStatus AddVirtualUnwindFrame();

private:
    static const unsigned SPARSE_VIRTUAL_UNWIND_FRAME_SIZE = 3 * TARGET_POINTER_SIZE;
    static const unsigned SPARSE_VIRTUAL_UNWIND_FRAME_UNWIND_INDEX_OFFSET = 2 * TARGET_POINTER_SIZE;
    static const unsigned UNWIND_INDEX_NONE = -1;
    static const unsigned UNWIND_INDEX_NOT_IN_TRY = 0;
    static const unsigned UNWIND_INDEX_NOT_IN_TRY_CATCH = 1;
    static const unsigned UNWIND_INDEX_BASE = 2;

    bool computeVirtualUnwindabilityFact();
    bool addTentativePreciseVirtualUnwindFrame();
    bool addConcretePreciseVirtualUnwindFrame(unsigned computedShadowFrameSize);
    void initializePreciseVirtualUnwindFrame(const uint8_t* gcMap);
    bool addVirtualUnwindFrameForExceptionHandling();
    void computeBlocksInFilters();
    ArrayStack<unsigned>* computeUnwindIndexMap();
    void computeExceptionHandlingInfo(ArrayStack<CORINFO_LLVM_EH_CLAUSE>& clauses);

    bool mayPhysicallyThrow(GenTree* node);
    bool mayVirtuallyUnwind(GenTree* node);
    bool isBlockInFilter(BasicBlock* block) const;

#ifdef DEBUG
    void printUnwindIndex(ArrayStack<unsigned>* indexMap, unsigned index);
#endif // DEBUG

    // ================================================================================================================
    // |                                           Shadow stack allocation                                            |
    // ================================================================================================================
public:
    void Allocate();

private:
    friend class ShadowStackAllocator;

    ValueInitKind getInitKindForLocal(unsigned lclNum, ValueInitOpts opts = ValueInitOpts::None) const;
#ifdef DEBUG
    void displayInitKindForLocal(unsigned lclNum, ValueInitKind initKind);
#endif // DEBUG

    unsigned getShadowFrameSize(unsigned funcIdx) const;
    unsigned getCalleeShadowStackOffset(unsigned funcIdx, bool isTailCall) const;
    bool canEmitCallAsShadowTailCall(bool callIsInTry,
                                     bool callIsInFilter,
                                     GenTreeCall* call DEBUGARG(const char** pReasonWhyNot = nullptr)) const;
    bool isPotentialGcSafePoint(GenTree* node) const;
    bool isShadowFrameLocal(LclVarDsc* varDsc) const;

    // ================================================================================================================
    // |                                                   Codegen                                                    |
    // ================================================================================================================

public:
    void Compile();

private:
    static const unsigned ROOT_FUNC_IDX = 0;

    void initializeFunctions();
    void annotateFunctions();
    void generateEarlyProlog();
    void initializeLocals();
    AllocaInst* createLocalAlloca(LclVarDsc* varDsc, Type* llvmType);
    void initializeBlocks();
    void generateLateProlog();
    void convertShadowStackCheckToProbe();
    void emitShadowStackOverflowCheck(Value* shadowStack, unsigned alignment, bool mayStartAboveLimit);
    void generateUnwindBlocks();
    void generateBlocks();
    void generateBlock(BasicBlock* block);
    void generatePhis();
    void finalizeTailCalls();
    void generateAuxiliaryArtifacts();
    void verifyGeneratedCode();
    void displayGeneratedCode();

    Value* getGenTreeValue(GenTree* node);
    Value* consumeValue(GenTree* node, Type* targetLlvmType = nullptr);
    Value* consumeAddress(GenTree* node);
    void mapGenTreeToValue(GenTree* node, Value* nodeValue);

    void visitNode(GenTree* node);

    void buildLocalVar(GenTreeLclVar* lclVar);
    void buildStoreLocalVar(GenTreeLclVar* lclVar);
    void buildEmptyPhi(GenTreePhi* phi);
    void buildLocalField(GenTreeLclFld* lclFld);
    void buildStoreLocalField(GenTreeLclFld* lclFld);
    void buildLocalVarAddr(GenTreeLclVarCommon* lclVar);
    void buildAdd(GenTreeOp* node);
    void buildSub(GenTreeOp* node);
    void buildAddrMode(GenTreeAddrMode* addrMode);
    void buildDivMod(GenTree* node);
    void buildRotate(GenTreeOp* node);
    void buildCast(GenTreeCast* cast);
    void buildLclHeap(GenTreeUnOp* lclHeap);
    void emitNativeStackOverflowCheck(Value* sizeValue);
    void emitNativeFrameOverflowCheck();
    bool isShadowFrameProbedByGuardPage();
    void elideShadowStackOverflowCheck();
    static bool mayStayInMemory(llvm::AllocaInst* allocaInst);
    void emitStackOverflowFailFast(Value* isOverflowValue);
    void buildCmp(GenTreeOp* node);
    void buildCnsDouble(GenTreeDblCon* node);
    void buildIntegralConst(GenTreeIntConCommon* node);
    void buildPhysReg(GenTreePhysReg* physReg);
    template <typename T>
    void annotateNativeSignature(T* llvmFunctionOrCall, GenTreeCall* call, CORINFO_SIG_INFO* declaration = nullptr,
                                 CorInfoCallConvExtension convention = CorInfoCallConvExtension::Managed);
    Value* reinterpretStructValue(Value* value, Type* targetType);
    Value* copyNativeStructArg(Value* address, CORINFO_CLASS_HANDLE structHnd);
    void buildCall(GenTreeCall* node);
    bool canEmitMustTail(GenTreeCall* call, FunctionType* calleeType);
    void buildInd(GenTreeIndir* indNode);
    void buildBlk(GenTreeBlk* blkNode);
    void buildStoreInd(GenTreeStoreInd* storeIndOp);
    void buildStoreBlk(GenTreeBlk* blockOp);
    void buildUnaryOperation(GenTree* node);
    void buildBinaryOperation(GenTree* node);
    void buildShift(GenTreeOp* node);
    void buildIntrinsic(GenTreeIntrinsic* intrinsicNode);
    void buildAtomicOp(GenTreeIndir* atomicOpNode);
    void buildCmpXchg(GenTreeCmpXchg* cmpXchgNode);
    void buildMemoryBarrier(GenTree* node);
    void buildCatchArg(GenTree* catchArg);
    void buildReturn(GenTree* node);
    void buildReturnSuspend(GenTreeUnOp* node);
    void buildAsyncContinuation(GenTree* node);
    void buildAsyncResumeInfo(GenTreeVal* node);
    void buildJTrue(GenTree* node);
    llvm::MDNode* getCondBranchWeights(BasicBlock* block);
    llvm::MDNode* getSwitchWeights(BBswtDesc* switchDesc);
    void buildSwitch(GenTreeUnOp* switchNode);
    void buildNullCheck(GenTreeIndir* nullCheckNode);
    void buildBoundsCheck(GenTreeBoundsChk* boundsCheck);
    void buildCkFinite(GenTreeUnOp* ckNode);
    void buildKeepAlive(GenTreeUnOp* keepAliveNode);
    void buildILOffset(GenTreeILOffset* ilOffsetNode);

    void buildCatchRet(BasicBlock* block);
    void buildCallFinally(BasicBlock* block);

    void setSimdAccessAlignment(Value* loadOrStore);
    Value* emitIndirAccess(GenTreeIndir* indir, Type* llvmType, Value* addrValue, Value* dataValue = nullptr);
    Instruction* emitIndirLoadOrStore(
        GenTreeIndir* indir, Type* llvmType, Value* addrValue, Value* dataValue, bool isUnaligned, bool isAtomic);
    bool isIndirAddressAligned(GenTreeIndir* indir);
    void annotateIndirLoad(GenTreeIndir* indir, Instruction* load);
    void setIndirRegion(GenTreeIndir* indir, Instruction* access);
    void setRegion(Instruction* access, LlvmMemoryRegion region);
    bool isGcPollTrapLoad(GenTreeIndir* indir);
    void emitVolatileBlockFence(bool isLoad);
    bool orderedVolatileAccesses() const;
    bool isWasm() const
    {
        return m_context->Module.getTargetTriple().isWasm();
    }
    bool isI386() const
    {
        return m_context->Module.getTargetTriple().getArch() == llvm::Triple::x86;
    }
    llvm::Align getAddressAlignment(GenTree* addr);
    void setLocalFieldAccessAlignment(Value* lclAddrValue, unsigned lclOffs, Instruction* loadOrStore);
#ifdef FEATURE_SIMD
    void buildCnsVec(GenTreeVecCon* node);
#endif // FEATURE_SIMD
#ifdef FEATURE_HW_INTRINSICS
    void buildHWIntrinsic(GenTreeHWIntrinsic* node);
    Value* tryBuildPlatformIntrinsic(StringRef name, ArrayRef<Value*> args);
    llvm::FixedVectorType* getLlvmVectorType(var_types simdBaseType);
    Value* consumeSimdOperand(GenTree* operand, var_types simdBaseType);
    Value* consumeSimdScalarOperand(GenTree* operand, var_types simdBaseType);
    Value* buildSimdCompare(NamedIntrinsic id, var_types simdBaseType, Value* op1Value, Value* op2Value);
    Value* buildSimdAllLanes(Value* maskValue, bool any);
    Value* buildSimdHalf(Value* vectorValue, bool upper);
    Value* buildSimdWiden(Value* vectorValue, bool upper, bool isSigned);
    Value* buildSimdConcatWithZero(Value* halfValue);
    Value* buildSimdByteShuffle(GenTree* indicesNode, Value* lowerValue, Value* upperValue);
    void buildSimdResize(GenTreeHWIntrinsic* node);
    Value* buildSimdResize(Value* vectorValue, unsigned resultSize);
    Value* consumeSimdAddress(GenTreeHWIntrinsic* node, unsigned index);

public:
    bool IsWasmTarget() const
    {
        return isWasm();
    }
    bool IsWideVector(CORINFO_CLASS_HANDLE cls, unsigned size) const
    {
        if (((size != 32) && (size != 64)) || !m_context->Module.getTargetTriple().isX86() ||
            !m_info->compCompHnd->isIntrinsicType(cls))
            return false;

        const char* ns;
        const char* name = m_info->compCompHnd->getClassNameFromMetadata(cls, &ns);
        // Vector<T> declares only 128 bits of fields even when ILC widens its
        // layout. Field promotion would discard the upper lanes during copies.
        if ((strcmp(ns, "System.Numerics") == 0) && (strcmp(name, "Vector`1") == 0))
            return true;

        return (strcmp(ns, "System.Runtime.Intrinsics") == 0) &&
               (strcmp(name, (size == 32) ? "Vector256`1" : "Vector512`1") == 0);
    }
    bool SupportsNativeVector128() const;
    bool SupportsVectorFmaEstimate() const;
    bool UsesConsoleWordShuffle() const;
    bool PrefersScalarVectorFallback() const;
    bool IsHWIntrinsicSupported(NamedIntrinsic intrinsic, var_types simdBaseType) const;

private:
#endif // FEATURE_HW_INTRINSICS

    Value* consumeAddressAndEmitNullCheck(GenTreeIndir* indir);
    void emitNullCheckForAddress(GenTree* addr, Value* addrValue DEBUGARG(GenTree* indir));
    GenTree* getNullCheckBase(GenTree* addr);
    bool isAddressNullOrValid(GenTree* addr);
    void emitAlignmentCheckForAddress(GenTree* addr, Value* addrValue, unsigned alignment DEBUGARG(GenTree* indir));
    Value* emitAtomicForAddress(GenTree*                             addr,
                                Value*                               addrValue,
                                unsigned                             size,
                                llvm::function_ref<Value*(llvm::Align)> emitAtomic DEBUGARG(GenTree* node));
    bool atomicsAcceptMisalignedAddresses() const;
    bool isAddressAligned(GenTree* addr, unsigned alignment);

    Value* consumeInitVal(GenTree* initVal, uint8_t* pValue);
    void consumeInitValAndEmitInitBlk(
        GenTree* initVal, Value* addrValue, ClassLayout* layout, llvm::Align alignment, bool isVolatile = false);
    void storeObjAtAddress(
        Value* baseAddress, Value* data, ClassLayout* layout, llvm::Align alignment, bool isVolatile = false);
    void emitMemSet(Value* addr, uint8_t value, unsigned size, llvm::Align alignment, bool isVolatile = false);

    void emitJumpToThrowHelper(Value* jumpCondValue, CorInfoHelpFunc helperFunc DEBUGARG(GenTree* nodeThrowing));
    bool tryEmitFaultingLoad(GenTreeIndir* indir);
    Value* emitFaultingInstruction(GenTree* node, Type* resultType, ArrayRef<Value*> args, StringRef instruction,
                                   StringRef constraints, CorInfoHelpFunc helper, Value* divisorForZeroCheck = nullptr);
    Value* emitCheckedArithmeticOperation(
        llvm::Intrinsic::ID intrinsicId, Value* op1Value, Value* op2Value DEBUGARG(GenTree* opNode));

    llvm::CallBase* emitGcStressCall(GenTreeCall* call, llvm::CallBase* callValue);
    llvm::CallBase* emitHelperCall(
        CorInfoHelpFunc helperFunc, ArrayRef<Value*> sigArgs = {} DEBUGARG(bool* pIsShadowTailCall = nullptr));
    bool canEmitHelperCallAsShadowTailCall(CorInfoHelpFunc helperFunc);
    llvm::CallBase* emitCallOrInvoke(llvm::FunctionCallee callee, ArrayRef<Value*> args, CallSiteFacts facts);

    FunctionType* createFunctionType();
    llvm::FunctionCallee consumeCallTarget(GenTreeCall* call);
    FunctionType* createFunctionTypeForSignature(CORINFO_SIG_INFO* pSig, CorInfoCallConvExtension convention);
    FunctionType* createFunctionTypeForCall(GenTreeCall* call, int fixedCount = -1);
    FunctionType* createFunctionTypeForHelper(CorInfoHelpFunc helperFunc);
    CallSiteFacts getCallSiteFactsForCall(GenTreeCall* call);
    CallSiteFacts getCallSiteFactsForHelper(CorInfoHelpFunc helperFunc);
    void annotateHelperFunction(CorInfoHelpFunc helperFunc, Function* llvmFunc);
    void annotateHelperCallSite(CorInfoHelpFunc helperFunc, llvm::CallBase* callValue);
    Function* getOrCreateKnownLlvmFunction(StringRef name,
        std::function<FunctionType* ()> createFunctionType,
        std::function<void(Function*)> annotateFunction = [](Function*) {},
        bool isNativeSymbol = false);

    EHRegionInfo& getEHRegionInfo(unsigned ehIndex);
    llvm::BasicBlock* getUnwindLlvmBlockForCurrentInvoke();
    void emitUnwindToOuterHandler();
    void emitUnwindToOuterHandlerFromFault();
    Function* getOrCreatePersonalityLlvmFunction(CorInfoLlvmEHModel ehModel);
    llvm::CatchPadInst* getCatchPadForHandler(unsigned hndIndex);
    llvm::BasicBlock* getOrCreateExceptionThrownReturnBlock();
    Value* getOrCreateExceptionThrownAddressValue();
    Value* getOrCreateAsyncContinuationAddressValue();

    llvm::GlobalVariable* getOrCreateDataSymbol(StringRef symbolName, bool isThreadLocal = false);
    llvm::GlobalValue* getOrCreateSymbol(CORINFO_GENERIC_HANDLE symbolHandle, bool isThreadLocal = false);

    Value* gepOrAddr(Value* addr, target_size_t offset);
    Value* gepOrAddrInBounds(Value* addr, target_size_t offset);
    llvm::Constant* getIntPtrConst(target_size_t value, Type* llvmType = nullptr);
    Value* getShadowStack();
    Value* getShadowStackForCallee(bool isTailCall = false);

    void setCurrentEmitContextForBlock(BasicBlock* block);
    void setCurrentEmitContextBlocks(LlvmBlockRange* llvmBlocks);
    void setCurrentEmitContext(unsigned funcIdx, unsigned tryIndex, unsigned hndIndex, LlvmBlockRange* llvmBlock);
    unsigned getCurrentLlvmFunctionIndex() const;
    unsigned getCurrentProtectedRegionIndex() const;
    unsigned getCurrentHandlerIndex() const;
    LlvmBlockRange* getCurrentLlvmBlocks() const;

    bool isCurrentContextInFilter() const;

    Function* getRootLlvmFunction();
    Function* getCurrentLlvmFunction();
    Function* getLlvmFunctionForIndex(unsigned funcIdx);
    FunctionInfo& getLlvmFunctionInfoForIndex(unsigned funcIdx);
    unsigned getLlvmFunctionIndexForBlock(BasicBlock* block) const;
    unsigned getLlvmFunctionIndexForProtectedRegion(unsigned tryIndex) const;
    bool isLlvmFunctionReachable(unsigned funcIdx) const;

    llvm::BasicBlock* createInlineLlvmBlock();
    LlvmBlockRange* getLlvmBlocksForBlock(BasicBlock* block);
    llvm::BasicBlock* getFirstLlvmBlockForBlock(BasicBlock* block);
    llvm::BasicBlock* getLastLlvmBlockForBlock(BasicBlock* block);
    llvm::IRBuilderBase::InsertPoint getOrCreateEarlyPrologForFunction(unsigned funcIdx);

    bool isReachable(BasicBlock* block) const;
    BasicBlock* getFirstBlockForFunction(unsigned funcIdx) const;

    Value* getLocalAddr(unsigned lclNum);
    Value* getOrCreateAllocaForLocalInFunclet(unsigned lclNum);

    void displayValue(Value* value);
    void displayValue(llvm::DbgRecord* record);

public:
    GenTree* TryImportLog2(GenTree* operand, var_types type, var_types retType);
    bool KeepIntrinsicCall(GenTreeCall* call);
    void* GetArrayInitializationData(CORINFO_FIELD_HANDLE field, unsigned size, unsigned elementSize);
    bool IsUnsupportedPInvokeCallConv(CorInfoCallConvExtension callConv) const;
    bool IsHorizon() const;
    bool MustCopyForwardedStructArg(GenTreeCall* call, LclVarDsc* varDsc, bool implicitByRef, target_ssize_t offset);
    bool IsMustTailCandidate(GenTreeCall* call);
    bool IsLlvmIntrinsic(NamedIntrinsic intrinsicName) const;

private:
    llvm::Intrinsic::ID getLlvmIntrinsic(NamedIntrinsic intrinsicName) const;

#ifdef DEBUG
    void verifyFactsCollectedAboutCalls(CallSiteFacts callSiteFacts);
#endif // DEBUG

    // ================================================================================================================
    // |                                    DWARF debug info (part of codegen)                                        |
    // ================================================================================================================

    void initializeDebugInfo();
    void initializeDebugFunclets();
    void initializeDebugVariables(CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo);
    void initializeInlineeDebugVariables();
    void declareInlineeConstantParameters();

    void declareDebugVariables();
    void declareDebugVariablesInFunclets();
    void declareDebugVariables(unsigned funcIdx, llvm::DISubprogram* diFunction);
    void assignDebugVariable(unsigned lclNum, Value* value);

    void finalizeDebugInfo();

    static CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* getLineNumberForILOffset(
        CORINFO_LLVM_LINE_NUMBER_DEBUG_INFO* lineNumbers, unsigned lineNumberCount, unsigned ilOffset);
    InlineeDebugInfo* getInlineeDebugInfo(InlineContext* inlineContext);
    llvm::DILocation* getInlineeCallSiteLocation(InlineContext* inlineContext);
    llvm::DILocation* getCallDebugLocation(GenTreeCall* call);
    llvm::DILocation* getDebugLocationForHandler(EHblkDsc* ehDsc);
    llvm::DISubprogram* getCurrentDebugFunction();
    llvm::DILocation* getDebugLocation(const DebugInfo& debugInfo);
    llvm::DILocation* getDebugLocation(
        unsigned lineNo, llvm::DISubprogram* function, llvm::DIFile* file, llvm::DILocation* inlinedAt = nullptr);
    llvm::DILocation* getDebugLocation(unsigned lineNo);
    void resetDebugLocationForFunction(unsigned funcIdx);
    llvm::DILocation* getArtificialDebugLocation();
    llvm::DILocation* getCurrentOrArtificialDebugLocation();
};
#endif /* End of _LLVM_H_ */
