// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Win64 LLVM NativeFrames: EH and diagnostics must visit *active* frames.
// Reuse the GC's layout decoder. Neither an intact V4 cookie nor a valid
// unwind token proves that the activation which left it is still live.
#ifdef LLVM_REGISTER_ROOTS
extern "C" const uint8_t RhpLlvmDeferredTokensV1 = 1;
#endif

namespace
{
    bool LlvmTraceToken(uintptr_t token, size_t words, uintptr_t& method)
    {
        method = 0;
        if (token < AbsoluteFrameSizeLimit)
            return token == words;
        auto* runtime = GetRuntimeInstance();
        if (!runtime)
            return false;
        for (auto* e = runtime->GetTypeManagerList().GetHead(); e; e = e->m_pNext)
        {
            UnwindSections sections;
            sections.Init(e->m_pTypeManager);
            size_t slots;
            const uint8_t* map;
            if (ReadFrame(token, sections.Available(token), slots, map, method))
                return slots == words;
        }
        return false;
    }

    struct LlvmTrace
    {
        using Index = PhysicalScan::NativeIndex;
        using Layout = PhysicalScan::LayoutView;
        using Flags = PhysicalScan::RootLayout;
        Index index;
#ifdef LLVM_REGISTER_ROOTS
        LocalRootTable locals;
        bool sampling;
#endif
        uintptr_t sp, high, pc, bp = 0;
        const LlvmGcAnchor* outer;

        LlvmTrace(Thread* thread, uintptr_t* top, bool sampling)
            : sp(uintptr_t(top)), pc(0), outer(nullptr)
        {
#ifdef LLVM_REGISTER_ROOTS
            this->sampling = sampling;
#endif
            void *lo, *hi;
            thread->GetStackBounds(&lo, &hi);
            high = uintptr_t(hi);
            if ((sp & 15) || sp < uintptr_t(lo) + 8 || sp >= high)
                return;
            const auto& anchor = thread->GetLlvmAnchor();
            if (sampling && anchor.top == top && anchor.kind != LlvmGcAnchor::None)
            {
                outer = &anchor;
                pc = anchor.pc;
            }
            else
                pc = top[-1];
        }

        uintptr_t* Next(uintptr_t& method)
        {
            while (pc && sp < high)
            {
                const uint8_t* x = nullptr;
                uintptr_t function = 0;
                Layout layout{};
                auto* d = index.Find(pc, x, function, layout);
                PhysicalScan::Saves saves{};
                size_t fixed, saved;
                if (!x || (sp & 15) || !index.Unwind(x, fixed, saved, function, saves) || fixed >= high - sp)
                    return nullptr;
                if (!d && function != uintptr_t(&RhpResolveInterfaceDispatch))
                    return nullptr;
                size_t delta = x[3] & 0xf0;
                auto* hint = outer ? outer->StressToken() : nullptr;
                uintptr_t base = sp;
                if ((layout.flags & Flags::Variable) && x[3])
                {
                    if (hint && uintptr_t(hint) >= sp && uintptr_t(hint) <= high - 32 && !(uintptr_t(hint) & 7))
                        base = hint[2] - fixed;
                    else
                        base = bp - delta;
                    if (base < sp || base > high - fixed - 8 || (base & 15))
                        return nullptr;
                }
                uintptr_t end = base + fixed;
                bool reverse = (layout.flags & Flags::Reverse) != 0;
                uintptr_t* mark = nullptr;
                uintptr_t start = 0;
                if (layout.words)
                {
                    start = Index::Address(layout, sp, base + delta);
                    if (reverse)
                        start += sizeof(LlvmGcAnchor);
                    size_t words = size_t(layout.words) + (layout.tokenOnly ? 0 : 3) + (layout.flags >> 4);
                    if ((start & 7) || start < sp + 32 || start > end || words > (end - start) / 8)
                        return nullptr;
                    mark = reinterpret_cast<uintptr_t*>(start) + layout.words - 1;
                    if ((hint && hint != mark) ||
                        (!layout.tokenOnly && (mark[1] != uintptr_t(mark) || mark[2] != end ||
                            mark[3] != uintptr_t(&RhpLlvmNativeFramesV4))))
                        return nullptr;
                }
                if (reverse)
                {
                    // The return slot in a native interval may already have
                    // been reused. Resume at the published SP and PC together.
                    if (!mark || start < sp + sizeof(LlvmGcAnchor) ||
                        layout.words * sizeof(uintptr_t) < sizeof(ReversePInvokeFrame))
                        return nullptr;
                    auto* previous = reinterpret_cast<ReversePInvokeFrame*>(start)->m_savedPInvokeTransitionFrame;
                    pc = 0;
                    if (previous != TOP_OF_STACK_MARKER)
                    {
                        outer = reinterpret_cast<const LlvmGcAnchor*>(start) - 1;
                        sp = uintptr_t(previous);
                        if (outer->kind != LlvmGcAnchor::Native || outer->top != previous ||
                            (sp & 15) || sp <= end + 8 || sp >= high || uintptr_t(outer->slot) != sp - 8)
                            return nullptr;
                        pc = outer->pc;
                        bp = 0;
                    }
                }
                else
                {
                    if (saved != SIZE_MAX)
                        bp = *reinterpret_cast<uintptr_t*>(base + saved);
                    outer = nullptr;
                    sp = end + 8;
                    pc = *reinterpret_cast<uintptr_t*>(end);
                }
                // Some helpers only have a GC layout. Keep following their
                // physical callers, but expose only registered EH records.
#ifdef LLVM_REGISTER_ROOTS
                if (mark && layout.deferred)
                {
                    // EventPipe can walk a suspended thread. Only EH on the
                    // current thread needs an initialized frame in memory.
                    uintptr_t token = locals.DeferredToken(layout.method);
                    if (LlvmTraceToken(token, layout.words, method))
                    {
                        if (!sampling)
                            *mark = token;
                        return mark;
                    }
                    continue;
                }
#endif
                if (mark && *mark && LlvmTraceToken(*mark, layout.words, method))
                    return mark;
            }
            return nullptr;
        }
    };
}

uintptr_t* LlvmFindNativeFrame(Thread* thread, uintptr_t* top, uintptr_t* current)
{
    LlvmTrace trace(thread, top, false);
    uintptr_t method;
    while (auto* mark = trace.Next(method))
    {
        if (!current)
            return mark;
        if (mark == current)
            current = nullptr;
    }
    return nullptr;
}

void LlvmVisitNativeFrames(Thread* thread, uintptr_t* top, bool (*visit)(uintptr_t, void*), void* context)
{
    LlvmTrace trace(thread, top, true);
    uintptr_t method;
    while (trace.Next(method))
        if (method && !visit(method, context))
            break;
}
