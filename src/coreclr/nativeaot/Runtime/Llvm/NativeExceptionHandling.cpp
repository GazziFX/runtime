// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "CommonTypes.h"
#include "CommonMacros.h"

// Managed filters and catch selection run before the physical unwind. The native
// exception carries no object references. Each landing pad consumes it before
// entering managed code, so a finally can itself throw or trigger a collection.
#ifdef HOST_WINDOWS
static constexpr DWORD ManagedExceptionCode = 0xe0444c4d;

EXTERN_C LONG RhpLlvmExceptionFilter(EXCEPTION_POINTERS* pointers, void*)
{
    return pointers->ExceptionRecord->ExceptionCode == ManagedExceptionCode
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

#ifdef _M_X64
// The nonvolatile registers of a frame. "Gpr" is indexed by the register numbers of the
// unwind codes. Must match amd64/NativeExceptionHandling.asm.
struct NativeContext
{
    DWORD64 Gpr[16];
    DWORD64 Rip;
    DWORD64 Padding;
    M128A Xmm[10]; // xmm6 - xmm15.
};

static constexpr int RegisterRsp = 4;

EXTERN_C void RhpLlvmCaptureNonvolatileContext(NativeContext* pContext);
EXTERN_C DECLSPEC_NORETURN void RhpLlvmRestoreNonvolatileContext(NativeContext* pContext, size_t shadowStackPopCount, DWORD64 rax);

// The layout of the language specific data of "__C_specific_handler".
struct CScopeTableEntry
{
    ULONG BeginAddress;
    ULONG EndAddress;
    ULONG HandlerAddress;
    ULONG JumpTarget;
};

struct CScopeTable
{
    ULONG Count;
    CScopeTableEntry Entries[1];
};

union UnwindCode
{
    struct
    {
        BYTE CodeOffset;
        BYTE UnwindOp : 4;
        BYTE OpInfo : 4;
    };
    USHORT FrameOffset;
};

struct UnwindInfo
{
    BYTE Version : 3;
    BYTE Flags : 5;
    BYTE SizeOfProlog;
    BYTE CountOfCodes;
    BYTE FrameRegister : 4;
    BYTE FrameOffset : 4;
    UnwindCode Codes[1];
};

enum UnwindOp
{
    UWOP_PUSH_NONVOL = 0,
    UWOP_ALLOC_LARGE = 1,
    UWOP_ALLOC_SMALL = 2,
    UWOP_SET_FPREG = 3,
    UWOP_SAVE_NONVOL = 4,
    UWOP_SAVE_NONVOL_FAR = 5,
    UWOP_EPILOG = 6, // Version 2 only.
    UWOP_SAVE_XMM128 = 8,
    UWOP_SAVE_XMM128_FAR = 9,
};

extern "C" IMAGE_DOS_HEADER __ImageBase;

// The function table of this image, which has the runtime and all managed code.
static RUNTIME_FUNCTION* s_pFunctionTable;
static DWORD s_functionCount;

static void InitializeFunctionTable()
{
    BYTE* pImageBase = reinterpret_cast<BYTE*>(&__ImageBase);
    IMAGE_NT_HEADERS* pNtHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(pImageBase + __ImageBase.e_lfanew);
    IMAGE_DATA_DIRECTORY* pDirectory = &pNtHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    s_functionCount = pDirectory->Size / sizeof(RUNTIME_FUNCTION);
    s_pFunctionTable = reinterpret_cast<RUNTIME_FUNCTION*>(pImageBase + pDirectory->VirtualAddress);
}

static RUNTIME_FUNCTION* LookupFunction(DWORD rva)
{
    // The table is sorted by address.
    DWORD low = 0;
    DWORD high = s_functionCount;
    while (low < high)
    {
        DWORD middle = low + (high - low) / 2;
        RUNTIME_FUNCTION* pFunction = &s_pFunctionTable[middle];
        if (rva < pFunction->BeginAddress)
        {
            high = middle;
        }
        else if (rva >= pFunction->EndAddress)
        {
            low = middle + 1;
        }
        else
        {
            return pFunction;
        }
    }

    return nullptr;
}

// Unwinds a frame stopped at a call in the body of its function, like "RtlVirtualUnwind" does. Returns the
// unwind info, or null for what this does not handle: chained unwind info, unknown unwind codes, or a
// position in a prolog.
static UnwindInfo* UnwindFrame(DWORD64 imageBase, RUNTIME_FUNCTION* pFunction, NativeContext* pContext)
{
    UnwindInfo* pInfo = reinterpret_cast<UnwindInfo*>(imageBase + pFunction->UnwindData);
    if (((pInfo->Version != 1) && (pInfo->Version != 2)) || ((pInfo->Flags & UNW_FLAG_CHAININFO) != 0) ||
        ((pContext->Rip - imageBase - pFunction->BeginAddress) < pInfo->SizeOfProlog))
    {
        return nullptr;
    }

    DWORD64 frame = pContext->Gpr[RegisterRsp];
    if (pInfo->FrameRegister != 0)
    {
        frame = pContext->Gpr[pInfo->FrameRegister] - pInfo->FrameOffset * 16;
    }

    UnwindCode* pCodes = pInfo->Codes;
    for (unsigned i = 0; i < pInfo->CountOfCodes; i++)
    {
        UnwindCode code = pCodes[i];
        switch (code.UnwindOp)
        {
            case UWOP_PUSH_NONVOL:
                pContext->Gpr[code.OpInfo] = *reinterpret_cast<DWORD64*>(pContext->Gpr[RegisterRsp]);
                pContext->Gpr[RegisterRsp] += 8;
                break;
            case UWOP_ALLOC_LARGE:
                if (code.OpInfo == 0)
                {
                    pContext->Gpr[RegisterRsp] += pCodes[i + 1].FrameOffset * 8;
                    i += 1;
                }
                else
                {
                    pContext->Gpr[RegisterRsp] += pCodes[i + 1].FrameOffset + (pCodes[i + 2].FrameOffset << 16);
                    i += 2;
                }
                break;
            case UWOP_ALLOC_SMALL:
                pContext->Gpr[RegisterRsp] += code.OpInfo * 8 + 8;
                break;
            case UWOP_SET_FPREG:
                pContext->Gpr[RegisterRsp] = frame;
                break;
            case UWOP_SAVE_NONVOL:
                pContext->Gpr[code.OpInfo] = *reinterpret_cast<DWORD64*>(frame + pCodes[i + 1].FrameOffset * 8);
                i += 1;
                break;
            case UWOP_SAVE_NONVOL_FAR:
                pContext->Gpr[code.OpInfo] = *reinterpret_cast<DWORD64*>(
                    frame + pCodes[i + 1].FrameOffset + (pCodes[i + 2].FrameOffset << 16));
                i += 2;
                break;
            case UWOP_SAVE_XMM128:
                if (code.OpInfo < 6)
                {
                    return nullptr;
                }
                pContext->Xmm[code.OpInfo - 6] = *reinterpret_cast<M128A*>(frame + pCodes[i + 1].FrameOffset * 16);
                i += 1;
                break;
            case UWOP_SAVE_XMM128_FAR:
                if (code.OpInfo < 6)
                {
                    return nullptr;
                }
                pContext->Xmm[code.OpInfo - 6] = *reinterpret_cast<M128A*>(
                    frame + pCodes[i + 1].FrameOffset + (pCodes[i + 2].FrameOffset << 16));
                i += 2;
                break;
            case UWOP_EPILOG:
                if (pInfo->Version != 2)
                {
                    return nullptr;
                }
                break;
            default:
                return nullptr;
        }
    }

    DWORD64 rsp = pContext->Gpr[RegisterRsp];
    pContext->Rip = *reinterpret_cast<DWORD64*>(rsp);
    pContext->Gpr[RegisterRsp] = rsp + 8;
    return pInfo;
}

// Unwinds the native stack to the nearest managed landing pad without raising an
// OS exception. The managed first pass has already chosen the handler, and every
// managed landing pad is an SEH "__except" whose filter, "RhpLlvmExceptionFilter",
// accepts the managed exception. So the result of the OS dispatch is known in
// advance: unwind to the first frame with an active scope of that filter. Doing
// it here saves the kernel transitions of "RaiseException" and "NtContinue" and
// the two OS walks of the stack, which take most of the time of a throw.
//
// Returns only if a frame on the way would need the OS: a scope with another
// filter or a termination handler, another language handler (C++ code), a frame
// outside this image or with unwind info this does not handle, or the end of the
// stack. The caller then raises the exception as before, which gives the same
// result, just slower.
static __declspec(noinline) void UnwindToManagedLandingPad()
{
    if (s_pFunctionTable == nullptr)
    {
        InitializeFunctionTable();
    }

    DWORD64 imageBase = reinterpret_cast<DWORD64>(&__ImageBase);
    DWORD64 imageEnd = imageBase + reinterpret_cast<IMAGE_NT_HEADERS*>(imageBase + __ImageBase.e_lfanew)->OptionalHeader.SizeOfImage;

    NativeContext context;
    NativeContext frameContext;
    RhpLlvmCaptureNonvolatileContext(&context);

    // The return addresses skipped so far, which the CET shadow stack still holds.
    size_t unwoundFrameCount = 0;
    bool isFirstFrame = true;
    while (true)
    {
        if ((context.Rip < imageBase) || (context.Rip >= imageEnd))
        {
            return;
        }

        RUNTIME_FUNCTION* pFunction = LookupFunction(static_cast<DWORD>(context.Rip - imageBase));
        if (pFunction == nullptr)
        {
            // Managed code and the runtime have no leaf functions between the throw and its handler.
            return;
        }

        frameContext = context;
        UnwindInfo* pInfo = UnwindFrame(imageBase, pFunction, &context);
        if (pInfo == nullptr)
        {
            return;
        }

        // This frame's handler is a "/GS" cookie check, because of its buffers.
        if (!isFirstFrame && ((pInfo->Flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) != 0))
        {
            ULONG* pHandlerRva = reinterpret_cast<ULONG*>(&pInfo->Codes[(pInfo->CountOfCodes + 1) & ~1]);
            if ((imageBase + *pHandlerRva) != reinterpret_cast<DWORD64>(&__C_specific_handler))
            {
                return;
            }

            // Find the scope "__C_specific_handler" would pick, the same way it does.
            DWORD64 controlRva = frameContext.Rip - imageBase;
            CScopeTable* pScopeTable = reinterpret_cast<CScopeTable*>(pHandlerRva + 1);
            for (ULONG i = 0; i < pScopeTable->Count; i++)
            {
                CScopeTableEntry* pEntry = &pScopeTable->Entries[i];
                if ((controlRva < pEntry->BeginAddress) || (controlRva >= pEntry->EndAddress))
                {
                    continue;
                }

                if ((pEntry->JumpTarget == 0) ||
                    ((imageBase + pEntry->HandlerAddress) != reinterpret_cast<DWORD64>(&RhpLlvmExceptionFilter)))
                {
                    return;
                }

                // Resume like "RtlUnwindEx" would: in the frame's context, at the "__except" target, with the
                // exception code as the return value. The shadow stack also drops the return address of the
                // call below.
                frameContext.Rip = imageBase + pEntry->JumpTarget;
                RhpLlvmRestoreNonvolatileContext(&frameContext, unwoundFrameCount + 1, ManagedExceptionCode);
            }
        }

        isFirstFrame = false;
        unwoundFrameCount++;
    }
}
#endif // _M_X64
#else
// The Itanium landing pad matches the typeinfo for this type, not a catch-all.
struct LlvmManagedException {};
extern "C" void* __cxa_begin_catch(void*) noexcept;
extern "C" void __cxa_end_catch();

EXTERN_C void RhpLlvmEndCatch(void* exception)
{
    __cxa_begin_catch(exception);
    __cxa_end_catch();
}
#endif

EXTERN_C void RhpLlvmResumeException()
{
#ifdef HOST_WINDOWS
#ifdef _M_X64
    UnwindToManagedLandingPad();
#endif
    RaiseException(ManagedExceptionCode, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
    throw LlvmManagedException{};
#endif
}

FCIMPL0(void, RhpThrowNativeException)
{
    RhpLlvmResumeException();
}
FCIMPLEND

FCIMPL0(void, RhpReleaseNativeException)
{
    // The landing pad has already released the native exception.
}
FCIMPLEND
