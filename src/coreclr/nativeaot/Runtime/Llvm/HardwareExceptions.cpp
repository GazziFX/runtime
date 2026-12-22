// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "gcenv.h"
#include "thread.h"
#include "threadstore.h"
#include "threadstore.inl"
#include "thread.inl"

#ifdef HOST_UNIX
#include <signal.h>
#include <pthread.h>
#include "PalCreateDump.h"
#endif

#if defined(HOST_AMD64) && (defined(HOST_WINDOWS) || defined(TARGET_LINUX))
#include "FaultMap.inl"
#endif

// An unexpected hardware fault has no recovery edge. Only diagnose faults
// on attached threads running cooperatively.
static const char stackOverflow[] = "\nProcess is terminating due to StackOverflowException.\n";
static const char accessViolation[] = "\nProcess is terminating due to AccessViolationException.\n";
static const char arithmeticFault[] = "\nProcess is terminating due to a hardware arithmetic exception.\n";

static bool IsStackFault(Thread* thread, uintptr_t address)
{
    void* low;
    void* high;
    thread->GetStackBounds(&low, &high);
    uintptr_t limit = reinterpret_cast<uintptr_t>(low);
#ifdef LLVM_NATIVE_FRAMES
    constexpr size_t guardRange = 64 * 1024;
    return address - (limit - guardRange) < 2 * guardRange;
#else
    uintptr_t shadowEnd = reinterpret_cast<uintptr_t>(thread->GetShadowStackBottom()) +
        (reinterpret_cast<uintptr_t>(high) - limit);
    // A native frame may cross the low guard page before its first access.
    // The shadow stack grows upwards and ends in a page-aligned guard.
    constexpr size_t guardRange = 64 * 1024;
    return address - (limit - guardRange) < 2 * guardRange || address - shadowEnd < guardRange;
#endif
}

#ifdef HOST_WINDOWS
static bool IsHardwareFault(DWORD code)
{
    return code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_ACCESS_VIOLATION ||
        code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_INT_OVERFLOW;
}

static Thread* GetCooperativeThread()
{
    Thread* thread = ThreadStore::GetCurrentThreadIfAvailable();
    return thread != nullptr && thread->IsCurrentThreadInCooperativeMode() ? thread : nullptr;
}

// Vectored handlers run before any frame-based handler, so only act on the implicit
// checks of managed code: the fault map lists the exact IP of each of them.
static LONG WINAPI RecoverFault(PEXCEPTION_POINTERS exception)
{
#ifdef HOST_AMD64
    auto record = exception->ExceptionRecord;
    DWORD code = record->ExceptionCode;
    bool divide = code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_INT_OVERFLOW;
    if ((divide || (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
                    record->ExceptionInformation[0] == 0 && record->ExceptionInformation[1] < 4096)) &&
        GetCooperativeThread() != nullptr)
    {
        uintptr_t recovery = GetLlvmFaultRecovery(exception->ContextRecord->Rip, divide);
        if (recovery != 0)
        {
            exception->ContextRecord->Rip = recovery;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

// Native code can handle its own faults, even in cooperative mode (for example, a
// SuppressGCTransition P/Invoke). Diagnose only those that no handler claimed.
static LPTOP_LEVEL_EXCEPTION_FILTER previousFilter;

static LONG WINAPI HandleUnhandledFault(PEXCEPTION_POINTERS exception)
{
    auto record = exception->ExceptionRecord;
    DWORD code = record->ExceptionCode;
    Thread* thread = IsHardwareFault(code) ? GetCooperativeThread() : nullptr;
    if (thread == nullptr)
        return previousFilter != nullptr ? previousFilter(exception) : EXCEPTION_CONTINUE_SEARCH;

    const char* message = arithmeticFault;
    if (code == EXCEPTION_STACK_OVERFLOW)
        message = stackOverflow;
    else if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR)
        message = record->NumberParameters >= 2 && IsStackFault(thread, record->ExceptionInformation[1])
            ? stackOverflow : accessViolation;

    PalPrintFatalError(message);
    RaiseFailFastException(record, exception->ContextRecord, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

bool InitializeLlvmHardwareExceptions()
{
    if (AddVectoredExceptionHandler(1, RecoverFault) == nullptr)
        return false;
    previousFilter = SetUnhandledExceptionFilter(HandleUnhandledFault);
    return true;
}

void InitializeLlvmExceptionStack()
{
    // Reserve room to print the diagnostic even if a native prologue overflows.
    ULONG guarantee = 32 * 1024;
    SetThreadStackGuarantee(&guarantee);
}

void DestroyLlvmExceptionStack()
{
}
#else
static struct sigaction previousSegv, previousBus, previousFpe;
static thread_local stack_t t_exceptionStack;

static void HandleFault(int signal, siginfo_t* info, void* context)
{
    Thread* thread = ThreadStore::GetCurrentThreadIfAvailableAsyncSafe();
    if (info->si_code > 0 && thread != nullptr && thread->IsCurrentThreadInCooperativeMode())
    {
#if defined(HOST_AMD64) && defined(TARGET_LINUX)
        bool divide = signal == SIGFPE && (info->si_code == FPE_INTDIV || info->si_code == FPE_INTOVF);
        if (divide || (signal == SIGSEGV && (info->si_code == SEGV_MAPERR || info->si_code == SEGV_ACCERR) &&
                       reinterpret_cast<uintptr_t>(info->si_addr) < 4096))
        {
            auto& ip = static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP];
            uintptr_t recovery = GetLlvmFaultRecovery(ip, divide);
            if (recovery != 0)
            {
                ip = recovery;
                return;
            }
        }
#endif

        const char* message = signal == SIGFPE ? arithmeticFault :
            IsStackFault(thread, reinterpret_cast<uintptr_t>(info->si_addr)) ? stackOverflow : accessViolation;
        PalPrintFatalError(message);
        PalCreateCrashDumpIfEnabled(signal, info, context);
        abort();
    }

    // Preserve native handlers for P/Invokes, unattached threads and externally
    // sent signals. Redeliver default actions instead of retrying a fault.
    const struct sigaction* previous = signal == SIGSEGV ? &previousSegv : signal == SIGBUS ? &previousBus : &previousFpe;
    if (previous->sa_handler == SIG_DFL)
    {
        // Apply the default action to this delivery only. A debugger can suppress the
        // signal and let the process continue, which must not lose this handler: later
        // managed faults would no longer become exceptions. Everything used here is
        // async-signal-safe.
        struct sigaction ours;
        sigset_t unblock, mask;
        if (sigaction(signal, previous, &ours) != 0)
            return;
        sigemptyset(&unblock);
        sigaddset(&unblock, signal);
        // The signal is blocked inside the handler. Unblock it so raise delivers it
        // synchronously instead of leaving it pending until the handler returns.
        pthread_sigmask(SIG_UNBLOCK, &unblock, &mask);
        raise(signal);
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        sigaction(signal, &ours, nullptr);
    }
    else if (previous->sa_handler != SIG_IGN)
    {
        if ((previous->sa_flags & SA_SIGINFO) != 0)
            previous->sa_sigaction(signal, info, context);
        else
            previous->sa_handler(signal);
    }
}

static bool InstallHandler(int signal, struct sigaction* previous)
{
    if (sigaction(signal, nullptr, previous) != 0)
        return false;
    struct sigaction action = {};
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    action.sa_sigaction = HandleFault;
    action.sa_mask = previous->sa_mask;
    return sigaction(signal, &action, previous) == 0;
}

bool InitializeLlvmHardwareExceptions()
{
    if (!InstallHandler(SIGSEGV, &previousSegv))
        return false;
    if (InstallHandler(SIGBUS, &previousBus))
    {
        if (InstallHandler(SIGFPE, &previousFpe))
            return true;
        sigaction(SIGBUS, &previousBus, nullptr);
    }
    sigaction(SIGSEGV, &previousSegv, nullptr);
    return false;
}

void InitializeLlvmExceptionStack()
{
    // Respect an alternate stack supplied by a native host.
    stack_t current;
    if (sigaltstack(nullptr, &current) != 0 || (current.ss_flags & SS_DISABLE) == 0)
        return;
    size_t size = SIGSTKSZ;
    if (size < 64 * 1024)
        size = 64 * 1024;
    t_exceptionStack.ss_sp = PalVirtualAlloc(size, PAGE_READWRITE);
    t_exceptionStack.ss_size = size;
    if (t_exceptionStack.ss_sp == nullptr || sigaltstack(&t_exceptionStack, nullptr) != 0)
        RhFailFast();
}

void DestroyLlvmExceptionStack()
{
    if (t_exceptionStack.ss_sp == nullptr)
        return;
    stack_t current;
    if (sigaltstack(nullptr, &current) != 0)
        return;
    if (current.ss_sp == t_exceptionStack.ss_sp)
    {
        stack_t disabled = {};
        disabled.ss_flags = SS_DISABLE;
        if (sigaltstack(&disabled, nullptr) != 0)
            return;
    }
    PalVirtualFree(t_exceptionStack.ss_sp, t_exceptionStack.ss_size);
    t_exceptionStack.ss_sp = nullptr;
}
#endif
