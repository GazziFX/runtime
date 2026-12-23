// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "llvm.h"
#include "llvmconsole.h"
#include "phase.h"

// TODO-LLVM-Upstream: figure out how to fix these warnings in LLVM headers.
#pragma warning(push)
#pragma warning (disable : 4242)
#pragma warning (disable : 4244)
#pragma warning (disable : 4459)
#pragma warning (disable : 4267)
#include "llvm/ADT/StringSet.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/Signals.h"
#include "llvm/IR/Verifier.h"
#pragma warning(pop)
#include "llvmjitassert.h"

// PAL annotations collide with identifiers in the standard library.
#pragma push_macro("__valid")
#undef __valid
#include <mutex>
#pragma pop_macro("__valid")

void* g_callbacks[EEAI_Count];

CorInfoType HelperFuncInfo::GetSigReturnType() const
{
    return static_cast<CorInfoType>(SigReturnType);
}

CORINFO_CLASS_HANDLE HelperFuncInfo::GetSigReturnClass(Compiler* compiler) const
{
    assert(GetSigReturnType() != CORINFO_TYPE_VALUECLASS);
    return NO_CLASS_HANDLE;
}

CorInfoType HelperFuncInfo::GetSigArgType(size_t index) const
{
    CorInfoType argType = static_cast<CorInfoType>(SigArgTypes[index]);
    assert(argType != CORINFO_TYPE_UNDEF);
    return argType;
}

CORINFO_CLASS_HANDLE HelperFuncInfo::GetSigArgClass(Compiler* compiler, size_t index) const
{
    if (GetSigArgType(index) != CORINFO_TYPE_VALUECLASS)
    {
        return NO_CLASS_HANDLE;
    }

    assert(Func == CORINFO_HELP_GETREFANY);
    return compiler->impGetRefAnyClass();
}

size_t HelperFuncInfo::GetSigArgCount(unsigned* callArgCount) const
{
    if (HasFlag(HFIF_VAR_ARG))
    {
        // TODO-LLVM: it would be nice to get rid of this case once/if we integrate into
        // upstream by using distinct helpers for the two flavors of READYTORUN_DELEGATE_CTOR.
        // See issue #33.
        assert(callArgCount != nullptr);
        return *callArgCount;
    }

    size_t count = 0;
    while (SigArgTypes[count] != CORINFO_TYPE_UNDEF)
    {
        count++;
    }

    assert(count <= MAX_SIG_ARG_COUNT);
    return count;
}

bool Compiler::IsHfa(CORINFO_CLASS_HANDLE hClass) { return false; }
var_types Compiler::GetHfaType(CORINFO_CLASS_HANDLE hClass) { return TYP_UNDEF; }
unsigned Compiler::GetHfaCount(CORINFO_CLASS_HANDLE hClass) { return 0; }

//------------------------------------------------------------------------
// gtTargetToHostOrder:
//   Convert a scalar read from target memory to host byte order, in place.
//
// Parameters:
//   type  - The type of the value
//   value - Pointer to the value
//
// Notes:
//   getStaticFieldContent and getObjectContent return the target's memory,
//   so on a big-endian target the bytes of a number are reversed for the
//   host. Object handles are host values and vectors stay byte images.
//
// TODO-LLVM: swaps constants read from target memory into host order; remove once the JIT supports a target byte order
// that differs from the host. See issue #394.
void Compiler::gtTargetToHostOrder(var_types type, uint8_t* value)
{
    if ((JitConfig.JitBigEndian() != 0) && varTypeIsArithmetic(type))
    {
        for (unsigned i = 0, j = genTypeSize(type) - 1; i < j; i++, j--)
        {
            std::swap(value[i], value[j]);
        }
    }
}

//------------------------------------------------------------------------
// GetMemoryRegionTag: Get the TBAA access tag of a region of memory.
//
// Notes:
//    All regions are scalar types directly below one root, so different regions never alias and accesses
//    without a tag (or of the same region) are not disambiguated.
//
llvm::MDNode* GetMemoryRegionTag(llvm::LLVMContext& context, LlvmMemoryRegion region)
{
    static const char* const regionNames[] = {"naot.heap", "naot.shadow", "naot.runtime", "naot.gctable", "naot.gccard"};
    static_assert(ArrLen(regionNames) == static_cast<size_t>(LlvmMemoryRegion::Count), "Update the region names");

    llvm::MDBuilder builder(context);
    llvm::MDNode* root = builder.createTBAARoot("NAOT-LLVM memory regions");
    llvm::MDNode* type = builder.createTBAANode(regionNames[static_cast<size_t>(region)], root);
    return builder.createTBAAStructTagNode(type, type, 0);
}

CodeGenInterface::CodeGenInterface(Compiler* theCompiler)
{
    // Other backends initialize this in their CodeGen.
    theCompiler->genCallSite2DebugInfoMap = nullptr;
}

CodeGenInterface* getCodeGenerator(Compiler* comp)
{
    return new (comp, CMK_Codegen) CodeGenInterface(comp);
}

Llvm::Llvm(Compiler* compiler)
    : m_pEECorInfo(*((void**)compiler->info.compCompHnd + 1)) // TODO-LLVM: hack. CorInfoImpl* is the first field of JitInterfaceWrapper. Remove once these are JIT-EE methods. See issue #397.
    , m_context(GetSingleThreadedCompilationContext())
    , _compiler(compiler)
    , m_info(&compiler->info)
    , m_virtualUnwindModel(GetVirtualUnwindModel())
    , _builder(m_context->Context)
    , _sdsuMap(compiler->getAllocator(CMK_Codegen))
    , _localsMap(compiler->getAllocator(CMK_Codegen))
    , m_throwHelperBlocksMap(compiler->getAllocator(CMK_Codegen))
    , m_hostImportCalls(compiler->getAllocator(CMK_Codegen))
    , m_arrayLengthLoads(compiler->getAllocator(CMK_Codegen))
    , m_indirRegions(compiler->getAllocator(CMK_Codegen))
    , m_phiPairs(compiler->getAllocator(CMK_Codegen))
    , m_tailCalls(compiler->getAllocator(CMK_Codegen))
    , m_ehModel(GetExceptionHandlingModel())
    , m_debugVariablesMap(compiler->getAllocator(CMK_Codegen))
#ifdef DEBUG
    , m_optimizationRequirements(compiler->getAllocator(CMK_DebugOnly))
#endif // DEBUG
{
}

/* static */ void Llvm::ConfigureDiagnosticOutput()
{
#ifdef HOST_WINDOWS
    // Disable popups for CRT asserts (which LLVM uses).
    auto dbgBreakHook = [](int reportType, char* message, int* returnValue) -> int {
        if (IsDebuggerPresent())
        {
            DebugBreak();
        }
        return FALSE;
    };

    ::_set_error_mode(_OUT_TO_STDERR);
    _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, dbgBreakHook);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif // HOST_WINDOWS
}

bool Llvm::EnableVerboseDump()
{
#ifdef DEBUG
    const char* dumpSymbolName = JitConfig.JitDumpSymbol();
    const char* compilingSymbolName = GetMangledMethodName(m_info->compMethodHnd);
    if ((dumpSymbolName != nullptr) && (strcmp(dumpSymbolName, compilingSymbolName) == 0))
    {
        return true;
    }
#endif // DEBUG

    return false;
}

var_types Llvm::GetArgTypeForStruct(CORINFO_CLASS_HANDLE structHnd, CorInfoCallConvExtension callConv, structPassingKind* pPassKind)
{
    bool isPassedByRef;
    CorInfoType argType = getLlvmArgTypeForArg(CORINFO_TYPE_VALUECLASS, structHnd, &isPassedByRef, callConv);

    *pPassKind = isPassedByRef ? Compiler::SPK_ByReference : Compiler::SPK_ByValue;
    return JITtype2varType(argType);
}

var_types Llvm::GetReturnTypeForStruct(CORINFO_CLASS_HANDLE structHnd, CorInfoCallConvExtension callConv, structPassingKind* pPassKind)
{
    bool isReturnByRef;
    CorInfoType retType = getLlvmReturnType(CORINFO_TYPE_VALUECLASS, structHnd, &isReturnByRef, callConv);
    if (pPassKind != nullptr)
    {
        *pPassKind = isReturnByRef ? Compiler::SPK_ByReference :
                     retType == CORINFO_TYPE_VALUECLASS ? Compiler::SPK_ByValue : Compiler::SPK_PrimitiveType;
    }
    return isReturnByRef ? TYP_UNKNOWN : JITtype2varType(retType);
}

GCInfo* Llvm::getGCInfo()
{
    if (_gcInfo == nullptr)
    {
        _gcInfo = new (_compiler->getAllocator(CMK_GC)) GCInfo(_compiler);
    }

    return _gcInfo;
}

bool Llvm::callHasShadowStackArg(const GenTreeCall* call) const
{
    return callHasManagedCallingConvention(call);
}

bool Llvm::helperCallHasShadowStackArg(CorInfoHelpFunc helperFunc) const
{
    return helperCallHasManagedCallingConvention(helperFunc);
}

bool Llvm::callHasManagedCallingConvention(const GenTreeCall* call) const
{
    if (call->IsHelperCall())
    {
        return helperCallHasManagedCallingConvention(call->GetHelperNum());
    }

    return !call->IsUnmanaged();
}

bool Llvm::helperCallHasManagedCallingConvention(CorInfoHelpFunc helperFunc) const
{
    return getHelperFuncInfo(helperFunc).HasFlag(HFIF_SS_ARG);
}

bool Llvm::helperCallMayPhysicallyThrow(CorInfoHelpFunc helperFunc) const
{
    if ((helperFunc == CORINFO_HELP_ASSIGN_REF) || (helperFunc == CORINFO_HELP_CHECKED_ASSIGN_REF))
    {
        // WASM write barriers do not throw - we inline the null checks in codegen.
        return false;
    }

    // Allocators can throw OOM.
    HelperCallProperties& properties = Compiler::s_helperCallProperties;
    return !properties.NoThrow(helperFunc) || properties.IsAllocator(helperFunc);
}

bool Llvm::helperCallMayVirtuallyUnwind(CorInfoHelpFunc helperFunc) const
{
    return !getHelperFuncInfo(helperFunc).HasFlag(HFIF_NO_VIRTUAL_UNWIND);
}

//------------------------------------------------------------------------
// getHelperFuncInfo: Get additional information about a Jit helper.
//
// This is very similar to the "HelperCallProperties" class, but contains
// information relevant to the LLVM target. In particular, we need to know
// whether a given helper is implemented in managed code, and the signature,
// to avoid multiple compilations disagreeing due to the implicit byref<->
// nint conversions.
//
// TODO-LLVM: communicate (at least) the signature through a Jit-EE API. See issue #33.
//
// Arguments:
//    helperFunc - The helper func
//
// Return Value:
//    Reference to the info structure for "helperFunc".
//
/* static */ const HelperFuncInfo& Llvm::getHelperFuncInfo(CorInfoHelpFunc helperFunc)
{
    // Note on Runtime[Type|Method|Field]Handle: it should faithfully be represented as CORINFO_TYPE_VALUECLASS.
    // However, that is currently both not necessary due to the unwrapping performed for LLVM types and not what
    // the Jit expects.
    const int CORINFO_TYPE_RT_HANDLE = CORINFO_TYPE_NATIVEINT;

#define FUNC(helper) INDEBUG_COMMA(helper)

    // clang-format off
    static const HelperFuncInfo s_infos[] =
    {
        { FUNC(CORINFO_HELP_UNDEF) },

        // Implemented in "CoreLib\src\System\Math.DivModInt.cs".
        { FUNC(CORINFO_HELP_DIV) CORINFO_TYPE_INT, { CORINFO_TYPE_INT, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_MOD) CORINFO_TYPE_INT, { CORINFO_TYPE_INT, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_UDIV) CORINFO_TYPE_UINT, { CORINFO_TYPE_UINT, CORINFO_TYPE_UINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_UMOD) CORINFO_TYPE_UINT, { CORINFO_TYPE_UINT, CORINFO_TYPE_UINT }, HFIF_SS_ARG },

        // Implemented in "Runtime\MathHelpers.cpp".
        { FUNC(CORINFO_HELP_LLSH) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LRSH) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LRSZ) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LMUL) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_LONG }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\System\Math.cs" (the checked multiplications) and
        // "CoreLib\src\System\Math.DivModInt.cs".
        { FUNC(CORINFO_HELP_LMUL_OVF) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_LONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ULMUL_OVF) CORINFO_TYPE_ULONG, { CORINFO_TYPE_ULONG, CORINFO_TYPE_ULONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LDIV) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_LONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LMOD) CORINFO_TYPE_LONG, { CORINFO_TYPE_LONG, CORINFO_TYPE_LONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ULDIV) CORINFO_TYPE_ULONG, { CORINFO_TYPE_ULONG, CORINFO_TYPE_ULONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ULMOD) CORINFO_TYPE_ULONG, { CORINFO_TYPE_ULONG, CORINFO_TYPE_ULONG }, HFIF_SS_ARG },

        // Implemented in "Runtime\MathHelpers.cpp".
        { FUNC(CORINFO_HELP_LNG2FLT) CORINFO_TYPE_FLOAT, { CORINFO_TYPE_LONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LNG2DBL) CORINFO_TYPE_DOUBLE, { CORINFO_TYPE_LONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ULNG2FLT) CORINFO_TYPE_FLOAT, { CORINFO_TYPE_ULONG }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ULNG2DBL) CORINFO_TYPE_DOUBLE, { CORINFO_TYPE_ULONG }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\System\Math.cs".
        { FUNC(CORINFO_HELP_DBL2INT_OVF) CORINFO_TYPE_INT, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented in "Runtime\MathHelpers.cpp".
        { FUNC(CORINFO_HELP_DBL2LNG) CORINFO_TYPE_LONG, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\System\Math.cs".
        { FUNC(CORINFO_HELP_DBL2LNG_OVF) CORINFO_TYPE_LONG, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\System\Math.cs".
        { FUNC(CORINFO_HELP_DBL2UINT_OVF) CORINFO_TYPE_UINT, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented in "Runtime\MathHelpers.cpp".
        { FUNC(CORINFO_HELP_DBL2ULNG) CORINFO_TYPE_ULONG, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\System\Math.cs".
        { FUNC(CORINFO_HELP_DBL2ULNG_OVF) CORINFO_TYPE_ULONG, { CORINFO_TYPE_DOUBLE }, HFIF_SS_ARG },

        // Implemented as "fmodf"/"fmod".
        { FUNC(CORINFO_HELP_FLTREM) CORINFO_TYPE_FLOAT, { CORINFO_TYPE_FLOAT, CORINFO_TYPE_FLOAT }, HFIF_NO_RPI_OR_GC },
        { FUNC(CORINFO_HELP_DBLREM) CORINFO_TYPE_DOUBLE, { CORINFO_TYPE_DOUBLE, CORINFO_TYPE_DOUBLE }, HFIF_NO_RPI_OR_GC },

        // Runtime export, implemented in "Runtime.Base\src\System\Runtime\RuntimeExports.cs".
        { FUNC(CORINFO_HELP_NEWFAST) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWFAST_MAYBEFROZEN) },

        // Implemented in "Runtime\Llvm\AllocFast.cpp".
        { FUNC(CORINFO_HELP_NEWSFAST) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWSFAST_FINALIZE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWSFAST_ALIGN8) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWSFAST_ALIGN8_VC) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWSFAST_ALIGN8_FINALIZE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\ArrayHelpers.cs".
        { FUNC(CORINFO_HELP_NEW_MDARR) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_INT, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEW_MDARR_RARE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_INT, CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Runtime export, implemented in "Runtime.Base\src\System\Runtime\RuntimeExports.cs".
        { FUNC(CORINFO_HELP_NEWARR_1_DIRECT) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_INT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWARR_1_MAYBEFROZEN) },

        // Implemented in "Runtime\Llvm\AllocFast.cpp".
        { FUNC(CORINFO_HELP_NEWARR_1_PTR) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWARR_1_VC) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_NEWARR_1_ALIGN8) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },

        // NYI in NativeAOT.
        { FUNC(CORINFO_HELP_INITCLASS) },
        { FUNC(CORINFO_HELP_INITINSTCLASS) },

        // Runtime exports from "Runtime.Base\src\System\Runtime\TypeCast.cs" and "Runtime.Base\src\System\Runtime\RuntimeExports.cs".
        { FUNC(CORINFO_HELP_ISINSTANCEOFINTERFACE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ISINSTANCEOFARRAY) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ISINSTANCEOFCLASS) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ISINSTANCEOFANY) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_CHKCASTINTERFACE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_CHKCASTARRAY) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_CHKCASTCLASS) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_CHKCASTANY) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_CHKCASTCLASS_SPECIAL) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ISINSTANCEOF_EXCEPTION) CORINFO_TYPE_BOOL, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },

        { FUNC(CORINFO_HELP_BOX) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_BYREF }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_BOX_NULLABLE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR, CORINFO_TYPE_BYREF }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_UNBOX) CORINFO_TYPE_BYREF, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_UNBOX_TYPETEST) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_UNBOX_NULLABLE) CORINFO_TYPE_VOID, { CORINFO_TYPE_BYREF, CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\TypedReferenceHelpers.cs".
        { FUNC(CORINFO_HELP_GETREFANY) CORINFO_TYPE_BYREF, { CORINFO_TYPE_RT_HANDLE, CORINFO_TYPE_VALUECLASS}, HFIF_SS_ARG },

        // Implemented in "Runtime.Base\src\System\Runtime\TypeCast.cs".
        { FUNC(CORINFO_HELP_ARRADDR_ST) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS, CORINFO_TYPE_NATIVEINT, CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LDELEMA_REF) CORINFO_TYPE_BYREF, { CORINFO_TYPE_CLASS, CORINFO_TYPE_NATIVEINT, CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Runtime exports implemented in "Runtime.Base\src\System\Runtime\ExceptionHandling.wasm.cs".
        { FUNC(CORINFO_HELP_THROW) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_RETHROW) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROWEXACT) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS }, HFIF_SS_ARG },

        // Implemented in "Runtime\MiscHelpers.cpp".
        { FUNC(CORINFO_HELP_USER_BREAKPOINT) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG},

        // Implemented in "Runtime.Base\src\System\ThrowHelpers.cs".
        { FUNC(CORINFO_HELP_RNGCHKFAIL) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_OVERFLOW) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROWDIVZERO) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROWNULLREF) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROWMISALIGN) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },

        // Verification is in the process of being deleted from RyuJit.
        { FUNC(CORINFO_HELP_VERIFICATION) },

        // Implemented in "Runtime\EHHelpers.cpp".
        { FUNC(CORINFO_HELP_FAIL_FAST) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG | HFIF_NO_RPI_OR_GC },

        // NYI in NativeAOT.
        { FUNC(CORINFO_HELP_METHOD_ACCESS_EXCEPTION) },
        { FUNC(CORINFO_HELP_FIELD_ACCESS_EXCEPTION) },
        { FUNC(CORINFO_HELP_CLASS_ACCESS_EXCEPTION) },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\SynchronizedMethodHelpers.cs".
        { FUNC(CORINFO_HELP_MON_ENTER) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS, CORINFO_TYPE_BYREF }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_MON_EXIT) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS, CORINFO_TYPE_BYREF }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_GETCLASSFROMMETHODPARAM) CORINFO_TYPE_PTR, { CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_GETSYNCFROMCLASSHANDLE) CORINFO_TYPE_PTR, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Apparently NYI in NativeAOT.
        { FUNC(CORINFO_HELP_STOP_FOR_GC) },

        // (Not) implemented in "Runtime\portable.cpp".
        { FUNC(CORINFO_HELP_POLL_GC) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG},

        // Debug-only helpers, implemented in "Runtime\Llvm\GcStress.cpp".
        { FUNC(CORINFO_HELP_CHECK_OBJ) CORINFO_TYPE_CLASS, { CORINFO_TYPE_CLASS }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },

        // Write barriers, implemented in "Runtime\wasn\WriteBarriers.cpp".
        { FUNC(CORINFO_HELP_ASSIGN_REF) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_CLASS }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_BULK_WRITEBARRIER) },
    { FUNC(CORINFO_HELP_BULK_WRITEBARRIER_SMALL) },

        // Not used in NativeAOT (or at all in some cases).
        { FUNC(CORINFO_HELP_GETFIELDADDR) },
        { FUNC(CORINFO_HELP_GETSTATICFIELDADDR) },
        { FUNC(CORINFO_HELP_GETSTATICFIELDADDR_TLS) },
        { FUNC(CORINFO_HELP_GET_GCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GET_NONGCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_GCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETPINNED_GCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETPINNED_NONGCSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GET_GCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GET_NONGCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_GCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETPINNED_GCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETPINNED_NONGCSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GET_GCTHREADSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GET_NONGCTHREADSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_GCTHREADSTATIC_BASE) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE) },
    { FUNC(CORINFO_HELP_GETDYNAMIC_GCTHREADSTATIC_BASE_OPTIMIZED) },
    { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE_OPTIMIZED) },
        { FUNC(CORINFO_HELP_GET_GCTHREADSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GET_NONGCTHREADSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_GCTHREADSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE_NOCTOR) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_GCTHREADSTATIC_BASE_NOCTOR_OPTIMIZED) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE_NOCTOR_OPTIMIZED) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE_NOCTOR_OPTIMIZED2) },
        { FUNC(CORINFO_HELP_GETDYNAMIC_NONGCTHREADSTATIC_BASE_NOCTOR_OPTIMIZED2_NOJITOPT) },
        { FUNC(CORINFO_HELP_GETDIRECTONTHREADLOCALDATA_NONGCTHREADSTATIC_BASE) },

        // NYI in NativeAOT.
        { FUNC(CORINFO_HELP_DBG_IS_JUST_MY_CODE) },
        { FUNC(CORINFO_HELP_PROF_FCN_ENTER) },
        { FUNC(CORINFO_HELP_PROF_FCN_LEAVE) },
        { FUNC(CORINFO_HELP_PROF_FCN_TAILCALL) },

        // Not used in NativeAOT.

        // NYI in NativeAOT.
        { FUNC(CORINFO_HELP_TAILCALL) },

        // Implemented as "Environment.CurrentManagedThreadId".
        { FUNC(CORINFO_HELP_GETCURRENTMANAGEDTHREADID) CORINFO_TYPE_INT, { }, HFIF_SS_ARG },

        // Part of the inlined PInvoke frame construction feature which is NYI in NativeAOT.
        { FUNC(CORINFO_HELP_INIT_PINVOKE_FRAME) },

        // Runtime exports implemented in "src/libraries/System.Private.CoreLib/src/System/SpanHelpers.ByteMemOps.cs".
        { FUNC(CORINFO_HELP_MEMSET) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_BYTE, CORINFO_TYPE_NATIVEUINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_MEMZERO) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEUINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_MEMCPY) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEUINT }, HFIF_SS_ARG },

        // Implemented as plain "memset".
        { FUNC(CORINFO_HELP_NATIVE_MEMSET) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_INT, CORINFO_TYPE_NATIVEUINT }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },

        // Not used in NativeAOT.
        { FUNC(CORINFO_HELP_RUNTIMEHANDLE_METHOD) },
        { FUNC(CORINFO_HELP_RUNTIMEHANDLE_CLASS) },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\TypedReferenceHelpers.cs".
        { FUNC(CORINFO_HELP_TYPEHANDLE_TO_RUNTIMETYPE) CORINFO_TYPE_CLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\LdTokenHelpers.cs".
        { FUNC(CORINFO_HELP_METHODDESC_TO_STUBRUNTIMEMETHOD) CORINFO_TYPE_VALUECLASS, { CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_FIELDDESC_TO_STUBRUNTIMEFIELD) CORINFO_TYPE_VALUECLASS, { CORINFO_TYPE_NATIVEINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_TYPEHANDLE_TO_RUNTIMETYPEHANDLE) CORINFO_TYPE_VALUECLASS, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // Implemented in "CoreLib\src\Internal\Runtime\CompilerHelpers\TypedReferenceHelpers.cs".

        // Not used in NativeAOT.
        { FUNC(CORINFO_HELP_VIRTUAL_FUNC_PTR) },
        { FUNC(CORINFO_HELP_READYTORUN_NEW) },
        { FUNC(CORINFO_HELP_READYTORUN_NEWARR_1) },

        // NYI in NativeAOT.
        { FUNC(CORINFO_HELP_READYTORUN_ISINSTANCEOF) },
        { FUNC(CORINFO_HELP_READYTORUN_CHKCAST) },

        // Emitted by the compiler as intrinsics. (see "ILCompiler.LLVM\CodeGen\LLVMObjectWriter.cs", "GetCodeForReadyToRunGenericHelper" and others).
        { FUNC(CORINFO_HELP_READYTORUN_GCSTATIC_BASE) CORINFO_TYPE_PTR, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_NONGCSTATIC_BASE) CORINFO_TYPE_PTR, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_THREADSTATIC_BASE) CORINFO_TYPE_PTR, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_THREADSTATIC_BASE_NOCTOR) CORINFO_TYPE_PTR, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_NONGCTHREADSTATIC_BASE) CORINFO_TYPE_PTR, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_VIRTUAL_FUNC_PTR) CORINFO_TYPE_PTR, { CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_GENERIC_HANDLE) CORINFO_TYPE_PTR, { CORINFO_TYPE_PTR }, HFIF_SS_ARG | HFIF_THROW_OR_NO_RPI_OR_GC },
        { FUNC(CORINFO_HELP_READYTORUN_DELEGATE_CTOR) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS, CORINFO_TYPE_CLASS, CORINFO_TYPE_PTR }, HFIF_SS_ARG | HFIF_VAR_ARG },
        { FUNC(CORINFO_HELP_READYTORUN_GENERIC_STATIC_BASE) CORINFO_TYPE_PTR, { CORINFO_TYPE_PTR }, HFIF_SS_ARG },

        // NGEN/R2R-specific marker helpers.
        { FUNC(CORINFO_HELP_EE_PERSONALITY_ROUTINE) },
        { FUNC(CORINFO_HELP_EE_PERSONALITY_ROUTINE_FILTER_FUNCLET) },

        // x86-specific write barriers.
        { FUNC(CORINFO_HELP_ASSIGN_REF_EAX) },
        { FUNC(CORINFO_HELP_ASSIGN_REF_EBX) },
        { FUNC(CORINFO_HELP_ASSIGN_REF_ECX) },
        { FUNC(CORINFO_HELP_ASSIGN_REF_ESI) },
        { FUNC(CORINFO_HELP_ASSIGN_REF_EDI) },
        { FUNC(CORINFO_HELP_ASSIGN_REF_EBP) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_EAX) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_EBX) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_ECX) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_ESI) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_EDI) },
        { FUNC(CORINFO_HELP_CHECKED_ASSIGN_REF_EBP) },

        // Debug-only functionality NYI in NativeAOT.
        { FUNC(CORINFO_HELP_LOOP_CLONE_CHOICE_ADDR) },
        { FUNC(CORINFO_HELP_DEBUG_LOG_LOOP_CLONING) },

        // Implemented in "Runtime.Base\src\System\ThrowHelpers.cs".
        { FUNC(CORINFO_HELP_THROW_ARGUMENTEXCEPTION) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROW_ARGUMENTOUTOFRANGEEXCEPTION) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROW_NOT_IMPLEMENTED) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_THROW_PLATFORM_NOT_SUPPORTED) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },

        // Dead code.
        { FUNC(CORINFO_HELP_THROW_TYPE_NOT_SUPPORTED) },

        // Not used in NativeAOT.
        { FUNC(CORINFO_HELP_THROW_AMBIGUOUS_RESOLUTION_EXCEPTION) },

        // Implemented in "Runtime.Base\src\System\ThrowHelpers.cs". Used for unresolved WebAssembly imports.
        { FUNC(CORINFO_HELP_THROW_ENTRYPOINT_NOT_FOUND_EXCEPTION) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },

        // [R]PI helpers, implemented in "Runtime\thread.cpp".
        { FUNC(CORINFO_HELP_JIT_PINVOKE_BEGIN) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG | HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_JIT_PINVOKE_END) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG | HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
    { FUNC(CORINFO_HELP_JIT_RESUME_AFTER_CATCH) },
        { FUNC(CORINFO_HELP_JIT_REVERSE_PINVOKE_ENTER) CORINFO_TYPE_PTR, { CORINFO_TYPE_NATIVEUINT }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_JIT_REVERSE_PINVOKE_ENTER_TRACK_TRANSITIONS) },
        { FUNC(CORINFO_HELP_JIT_REVERSE_PINVOKE_EXIT) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_JIT_REVERSE_PINVOKE_EXIT_TRACK_TRANSITIONS) },

        // Implemented in "CoreLib\src\System\Runtime\TypeLoaderExports.cs".
        { FUNC(CORINFO_HELP_GVMLOOKUP_FOR_SLOT) CORINFO_TYPE_PTR, { CORINFO_TYPE_CLASS, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_INTERFACEDISPATCH_FOR_SLOT) }, // Not used on WASM: codegen resolves and then calls the target.

        { FUNC(CORINFO_HELP_INTERFACELOOKUP_FOR_SLOT) },

        // Not used in NativeAOT (stack probing - not used for LLVM).
        { FUNC(CORINFO_HELP_STACK_PROBE) },
        { FUNC(CORINFO_HELP_PATCHPOINT) },
        { FUNC(CORINFO_HELP_PATCHPOINT_FORCED) },
        { FUNC(CORINFO_HELP_CLASSPROFILE32) },
        { FUNC(CORINFO_HELP_CLASSPROFILE64) },
        { FUNC(CORINFO_HELP_DELEGATEPROFILE32) },
        { FUNC(CORINFO_HELP_DELEGATEPROFILE64) },
        { FUNC(CORINFO_HELP_VTABLEPROFILE32) },
        { FUNC(CORINFO_HELP_VTABLEPROFILE64) },
    { FUNC(CORINFO_HELP_METHODPROFILE32) },
    { FUNC(CORINFO_HELP_METHODPROFILE64) },
        { FUNC(CORINFO_HELP_COUNTPROFILE32) },
        { FUNC(CORINFO_HELP_COUNTPROFILE64) },
        { FUNC(CORINFO_HELP_VALUEPROFILE32) },
        { FUNC(CORINFO_HELP_VALUEPROFILE64) },
        { FUNC(CORINFO_HELP_VALIDATE_INDIRECT_CALL) },
        { FUNC(CORINFO_HELP_DISPATCH_INDIRECT_CALL) },

        // Implemented in "CoreLib\src\System\Runtime\CompilerServices\AsyncHelpers.CoreCLR.cs".
        { FUNC(CORINFO_HELP_ALLOC_CONTINUATION) CORINFO_TYPE_CLASS, { CORINFO_TYPE_CLASS, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_ALLOC_CONTINUATION_METHOD) },
        { FUNC(CORINFO_HELP_ALLOC_CONTINUATION_CLASS) },
    { FUNC(CORINFO_HELP_WASM_PROF_SAMPLEPOINT) },

        { FUNC(CORINFO_HELP_LLVM_EH_CATCH) CORINFO_TYPE_CLASS, { CORINFO_TYPE_NATIVEUINT }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LLVM_EH_POP_UNWOUND_VIRTUAL_FRAMES) CORINFO_TYPE_VOID, { }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LLVM_EH_PUSH_VIRTUAL_UNWIND_FRAME) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR, CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEUINT }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_LLVM_EH_REVERSE_PINVOKE_ENTER_AND_PUSH_VIRTUAL_UNWIND_FRAME) CORINFO_TYPE_PTR, { CORINFO_TYPE_NATIVEUINT, CORINFO_TYPE_PTR, CORINFO_TYPE_NATIVEUINT }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_LLVM_EH_POP_VIRTUAL_UNWIND_FRAME) CORINFO_TYPE_VOID, { }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_LLVM_EH_REVERSE_PINVOKE_EXIT_AND_POP_VIRTUAL_UNWIND_FRAME) CORINFO_TYPE_VOID, { CORINFO_TYPE_PTR }, HFIF_NO_RPI_OR_GC | HFIF_NO_VIRTUAL_UNWIND },
        { FUNC(CORINFO_HELP_LLVM_EH_UNHANDLED_EXCEPTION) CORINFO_TYPE_VOID, { CORINFO_TYPE_CLASS }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LLVM_RESOLVE_INTERFACE_CALL_TARGET) CORINFO_TYPE_PTR, { CORINFO_TYPE_CLASS, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
        { FUNC(CORINFO_HELP_LLVM_STRESS_GC) CORINFO_TYPE_BYREF, { CORINFO_TYPE_BYREF, CORINFO_TYPE_PTR }, HFIF_SS_ARG },
    };
    // clang-format on

    // Make sure our array is up-to-date.
    static_assert(ArrLen(s_infos) == CORINFO_HELP_COUNT);

#ifdef DEBUG
    // Methods are compiled in parallel; the initialization of a local static runs exactly once.
    static const bool s_infosVerified = []() {
        for (const HelperFuncInfo& info : s_infos)
        {
            if (info.IsInitialized())
            {
                unsigned flags = info.Flags;

                // Only helpers that will never call managed code are allowed to not have the shadow stack argument.
                assert(((flags & HFIF_SS_ARG) != 0) || ((flags & HFIF_NO_RPI_OR_GC) != 0));
            }
        }

        return true;
    }();
    assert(s_infosVerified);
#endif // DEBUG

    assert(helperFunc < CORINFO_HELP_COUNT);
    const HelperFuncInfo& info = s_infos[helperFunc];

    // We don't fill out the info for some helpers because we don't expect to encounter them.
    assert(info.IsInitialized() && (info.Func == helperFunc));

    return info;
}

CorInfoType Llvm::getLlvmArgTypeForArg(CorInfoType argSigType, CORINFO_CLASS_HANDLE argSigClass,
                                        bool* pIsByRef, CorInfoCallConvExtension convention)
{
    assert(argSigType != CORINFO_TYPE_UNDEF);
    bool isByRef = false;
    CorInfoType argType = argSigType;
    if (argSigType == CORINFO_TYPE_VALUECLASS)
    {
        argType = GetStructAbiType(argSigClass, convention == CorInfoCallConvExtension::Managed ? CORINFO_LLVM_MANAGED :
                                   isVectorCall(convention) ? CORINFO_LLVM_VECTORCALL_ARG : CORINFO_LLVM_NATIVE_ARG);
        if (argType == CORINFO_TYPE_UNDEF)
        {
            argType = CORINFO_TYPE_PTR;
            isByRef = true;
        }
    }

    if (pIsByRef != nullptr)
    {
        *pIsByRef = isByRef;
    }
    return argType;
}

CorInfoType Llvm::getLlvmReturnType(CorInfoType sigRetType, CORINFO_CLASS_HANDLE sigRetClass,
                                     bool* pIsByRef, CorInfoCallConvExtension convention)
{
    assert(sigRetType != CORINFO_TYPE_UNDEF);

    CorInfoType returnType = sigRetType;
    if (sigRetType == CORINFO_TYPE_VALUECLASS)
    {
        returnType = GetStructAbiType(sigRetClass, convention == CorInfoCallConvExtension::Managed ? CORINFO_LLVM_MANAGED :
                                      isVectorCall(convention) ? CORINFO_LLVM_VECTORCALL_RETURN : CORINFO_LLVM_NATIVE_RETURN);
    }

    bool isByRef = returnType == CORINFO_TYPE_UNDEF;
    if (pIsByRef != nullptr)
    {
        *pIsByRef = isByRef;
    }
    return isByRef ? CORINFO_TYPE_VOID : returnType;
}

// When looking at a sigInfo from eeGetMethodSig we have CorInfoType(s) but when looking at lclVars we have LclVarDsc or var_type(s),
// This method exists to allow both to map to LLVM types.
/* static */ CorInfoType Llvm::toCorInfoType(var_types type)
{
    switch (type)
    {
        case TYP_BYREF:
            return CORINFO_TYPE_BYREF;
        case TYP_BYTE:
            return CORINFO_TYPE_BYTE;
        case TYP_UBYTE:
            return CORINFO_TYPE_UBYTE;
        case TYP_DOUBLE:
            return CORINFO_TYPE_DOUBLE;
        case TYP_FLOAT:
            return CORINFO_TYPE_FLOAT;
        case TYP_INT:
            return CORINFO_TYPE_INT;
        case TYP_UINT:
            return CORINFO_TYPE_UINT;
        case TYP_LONG:
            return CORINFO_TYPE_LONG;
        case TYP_ULONG:
            return CORINFO_TYPE_ULONG;
        case TYP_REF:
            return CORINFO_TYPE_CLASS;
        case TYP_SHORT:
            return CORINFO_TYPE_SHORT;
        case TYP_USHORT:
            return CORINFO_TYPE_USHORT;
        case TYP_STRUCT:
            return CORINFO_TYPE_VALUECLASS;
        case TYP_UNDEF:
            return CORINFO_TYPE_UNDEF;
        case TYP_VOID:
            return CORINFO_TYPE_VOID;
        default:
            unreached();
    }
}

//------------------------------------------------------------------------
// getLlvmArgTypeForCallArg: Get the ABI type for the given call argument.
//
// Assumes that the ABI info has already been initialized.
//
// Arguments:
//    arg - The call argument
//
// Return Value:
//    The type to use for "arg" when constructing LLVM signatures.
//
/* static */ CorInfoType Llvm::getLlvmArgTypeForCallArg(CallArg* arg)
{
    assert(arg->AbiInfo.ArgType != TYP_UNDEF);
    if (arg->AbiInfo.IsPointer)
    {
        return CORINFO_TYPE_PTR;
    }

    assert(!arg->AbiInfo.IsPassedByReference());
    return toCorInfoType(arg->AbiInfo.ArgType);
}

CORINFO_GENERIC_HANDLE Llvm::getSymbolHandleForHelperFunc(CorInfoHelpFunc helperFunc)
{
    CORINFO_CONST_LOOKUP constLookup = _compiler->compGetHelperFtn(static_cast<CorInfoHelpFunc>(helperFunc));
    assert(constLookup.accessType == IAT_VALUE);

    return constLookup.handle;
}

CORINFO_GENERIC_HANDLE Llvm::getSymbolHandleForClassToken(mdToken token)
{
    // The importer call here relies on RyuJit not inlining EH (which it currently does not).
    CORINFO_RESOLVED_TOKEN resolvedToken;
    _compiler->impResolveToken((BYTE*)&token, &resolvedToken, CORINFO_TOKENKIND_Class);

    void* pIndirection = nullptr;
    CORINFO_CLASS_HANDLE typeSymbolHandle = m_info->compCompHnd->embedClassHandle(resolvedToken.hClass, &pIndirection);
    assert(pIndirection == nullptr);

    return CORINFO_GENERIC_HANDLE(typeSymbolHandle);
}

// TODO-LLVM: LLVM-specific EE queries go through a private callback table instead of the JIT-EE interface;
// remove once they are JIT-EE methods. See issue #397.
template <EEApiId Func, typename TReturn, typename... TArgs>
TReturn CallEEApi(TArgs... args)
{
    assert(g_callbacks[static_cast<int>(Func)] != nullptr); // See "registerLlvmCallbacks".
    return reinterpret_cast<TReturn (*)(TArgs...)>(g_callbacks[static_cast<int>(Func)])(args...);
}

const char* Llvm::GetMangledMethodName(CORINFO_METHOD_HANDLE methodHandle)
{
    return CallEEApi<EEAI_GetMangledMethodName, const char*>(m_pEECorInfo, methodHandle);
}

const char* Llvm::GetMangledSymbolName(void* symbol)
{
    return CallEEApi<EEAI_GetMangledSymbolName, const char*>(m_pEECorInfo, symbol);
}

const char* Llvm::GetMangledFilterFuncletName(unsigned index)
{
    return CallEEApi<EEAI_GetMangledFilterFuncletName, const char*>(m_pEECorInfo, index);
}

bool Llvm::GetSignatureForMethodSymbol(CORINFO_GENERIC_HANDLE symbolHandle, CORINFO_SIG_INFO* pSig,
                                      CorInfoCallConvExtension* convention)
{
    int result = CallEEApi<EEAI_GetSignatureForMethodSymbol, int>(m_pEECorInfo, symbolHandle, pSig);
    if (result == 0)
    {
        return false;
    }
    *convention = static_cast<CorInfoCallConvExtension>(result - 1);
    return true;
}

void Llvm::AddCodeReloc(void* handle)
{
    CallEEApi<EEAI_AddCodeReloc, void>(m_pEECorInfo, handle);
}

int Llvm::GetCompactAllocationSize(void* handle)
{
    return CallEEApi<EEAI_GetCompactAllocationSize, int>(m_pEECorInfo, handle);
}

int Llvm::GetSymbolOffset(void* handle)
{
    return CallEEApi<EEAI_GetSymbolOffset, int>(m_pEECorInfo, handle);
}

Llvm::NativeCallInfo Llvm::getNativeCallInfo(GenTreeCall* call)
{
    NativeCallInfo info;
    if (call->IsUnmanaged() && !m_context->Module.getTargetTriple().isWasm())
    {
        CORINFO_METHOD_HANDLE method = call->gtCallType == CT_USER_FUNC ? call->gtCallMethHnd : nullptr;
        info.fixedCount = CallEEApi<EEAI_GetNativeCallInfo, int>(m_pEECorInfo, method, call->callSig, &info.isDllImport);
    }
    return info;
}

CorInfoType Llvm::GetStructAbiType(CORINFO_CLASS_HANDLE structHandle, CorInfoLlvmStructUse use, CorInfoType* fields)
{
    return CallEEApi<EEAI_GetPrimitiveTypeForLlvmStruct, CorInfoType>(m_pEECorInfo, structHandle, use, fields);
}

void Llvm::GetTypeDescriptor(CORINFO_CLASS_HANDLE typeHandle, TypeDescriptor* pTypeDescriptor)
{
    CallEEApi<EEAI_GetTypeDescriptor, void>(m_pEECorInfo, typeHandle, pTypeDescriptor);
}

const char* Llvm::GetAlternativeFunctionName(int* isExported)
{
    return CallEEApi<EEAI_GetAlternativeFunctionName, const char*>(m_pEECorInfo, isExported);
}

bool Llvm::GetExternalMethodAddress(CORINFO_METHOD_HANDLE methodHandle, CORINFO_CONST_LOOKUP* pLookup)
{
    return CallEEApi<EEAI_GetExternalMethodAddress, int>(m_pEECorInfo, methodHandle, pLookup) != 0;
}

void Llvm::GetDebugInfoForCurrentMethod(CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo)
{
    CallEEApi<EEAI_GetDebugInfoForCurrentMethod, void>(m_pEECorInfo, pInfo);
}

void Llvm::GetDebugInfoForInlinee(CORINFO_METHOD_HANDLE inlineeHandle, CORINFO_LLVM_METHOD_DEBUG_INFO* pInfo)
{
    CallEEApi<EEAI_GetDebugInfoForInlinee, void>(m_pEECorInfo, inlineeHandle, pInfo);
}

SingleThreadedCompilationContext* Llvm::GetSingleThreadedCompilationContext()
{
    return CallEEApi<EEAI_GetSingleThreadedCompilationContext, SingleThreadedCompilationContext*>(m_pEECorInfo);
}

CorInfoLlvmEHModel Llvm::GetExceptionHandlingModel()
{
    return CallEEApi<EEAI_GetExceptionHandlingModel, CorInfoLlvmEHModel>(m_pEECorInfo);
}

CORINFO_GENERIC_HANDLE Llvm::GetExceptionThrownVariable()
{
    return CallEEApi<EEAI_GetExceptionThrownVariable, CORINFO_GENERIC_HANDLE>(m_pEECorInfo);
}

CorInfoLlvmVirtualUnwindModel Llvm::GetVirtualUnwindModel()
{
    return CallEEApi<EEAI_GetVirtualUnwindModel, CorInfoLlvmVirtualUnwindModel>(m_pEECorInfo);
}

CORINFO_GENERIC_HANDLE Llvm::GetSparseVirtualUnwindInfo(CORINFO_LLVM_EH_CLAUSE* pClauses, int count)
{
    return CallEEApi<EEAI_GetSparseVirtualUnwindInfo, CORINFO_GENERIC_HANDLE>(m_pEECorInfo, pClauses, count);
}

CORINFO_GENERIC_HANDLE Llvm::GetPreciseVirtualUnwindInfo(
    unsigned* pAbsoluteValue, unsigned shadowFrameSize, CORINFO_LLVM_EH_CLAUSE* pClauses, int clauseCount, const uint8_t* gcMap)
{
    return CallEEApi<EEAI_GetPreciseVirtualUnwindInfo, CORINFO_GENERIC_HANDLE>(m_pEECorInfo, pAbsoluteValue, shadowFrameSize, pClauses, clauseCount, gcMap);
}

bool Llvm::IsVirtualUnwindFrameVisible()
{
    return CallEEApi<EEAI_IsVirtualUnwindFrameVisible, bool>(m_pEECorInfo);
}

//------------------------------------------------------------------------
// GetArrayInitializationData: Get the static data of an RVA field that
// initializes an array or a span.
//
// Arguments:
//    field       - The RVA field
//    size        - The size of the data
//    elementSize - The size of an element of the array or span
//
// Return Value:
//    The data symbol, or "nullptr" if the data cannot be used.
//
// Notes:
//    IL data is little-endian, so a big-endian target gets a copy with the
//    bytes of each element reversed.
//
// TODO-LLVM: a fork EE API for swapped array data; remove once the JIT-EE interface or ILC provides array data in the
// target byte order. See issue #395.
void* Llvm::GetArrayInitializationData(CORINFO_FIELD_HANDLE field, unsigned size, unsigned elementSize)
{
    if (JitConfig.JitBigEndian() == 0)
    {
        return m_info->compCompHnd->getArrayInitializationData(field, size);
    }

    return CallEEApi<EEAI_GetArrayInitializationData, void*>(m_pEECorInfo, field, size, elementSize);
}

bool Llvm::IsStackTraceCallSiteTrackingEnabled()
{
    return CallEEApi<EEAI_IsStackTraceCallSiteTrackingEnabled, bool>(m_pEECorInfo);
}

unsigned Llvm::GetStackTraceCallSiteIndex(unsigned ilOffset)
{
    return CallEEApi<EEAI_GetStackTraceCallSiteIndex, unsigned>(m_pEECorInfo, ilOffset);
}

CORINFO_GENERIC_HANDLE Llvm::GetStackTraceIpForCallSite(unsigned callSiteIndex, unsigned* pOffset)
{
    return CallEEApi<EEAI_GetStackTraceIpForCallSite, CORINFO_GENERIC_HANDLE>(m_pEECorInfo, callSiteIndex, pOffset);
}

void Llvm::GetJitTestInfo(CorInfoLlvmJitTestKind kind, CORINFO_LLVM_JIT_TEST_INFO* pInfo)
{
    CallEEApi<EEAI_GetJitTestInfo, CORINFO_GENERIC_HANDLE>(m_pEECorInfo, kind, pInfo);
}

void Llvm::ImposeOptimizationRequirement(GenTree* node, NodeOptimizationRequirement requirement)
{
#ifdef DEBUG
    assert(node != nullptr);
    *m_optimizationRequirements.LookupPointerOrAdd(node, NOR_NONE) |= requirement;
#endif // DEBUG
}

void Llvm::SatisfyOptimizationRequirement(GenTree* node, NodeOptimizationRequirement requirement)
{
#ifdef DEBUG
    assert(node != nullptr);
    NodeOptimizationRequirement* pRequired = m_optimizationRequirements.LookupPointer(node);
    if (pRequired != nullptr)
    {
        *pRequired &= ~requirement;
        if (*pRequired == NOR_NONE)
        {
            m_optimizationRequirements.Remove(node);
        }
    }
#endif // DEBUG
}

void Llvm::VerifyAllOptimizationRequirementsSatisfied()
{
#ifdef DEBUG
    if (m_optimizationRequirements.GetCount() != 0)
    {
        for (GenTree* node : decltype(m_optimizationRequirements)::KeyIteration(&m_optimizationRequirements))
        {
            _compiler->gtDispTree(node, nullptr, nullptr, true);
        }
        assert(!"Found nodes with unsatisfied optimization requirements");
    }
#endif // DEBUG
}

static SingleThreadedCompilationContext* StartSingleThreadedCompilation(
    CorInfoLlvmSingleThreadedCompilationContextFlags flags,
    const char* path,
    const char* triple,
    const char* dataLayout,
    const char* targetCpu,
    const char* targetFeatures)
{
    SingleThreadedCompilationContext* context = new SingleThreadedCompilationContext(flags, path);
    if (targetCpu != nullptr)
    {
        context->TargetCpu = targetCpu;
    }
    if (targetFeatures != nullptr)
    {
        context->TargetFeatures = targetFeatures;
    }
    // The module is named after its output path, which LLVM also records in the bitcode by default. Record just the
    // file name so that the output does not depend on the directory the compilation happens in.
    context->Module.setSourceFileName(llvm::sys::path::filename(path));
    context->Module.setTargetTriple(llvm::Triple(triple));
    context->Module.setDataLayout(dataLayout);

    // The native runtime can resume at a recorded callbr destination only on
    // platforms where the matching fault table and context handler are available.
    const llvm::Triple& target = context->Module.getTargetTriple();
    if ((target.getArch() == llvm::Triple::x86_64) &&
        (target.isOSWindows() || (target.isOSLinux() && !target.isAndroid())))
    {
        extern ICorJitHost* g_jitHost;
        context->ImplicitChecks = g_jitHost->getIntConfigValue("JitLlvmImplicitChecks", 1) != 0;
        context->NativeGcMaps = target.isOSWindows() && JitConfig.JitLlvmNativeGcMaps() != 0;
    }

    // The runtime maps a guard page after the shadow stack on Windows, Linux and macOS, for 32 and 64 bit
    // targets alike. The embedded targets and WASM have neither guard pages nor a fault handler.
    if (!target.isWasm() && (target.isOSWindows() || target.isOSLinux() || target.isOSDarwin()))
    {
        extern ICorJitHost* g_jitHost;
        context->ShadowStackGuardPage = g_jitHost->getIntConfigValue("JitLlvmShadowStackGuardPage", 1) != 0;
    }

    extern ICorJitHost* g_jitHost;
    context->ShrinkWrapShadowFrame = g_jitHost->getIntConfigValue("JitLlvmShrinkWrapShadowFrame", 1) != 0;
    context->SinkEntryGcPoll = g_jitHost->getIntConfigValue("JitLlvmSinkEntryGcPoll", 1) != 0;
    context->GuardGcPolls = g_jitHost->getIntConfigValue("JitLlvmGuardGcPolls", 1) != 0;
    context->SinkShadowStackCheck = g_jitHost->getIntConfigValue("JitLlvmSinkShadowStackCheck", 1) != 0;
    context->Executable = g_jitHost->getIntConfigValue("JitLlvmExecutable", 0) != 0;

    return context;
}

// Leaves a file with the same content alone: the native build compiles a module only when it is newer than its object.
// Returns an empty string on success, or an error message.
static std::string WriteFileIfChanged(StringRef path, StringRef content)
{
    {
        // Unmapped at the end of this scope, so that the file can be written.
        auto existing = llvm::MemoryBuffer::getFile(path, /* IsText */ false, /* RequiresNullTerminator */ false);
        if (existing && ((*existing)->getBuffer() == content))
        {
            return std::string();
        }
    }

    std::error_code code;
    llvm::raw_fd_ostream fileStream(path, code);
    if (code)
    {
        return "Failed to open '" + path.str() + "' for writing: " + code.message();
    }

    fileStream << content;
    // Flush explicitly so that write failures (e.g. a full disk) are observed before the stream is destroyed.
    fileStream.flush();
    if (fileStream.has_error())
    {
        std::string message = "Failed to write '" + path.str() + "': " + fileStream.error().message();
        fileStream.clear_error();
        return message;
    }

    return std::string();
}

// Use the same LLVM version for the data layout, the JIT modules and ILC's data module.
static int GetDataLayout(const char* target, const char* expectedTarget, char* buffer, int capacity)
{
    llvm::Triple triple(llvm::Triple::normalize(target));
    llvm::Triple expected(expectedTarget);
    if ((triple.getArch() != expected.getArch()) || (triple.getOS() != expected.getOS()) ||
        (triple.getObjectFormat() != expected.getObjectFormat()) ||
        (triple.isSimulatorEnvironment() != expected.isSimulatorEnvironment()) ||
        (triple.isMacCatalystEnvironment() != expected.isMacCatalystEnvironment()) ||
        (expected.isOSWindows() && !triple.isWindowsMSVCEnvironment()))
    {
        return 0;
    }

    std::string layout = triple.computeDataLayout();
    // The architecture alone is insufficient for ILP32 variants such as x86_64-linux-gnux32.
    if (llvm::DataLayout(layout).getPointerSize() != TARGET_POINTER_SIZE)
    {
        return 0;
    }
    if (layout.size() > static_cast<size_t>(capacity))
    {
        return -1;
    }
    memcpy(buffer, layout.data(), layout.size());
    return static_cast<int>(layout.size());
}

static std::string WriteModuleOutput(Module& module, StringRef path)
{
    llvm::SmallVector<char, 0> bitCode;
    llvm::raw_svector_ostream bitCodeStream(bitCode);
    if (path.ends_with(".o"))
    {
        std::string error = EmitConsoleObject(module, bitCodeStream, JitConfig.LlvmConsoleOz() != 0,
                                              JitConfig.LlvmNdsThumb() != 0, JitConfig.LlvmPpcDisableCrBits() != 0,
                                              JitConfig.LlvmHorizonThumb() != 0, JitConfig.LlvmConsoleMergeFunctions() != 0,
                                              JitConfig.LlvmMovableCode() != 0);
        if (!error.empty())
            return error;
    }
    else
    {
        llvm::WriteBitcodeToFile(module, bitCodeStream);
    }
    return WriteFileIfChanged(path, bitCodeStream.str());
}

static void SetDebugFormat(Module& module)
{
    if (!module.debug_compile_units().empty())
    {
        if (module.getTargetTriple().isOSBinFormatCOFF())
        {
            module.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
        }
        else
        {
            module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
        }
        module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", 3);
    }
}

static int WriteBitcode(const char* path, const char* ir, size_t length, int debugInfo)
{
    llvm::LLVMContext context;
    llvm::SMDiagnostic parseError;
    auto module = llvm::parseAssemblyString(StringRef(ir, length), parseError, context);
    if (!module)
    {
        parseError.print(path, llvm::errs());
        return 0;
    }
    if (debugInfo != 0)
    {
        SingleThreadedCompilationContext::EmitObjectDebugInfo(*module, llvm::sys::path::filename(path));
        SetDebugFormat(*module);
    }
    if (JitConfig.JitVerifyLlvmIR() && llvm::verifyModule(*module, &llvm::errs()))
    {
        return 0;
    }
    std::string error = WriteModuleOutput(*module, path);
    if (!error.empty())
    {
        llvm::errs() << error << '\n';
        return 0;
    }
    return 1;
}

// Called at the only point where the JIT owns every module, the calling
// conventions are final, and no context is being used by another thread.
// Only import self-contained leaves. In particular, never copy a shadow frame,
// an unwind edge, a static base, a GC poll or a dependency on another function.
static bool CanImportLlvmLeaf(Function& function)
{
    if (!function.hasExternalLinkage() || function.isDeclaration() || function.isVarArg() ||
        function.hasComdat() || function.hasPersonalityFn() || function.hasGC() || function.hasPrefixData() ||
        function.hasPrologueData() || function.getSubprogram() != nullptr || function.hasDLLImportStorageClass() ||
        function.hasDLLExportStorageClass() || function.hasFnAttribute(llvm::Attribute::NoInline) ||
        function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
        (function.getCallingConv() != llvm::CallingConv::C && function.getCallingConv() != llvm::CallingConv::Fast) ||
        function.size() > 16 || function.getInstructionCount() > 64)
    {
        return false;
    }

    for (llvm::BasicBlock& block : function)
    {
        if (block.hasAddressTaken())
        {
            return false;
        }
        for (llvm::Instruction& inst : block)
        {
            switch (inst.getOpcode())
            {
                case llvm::Instruction::Load:
                    if (!llvm::cast<llvm::LoadInst>(inst).isSimple())
                        return false;
                    break;
                case llvm::Instruction::Store:
                    if (!llvm::cast<llvm::StoreInst>(inst).isSimple())
                        return false;
                    break;
                case llvm::Instruction::GetElementPtr:
                case llvm::Instruction::FAdd:
                case llvm::Instruction::FSub:
                case llvm::Instruction::FMul:
                case llvm::Instruction::FDiv:
                case llvm::Instruction::FNeg:
                case llvm::Instruction::FCmp:
                case llvm::Instruction::Select:
                case llvm::Instruction::PHI:
                case llvm::Instruction::Br:
                case llvm::Instruction::Ret:
                    break;
                default:
                    return false;
            }

            // Reject globals even through constant expressions and blockaddress.
            for (llvm::Value* operand : inst.operands())
            {
                if (llvm::isa<llvm::Constant>(operand) &&
                    !llvm::isa<llvm::ConstantInt, llvm::ConstantFP, llvm::ConstantPointerNull>(operand))
                {
                    return false;
                }
            }
        }
    }
    return true;
}

static void CloneLlvmLeaf(Function& source, Function& target)
{
    llvm::ValueToValueMapTy values;
    for (llvm::Argument& arg : source.args())
    {
        values[&arg] = target.getArg(arg.getArgNo());
    }
    llvm::SmallVector<llvm::ReturnInst*, 4> returns;
    llvm::CloneFunctionInto(&target, &source, values, llvm::CloneFunctionChangeType::DifferentModule, returns);
    // Clang may inline the body. Only its original module emits a definition,
    // including when optimization is disabled or a direct call survives.
    target.setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
}

static bool HasImportableCalls(Function& target)
{
    if (!target.isDeclaration() || !target.hasExternalLinkage() || target.use_empty() ||
        target.hasDLLImportStorageClass() || target.hasDLLExportStorageClass())
        return false;

    for (llvm::User* user : target.users())
    {
        auto* call = llvm::dyn_cast<llvm::CallBase>(user);
        if (!call || call->getCalledFunction() != &target || call->isMustTailCall() ||
            call->getCallingConv() != target.getCallingConv())
            return false;
    }
    return true;
}

static void ImportLlvmLeaves(SingleThreadedCompilationContext** contexts, int count, StringRef names)
{
    while (!names.empty())
    {
        auto [name, rest] = names.split(',');
        names = rest;
        name = name.trim();
        if (name.empty())
            continue;

        Function* source = nullptr;
        llvm::SmallVector<Function*, 16> targets;
        for (int i = 0; i < count; i++)
        {
            Function* fn = contexts[i]->Module.getFunction(name);
            if (fn == nullptr)
                continue;
            if (!fn->isDeclaration())
            {
                if (source != nullptr || !CanImportLlvmLeaf(*fn))
                {
                    source = nullptr;
                    break;
                }
                source = fn;
            }
            else if (HasImportableCalls(*fn))
            {
                targets.push_back(fn);
            }
        }
        if (source == nullptr || targets.empty())
            continue;

        // Values, types, attributes and TBAA nodes belong to their LLVMContext.
        // Serialize just this leaf once, then reconstruct it in each destination.
        Module& owner = *source->getParent();
        Module fragment("leaf", owner.getContext());
        fragment.setTargetTriple(owner.getTargetTriple());
        fragment.setDataLayout(owner.getDataLayout());
        Function* copy = Function::Create(source->getFunctionType(), llvm::GlobalValue::ExternalLinkage, name, fragment);
        CloneLlvmLeaf(*source, *copy);
        llvm::SmallVector<char, 0> bytes;
        llvm::raw_svector_ostream stream(bytes);
        llvm::WriteBitcodeToFile(fragment, stream);
        llvm::MemoryBufferRef buffer(stream.str(), name);
        unsigned imported = 0;
        for (Function* target : targets)
        {
            Module& dest = *target->getParent();
            if (owner.getTargetTriple() != dest.getTargetTriple() || owner.getDataLayout() != dest.getDataLayout() ||
                source->getCallingConv() != target->getCallingConv() || source->getVisibility() != target->getVisibility())
                continue;
            auto parsed = llvm::parseBitcodeFile(buffer, dest.getContext());
            if (!parsed)
            {
                llvm::logAllUnhandledErrors(parsed.takeError(), llvm::errs(), "LLVM import skipped: ");
                continue;
            }
            Function* local = (*parsed)->getFunction(name);
            if (local == nullptr || local->getFunctionType() != target->getFunctionType())
                continue;
            CloneLlvmLeaf(*local, *target);
            imported++;
        }
        llvm::errs() << "LLVM import: " << name << " modules=" << imported << "\n";
    }
}

#include "llvmleafabi.h"

// ILC has excluded native entrypoints and addresses exposed by the data modules. A method
// declared in several JIT modules must still keep the platform convention if any module
// takes its address. No module is being compiled or serialized during these passes.
static void SelectManagedCallingConvention(SingleThreadedCompilationContext** contexts, int count,
                                           const char* names, size_t length)
{
    llvm::StringSet<> candidates;
    StringRef remaining(names, length);
    while (!remaining.empty())
    {
        auto [name, rest] = remaining.split('\0');
        candidates.insert(name);
        remaining = rest;
    }

    for (int i = 0; i < count; i++)
    {
        for (Function& function : contexts[i]->Module)
        {
            if (!candidates.contains(function.getName()))
            {
                continue;
            }
            if (function.isVarArg() || (function.getCallingConv() != llvm::CallingConv::C) || function.hasAddressTaken())
            {
                candidates.erase(function.getName());
                continue;
            }
            for (llvm::User* user : function.users())
            {
                auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                if ((call == nullptr) || (call->getCalledFunction() != &function) ||
                    (call->getCallingConv() != llvm::CallingConv::C))
                {
                    candidates.erase(function.getName());
                    break;
                }
            }
        }
    }

    // Both ends of a musttail edge have to agree even if the target is indirect or
    // address-exposed elsewhere. Keep that edge on the platform convention.
    for (int i = 0; i < count; i++)
    {
        for (Function& function : contexts[i]->Module)
        {
            for (llvm::BasicBlock& block : function)
            {
                if (auto* tail = block.getTerminatingMustTailCall())
                {
                    candidates.erase(function.getName());
                    if (Function* callee = tail->getCalledFunction())
                    {
                        candidates.erase(callee->getName());
                    }
                }
            }
        }
    }

    // After object emission ILC has excluded exported methods, delegates,
    // vtables and other address-taken methods. Only specialize a direct,
    // scalar leaf with a proven unused, ordinary hidden parameter. The nest
    // slot is outside Win64's four positional arguments (R10). Passing undef
    // for this unused slot frees RCX without changing the LLVM function type.
    llvm::StringSet<> leaves;
    if ((JitConfig.JitLlvmCompact() & 64) && count > 0 && contexts[0]->Module.getTargetTriple().isOSWindows() &&
        contexts[0]->Module.getTargetTriple().getArch() == llvm::Triple::x86_64)
    {
        for (int i = 0; i < count; i++)
        {
            for (Function& fn : contexts[i]->Module)
            {
                if (!fn.isDeclaration() && candidates.contains(fn.getName()) && fn.arg_size() == 3 &&
                    fn.getReturnType()->isIntegerTy(32) && fn.getArg(0)->getType()->isPointerTy() &&
                    fn.getArg(0)->use_empty() && fn.getArg(1)->getType()->isIntegerTy(32) &&
                    fn.getArg(2)->getType()->isIntegerTy(32) && !fn.hasPersonalityFn())
                {
                    leaves.insert(fn.getName());
                }
            }
        }
        // Check all declarations and call sites before mutating any of them.
        for (int i = 0; i < count; i++)
        {
            for (Function& fn : contexts[i]->Module)
            {
                if (!leaves.contains(fn.getName()))
                    continue;
                auto ordinary = [](llvm::AttributeList attrs) {
                    for (llvm::Attribute a : attrs.getParamAttrs(0))
                        if (!a.hasAttribute(llvm::Attribute::Alignment))
                            return false;
                    return !attrs.hasParamAttrs(1) && !attrs.hasParamAttrs(2);
                };
                if (fn.arg_size() != 3 || !fn.getReturnType()->isIntegerTy(32) ||
                    !fn.getArg(0)->getType()->isPointerTy() || !fn.getArg(1)->getType()->isIntegerTy(32) ||
                    !fn.getArg(2)->getType()->isIntegerTy(32) || !ordinary(fn.getAttributes()))
                {
                    leaves.erase(fn.getName());
                    continue;
                }
                for (auto* user : fn.users())
                {
                    auto* call = llvm::cast<llvm::CallBase>(user);
                    if (call->getFunctionType() != fn.getFunctionType() || !ordinary(call->getAttributes()))
                    {
                        leaves.erase(fn.getName());
                        break;
                    }
                }
            }
        }
    }

    for (int i = 0; i < count; i++)
    {
        for (Function& function : contexts[i]->Module)
        {
            if (candidates.contains(function.getName()))
            {
                function.setCallingConv(llvm::CallingConv::Fast);
                if (leaves.contains(function.getName()))
                {
                    function.addParamAttr(0, llvm::Attribute::Nest);
                    for (auto* user : function.users())
                    {
                        auto* call = llvm::cast<llvm::CallBase>(user);
                        call->addParamAttr(0, llvm::Attribute::Nest);
                        call->setArgOperand(0, llvm::UndefValue::get(function.getArg(0)->getType()));
                    }
                }
                function.setVisibility(llvm::GlobalValue::HiddenVisibility);
                for (llvm::User* user : function.users())
                {
                    llvm::cast<llvm::CallBase>(user)->setCallingConv(llvm::CallingConv::Fast);
                }
            }
        }
    }

    if ((JitConfig.JitLlvmCompact() & 0x80) && count > 0 && contexts[0]->NativeGcMaps &&
        contexts[0]->Module.getTargetTriple().isOSWindows() &&
        contexts[0]->Module.getTargetTriple().getArch() == llvm::Triple::x86_64)
    {
        SelectScalarLeafAbi(contexts, count, candidates);
    }

    const char* imports = JitConfig.JitLlvmImport();
    if (imports != nullptr && imports[0] != 0 && count > 1)
    {
        const auto& triple = contexts[0]->Module.getTargetTriple();
        if (triple.isOSWindows() && triple.getArch() == llvm::Triple::x86_64)
        {
            ImportLlvmLeaves(contexts, count, imports);
        }
    }
}

// Returns true on success. On failure, writes a message naming the module file to "errorBuffer" (NUL-terminated).
static bool FinishSingleThreadedCompilation(SingleThreadedCompilationContext* context, const char* methodOrder,
                                            char* errorBuffer, int errorBufferSize)
{
    assert(context != nullptr);

    context->FinishDebugInfo();

    Module& module = context->Module;
    // Only the Win64 v4 helper path implements typed references. Keep the
    // earlier native-map experiments on their original runtime entry points.
    if (!module.getTargetTriple().isWasm() && (!context->NativeGcMaps || (JitConfig.JitLlvmCompact() & 0x200)))
    {
        context->InlineRuntimeHelpers();
    }
    context->AlignTightLoops();
    if (methodOrder != nullptr)
    {
        // Move definitions to the start in --order sequence. Leave unlisted methods in
        // discovery order and ignore entries for methods that were not compiled.
        auto& functions = module.getFunctionList();
        auto position = functions.begin();
        StringRef remaining(methodOrder);
        while (!remaining.empty())
        {
            auto [name, rest] = remaining.split('\n');
            remaining = rest;
            llvm::Function* function = module.getFunction(name);
            if ((function != nullptr) && !function->isDeclaration())
            {
                if (function->getIterator() == position)
                {
                    ++position;
                }
                else
                {
                    functions.splice(position, functions, function->getIterator());
                }
            }
        }
    }

    SetDebugFormat(module);

    // The thread locals of an executable are at a fixed offset from the thread pointer. With the default model of
    // position independent code, each access calls the runtime to find its thread local, which also takes the
    // registers that are live across the call. The linker only rewrites that sequence afterwards.
    if (context->Executable && module.getTargetTriple().isOSBinFormatELF())
    {
        for (llvm::GlobalVariable& global : module.globals())
        {
            if (global.isThreadLocal() && (global.getThreadLocalMode() == llvm::GlobalValue::GeneralDynamicTLSModel))
            {
                global.setThreadLocalMode(llvm::GlobalValue::LocalExecTLSModel);
            }
        }
    }

    // Reserve the fat pointer tag in native code addresses, including ARM Thumb pointers.
    if (!module.getTargetTriple().isWasm())
    {
        int alignment = 2 * JitConfig.JitFatPointerMask();
        // NAOT-LLVM: respect --function-alignment without weakening the fat pointer alignment.
        int requestedAlignment = JitConfig.JitLlvmFunctionAlignment();
        if ((requestedAlignment > alignment) && isPow2(requestedAlignment))
        {
            alignment = requestedAlignment;
        }
        llvm::Align minAlignment(alignment);
        for (llvm::Function& function : module)
        {
            if (!function.isDeclaration() && (function.getAlign().valueOrOne() < minAlignment))
            {
                function.setAlignment(minAlignment);
            }
        }
    }

    std::string outputFilePath = module.getName().str();
    std::string error;

    if (context->NativeGcMaps || JitConfig.JitVerifyLlvmIR())
    {
        // Serialize verification so that the results are more legible.
        static CritSecObject s_verifyLock;
        CritSecHolder verifyLock(s_verifyLock);
        llvm::errs() << "Verifying: '" << module.getName() << "'\n";
        if (llvm::verifyModule(module, &llvm::errs()))
        {
            error = "LLVM module verification failed for '" + outputFilePath + "'";
        }
    }

    if (error.empty() && JitConfig.JitCheckLlvmIR())
    {
        std::error_code textCode;
        StringRef outputFilePathWithoutExtension = StringRef(outputFilePath).take_front(outputFilePath.find_last_of('.'));
        llvm::raw_fd_ostream textOutputStream(Twine(outputFilePathWithoutExtension + ".txt").str(), textCode);
        if (textCode)
        {
            error = "Failed to write '" + outputFilePathWithoutExtension.str() + ".txt': " + textCode.message();
        }
        else
        {
            module.print(textOutputStream, nullptr);
        }
    }

    if (error.empty())
    {
        error = WriteModuleOutput(module, outputFilePath);
    }

    delete context;

    if (!error.empty())
    {
        if (errorBuffer != nullptr && errorBufferSize > 0)
        {
            strncpy(errorBuffer, error.c_str(), errorBufferSize - 1);
            errorBuffer[errorBufferSize - 1] = 0;
        }
        return false;
    }

    return true;
}

SingleThreadedCompilationContext::~SingleThreadedCompilationContext()
{
    for (auto* const node : decltype(StructDescMap)::KeyValueIteration(&StructDescMap))
    {
        delete node->GetValue();
    }
}

extern "C" DLLEXPORT int registerLlvmCallbacks(void** jitImports, void** jitExports)
{
    assert((jitImports != nullptr) && (jitImports[EEAI_Count] == (void*)0x1234));
    assert(jitExports != nullptr);

    // The host registers its callbacks once per process, before it starts compiling methods (on several threads).
    // Compilations read the callbacks without synchronization, so they must never change once registered.
    static std::once_flag s_callbacksRegistered;
    bool isFirstRegistration = false;
    std::call_once(s_callbacksRegistered, [jitImports, &isFirstRegistration]() {
        memcpy(g_callbacks, jitImports, static_cast<int>(EEAI_Count) * sizeof(void*));
        isFirstRegistration = true;
    });
    assert(isFirstRegistration && "The LLVM callbacks must be registered exactly once");

    jitExports[CJAI_StartSingleThreadedCompilation] = (void*)&StartSingleThreadedCompilation;
    jitExports[CJAI_FinishSingleThreadedCompilation] = (void*)&FinishSingleThreadedCompilation;
    jitExports[CJAI_EmitDebugTypeInfo] = (void*)&SingleThreadedCompilationContext::EmitDebugTypeInfo;
    jitExports[CJAI_EmitDebugMethodDecl] = (void*)&SingleThreadedCompilationContext::EmitDebugMethodDecl;
    jitExports[CJAI_GetDataLayout] = (void*)&GetDataLayout;
    jitExports[CJAI_WriteBitcode] = (void*)&WriteBitcode;
    jitExports[CJAI_SelectManagedCallingConvention] = (void*)&SelectManagedCallingConvention;
    jitExports[CJAI_Count] = (void*)0x1234;

    for (int i = 0; i < CJAI_Count; i++)
    {
        assert(jitExports[i] != nullptr);
    }

    return 1;
}

//------------------------------------------------------------------------
// compCompileLlvm: Run the LLVM backend, which replaces the phases of the
// other targets after rationalization.
//
void Compiler::compCompileLlvm()
{
    assert(m_llvm != nullptr);
    if (compIsAsync())
    {
        // The async transformation is target-independent; it must run before lowering so that the state it
        // saves and restores is still expressed in terms of locals, not shadow stack slots.
        DoPhase(this, PHASE_ASYNC, &Compiler::TransformAsync);

        if (m_llvm->NeedsSingleEntryTryRegions())
        {
            // Resumption enters the try regions enclosing a suspension point from the side.
            DoPhase(this, PHASE_WASM_REPAIR_TRY_ENTRIES, &Compiler::fgWasmRepairTryEntries);
        }
    }

    DoPhase(this, PHASE_LOWER_LLVM, [this]() {
        m_llvm->Lower();
    });

    if (opts.OptimizationEnabled())
    {
        DoPhase(this, PHASE_DFS_BLOCKS3, &Compiler::fgDfsBlocksAndRemove);
        DoPhase(this, PHASE_COMPUTE_DOMINATORS, &Compiler::fgComputeDominators);

        DoPhase(this, PHASE_BUILD_SSA, [this]() {
            lvaComputeRefCounts(/* isRecompute */ true, /* setSlotNumbers */ false);
            fgSsaBuild();
        });
    }

    DoPhase(this, PHASE_ADD_VIRTUAL_UNWIND_FRAME, [this]() {
        return m_llvm->AddVirtualUnwindFrame();
    });

    DoPhase(this, PHASE_ALLOCATE_SHADOW_STACK, [this]() {
        m_llvm->Allocate();
    });

    // The common phase checks and dumps are no longer relevant past this point.
    //
    activePhaseChecks = PhaseChecks::CHECK_NONE;
    activePhaseDumps  = PhaseDumps::DUMP_NONE;

    DoPhase(this, PHASE_BUILD_LLVM, [this]() {
        m_llvm->Compile();
    });
}
