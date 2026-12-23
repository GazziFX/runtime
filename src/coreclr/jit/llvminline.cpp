// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "llvm.h"
#include "llvmconsole.h"

// TODO-LLVM-Upstream: figure out how to fix these warnings in LLVM headers.
#pragma warning(push)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
// PAL annotations collide with identifiers in the standard library.
#pragma push_macro("__valid")
#undef __valid
#include "llvm/ADT/MapVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#pragma pop_macro("__valid")
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#pragma warning(pop)
#include "llvmjitassert.h"

// Use the offsets checked by the target runtime's AsmOffsetsVerify.cpp. The compiler
// process and the target may have different pointer widths.
namespace
{
#pragma push_macro("HOST_64BIT")
#undef HOST_64BIT
#ifdef TARGET_64BIT
#define HOST_64BIT 1
#endif
#define PLAT_ASM_OFFSET(value, cls, member) constexpr unsigned cls##_##member = 0x##value;
#define PLAT_ASM_SIZEOF(value, cls)
#define PLAT_ASM_CONST(value, name) constexpr unsigned Offset_##name = 0x##value;
#include "../nativeaot/Runtime/AsmOffsets.h"
#undef PLAT_ASM_CONST
#undef PLAT_ASM_SIZEOF
#undef PLAT_ASM_OFFSET
#pragma pop_macro("HOST_64BIT")

// Emit each fast path once per module. Clang inlines it at the original call or invoke,
// preserving the caller's unwind destination and keeping the uncommon path out of line.
class RuntimeHelpers
{
    Module& module;
    const llvm::DenseMap<Value*, unsigned>& compactSizes;
    llvm::IRBuilder<> ir;
    Type* ptr;
    Type* objectPtr;
    llvm::IntegerType* sizeType;
    llvm::SmallVector<std::pair<llvm::CallBase*, Function*>, 0> threadCalls;

    llvm::BasicBlock* block(Function* fn, const char* name)
    {
        return llvm::BasicBlock::Create(module.getContext(), name, fn);
    }

    Value* offset(Value* base, unsigned bytes)
    {
        return ir.CreateConstGEP1_64(ir.getInt8Ty(), base, bytes);
    }

    Value* threadStorage()
    {
        auto* storage = llvm::cast<llvm::GlobalVariable>(
            module.getOrInsertGlobal("tls_CurrentThread", llvm::ArrayType::get(ir.getInt8Ty(), 0)));
        storage->setThreadLocal(true);
        return storage;
    }

    // The current thread, passed by "passThread" as the last argument of the helper being emitted.
    Value* thread()
    {
        Function* fn = ir.GetInsertBlock()->getParent();
        return fn->getArg(static_cast<unsigned>(fn->arg_size() - 1));
    }

    Function* redirect(Function* helper, bool takesThread = false, bool redirectAll = true, bool shareAllocations = false)
    {
        FunctionType* type = helper->getFunctionType();
        if (takesThread)
        {
            llvm::SmallVector<Type*, 4> params(type->params());
            params.push_back(ptr);
            type = FunctionType::get(type->getReturnType(), params, false);
        }
        Function* fn = Function::Create(type, Function::InternalLinkage, helper->getName() + ".inline", &module);
        fn->addFnAttr(llvm::Attribute::AlwaysInline);
        auto isCall = [helper](llvm::Use& use) {
            auto* call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
            return (call != nullptr) && call->isCallee(&use) && (call->getCalledFunction() == helper);
        };
        if (redirectAll && takesThread)
        {
            llvm::DenseMap<Function*, unsigned> sites;
            if (shareAllocations)
            {
                for (llvm::Use& use : helper->uses())
                {
                    if (isCall(use))
                        sites[llvm::cast<llvm::CallBase>(use.getUser())->getFunction()]++;
                }
            }
            for (llvm::Use& use : helper->uses())
            {
                if (isCall(use))
                {
                    auto* call = llvm::cast<llvm::CallBase>(use.getUser());
                    Function* caller = call->getFunction();
                    // Share repeated expansions in size builds. Keep the inline
                    // fast path for isolated allocations and hot callers.
                    if (shareAllocations && caller->hasOptSize() && !caller->hasFnAttribute(llvm::Attribute::Hot) &&
                        sites.lookup(caller) >= 2)
                        continue;
                    threadCalls.push_back({call, fn});
                }
            }
        }
        else if (redirectAll)
        {
            helper->replaceUsesWithIf(fn, isCall);
        }
        ir.SetInsertPoint(block(fn, "entry"));
        return fn;
    }

    // A backend materializes a thread-local address in every block that names the variable, which with
    // "-mtp=soft" is a call to __aeabi_read_tp each time. Compute it once per caller instead, in the nearest
    // block that dominates all of the caller's helper calls: a method that allocates only on a rare path
    // does not pay on its common one, and LLVM still hoists it out of a loop.
    void passThread()
    {
        if (threadCalls.empty())
        {
            return;
        }
        Value* storage = threadStorage();

        llvm::MapVector<Function*, llvm::SmallVector<std::pair<llvm::CallBase*, Function*>, 4>> callers;
        for (auto& threadCall : threadCalls)
        {
            callers[threadCall.first->getFunction()].push_back(threadCall);
        }
        for (auto& [caller, calls] : callers)
        {
            llvm::DominatorTree dominators(*caller);
            llvm::BasicBlock* home = nullptr;
            for (auto& [call, fn] : calls)
            {
                llvm::BasicBlock* site = call->getParent();
                if (dominators.isReachableFromEntry(site))
                {
                    home = (home == nullptr) ? site : dominators.findNearestCommonDominator(home, site);
                }
            }
            if (home == nullptr)
            {
                home = &caller->getEntryBlock();
            }
            // An EH pad has to stay first in its block and a catchswitch block takes no other instruction, so move
            // up to the nearest dominator that is not a pad. This leaves only the pad's block, not its funclet.
            while (home->isEHPad())
            {
                home = dominators.getNode(home)->getIDom()->getBlock();
            }
            ir.SetInsertPoint(home, home->getFirstInsertionPt());
            Value* currentThread = ir.CreateThreadLocalAddress(storage);

            for (auto& [call, fn] : calls)
            {
                llvm::SmallVector<Value*, 4> args(call->args());
                args.push_back(currentThread);
                llvm::SmallVector<llvm::OperandBundleDef, 1> bundles;
                call->getOperandBundlesAsDefs(bundles);
                llvm::CallBase* replacement;
                if (auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(call))
                {
                    replacement = llvm::InvokeInst::Create(fn, invoke->getNormalDest(), invoke->getUnwindDest(), args,
                                                           bundles, "", call->getIterator());
                }
                else
                {
                    auto* plainCall = llvm::CallInst::Create(fn, args, bundles, "", call->getIterator());
                    plainCall->setTailCallKind(llvm::cast<llvm::CallInst>(call)->getTailCallKind());
                    replacement = plainCall;
                }
                replacement->setCallingConv(call->getCallingConv());
                replacement->setAttributes(call->getAttributes());
                replacement->copyMetadata(*call);
                replacement->takeName(call);
                call->replaceAllUsesWith(replacement);
                call->eraseFromParent();
            }
        }
    }

    // Fuse resolution and the following indirect call only when the two calls
    // share a shadow frame. This keeps the caller's live roots available during
    // a cache miss. An intervening exception check or a reload must stay put.
    void dispatch()
    {
        Function* resolver = module.getFunction("RhpResolveInterfaceDispatch");
        const auto& triple = module.getTargetTriple();
        if ((resolver == nullptr) || !(triple.isX86_64() || triple.isAArch64()))
        {
            return;
        }

        llvm::SmallVector<llvm::CallInst*, 16> sites;
        for (auto* user : resolver->users())
        {
            auto* site = llvm::dyn_cast<llvm::CallInst>(user);
            if ((site != nullptr) && (site->getCalledFunction() == resolver) && site->hasOneUse() && (site->arg_size() == 3) &&
                llvm::isa<llvm::GlobalVariable>(site->getArgOperand(2)))
            {
                sites.push_back(site);
            }
        }

        for (auto* site : sites)
        {
            auto* call = llvm::dyn_cast<llvm::CallInst>(*site->user_begin());
            if ((call == nullptr) || (call->getCalledOperand() != site) || (call->getParent() != site->getParent()) ||
                (call->arg_size() < 2) || (call->getArgOperand(1) != site->getArgOperand(1)) ||
                (call->getCallingConv() != llvm::CallingConv::C) || call->getFunctionType()->isVarArg() ||
                call->hasOperandBundles() || site->hasOperandBundles())
            {
                continue;
            }

            Value* frame = site->getArgOperand(0);
            Value* nextFrame = call->getArgOperand(0);
            if (frame != nextFrame)
            {
                auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(frame);
                auto* next = llvm::dyn_cast<llvm::GetElementPtrInst>(nextFrame);
                if ((gep == nullptr) || (next == nullptr) || !gep->isIdenticalTo(next))
                {
                    continue;
                }
            }
            auto* following = site->getNextNode();
            if ((following != call) && ((following != nextFrame) || (following->getNextNode() != call)))
            {
                continue;
            }

            Value* cell = site->getArgOperand(2);
            FunctionType* type = call->getFunctionType();
            auto* stub = Function::Create(type, Function::InternalLinkage, cell->getName() + ".dispatch", &module);
            stub->setAttributes(call->getAttributes());
            stub->addFnAttr(llvm::Attribute::NoInline);
            stub->setUWTableKind(llvm::UWTableKind::Sync);
            auto* hit = block(stub, "hit");
            auto* cached = block(stub, "cached");
            auto* miss = block(stub, "miss");
            auto* tail = block(stub, "tail");
            ir.SetInsertPoint(hit);
            // DispatchCell publishes its code pointer before the matching type.
            auto* mt = ir.CreateLoad(ptr, cell);
            mt->setAtomic(llvm::AtomicOrdering::Acquire);
            auto* obj = stub->getArg(1);
            ir.CreateCondBr(ir.CreateICmpEQ(mt, ir.CreateLoad(ptr, obj)), cached, miss);
            ir.SetInsertPoint(cached);
            Value* code = ir.CreateLoad(ptr, offset(cell, TARGET_POINTER_SIZE));
            ir.CreateBr(tail);
            ir.SetInsertPoint(miss);
            Value* resolved = ir.CreateCall(resolver, {stub->getArg(0), obj, cell});
            ir.CreateBr(tail);
            ir.SetInsertPoint(tail);
            auto* target = ir.CreatePHI(ptr, 2);
            target->addIncoming(code, cached);
            target->addIncoming(resolved, miss);
            llvm::SmallVector<Value*, 8> args;
            for (auto& arg : stub->args())
            {
                args.push_back(&arg);
            }
            auto* transfer = ir.CreateCall(type, target, args);
            transfer->setAttributes(call->getAttributes());
            transfer->setTailCallKind(llvm::CallInst::TCK_MustTail);
            if (type->getReturnType()->isVoidTy())
            {
                ir.CreateRetVoid();
            }
            else
            {
                ir.CreateRet(transfer);
            }
            call->setCalledFunction(stub);
            site->eraseFromParent();
        }
    }

#ifdef TARGET_64BIT
    // See Runtime/Llvm/PInvoke.cpp. Keep attachment, unusual alignments and
    // suspension in the runtime. Windows orders publication of cooperative
    // mode against the trap check with the suspender's process-wide barrier.
    void reverseTransition()
    {
        Function* helper = module.getFunction("RhpReversePInvoke");
        if (!helper || !helper->isDeclaration() ||
            helper->getFunctionType() != FunctionType::get(ptr, {sizeType}, false))
            return;

        Function* fn = redirect(helper);
        auto* enter = block(fn, "enter");
        auto* restore = block(fn, "restore");
        auto* slow = block(fn, "slow");
        auto* done = block(fn, "done");
        auto* likely = llvm::MDBuilder(module.getContext()).createBranchWeights(1024, 1);
        Value* current = ir.CreateThreadLocalAddress(threadStorage());
        Value* slot = offset(current, Thread_m_pTransitionFrame);
        Value* previous = ir.CreateLoad(ptr, slot, true);
        Value* noAlignment = ir.CreateIsNull(fn->getArg(0));
        ir.CreateCondBr(ir.CreateAnd(noAlignment, ir.CreateIsNotNull(previous)), enter, slow, likely);

        ir.SetInsertPoint(enter);
        // TOP_OF_STACK_MARKER denotes a thread with no managed caller.
        auto* marker = llvm::ConstantExpr::getIntToPtr(llvm::ConstantInt::getAllOnesValue(sizeType), ptr);
        Value* bottom = ir.CreateLoad(ptr, offset(current, Thread_m_pShadowStackBottom));
        Value* frame = ir.CreateSelect(ir.CreateICmpEQ(previous, marker), bottom, previous);
        ir.CreateStore(previous, offset(frame, ReversePInvokeFrame_m_savedPInvokeTransitionFrame));
        ir.CreateStore(llvm::Constant::getNullValue(ptr), slot, true)->setAtomic(llvm::AtomicOrdering::Release);
        auto* trap = module.getOrInsertGlobal("RhpTrapThreads", ir.getInt32Ty());
        // Keep managed accesses between the trap check and the switch
        // back to preemptive mode even after inlining and scheduling.
        auto* flags = ir.CreateLoad(ir.getInt32Ty(), trap, true);
        flags->setAtomic(llvm::AtomicOrdering::Acquire);
        ir.CreateCondBr(ir.CreateIsNull(ir.CreateAnd(flags, 1)), done, restore, likely);

        ir.SetInsertPoint(restore);
        ir.CreateStore(previous, slot, true);
        ir.CreateBr(slow);
        ir.SetInsertPoint(slow);
        ir.CreateRet(ir.CreateCall(helper, {fn->getArg(0)}));
        ir.SetInsertPoint(done);
        ir.CreateRet(frame);
    }

    void reverseTransitionReturn()
    {
        Function* helper = module.getFunction("RhpReversePInvokeReturn");
        if (!helper || !helper->isDeclaration() ||
            helper->getFunctionType() != FunctionType::get(ir.getVoidTy(), {ptr}, false))
            return;

        Function* fn = redirect(helper);
        Value* saved = offset(fn->getArg(0), ReversePInvokeFrame_m_savedPInvokeTransitionFrame);
        Value* current = ir.CreateThreadLocalAddress(threadStorage());
        auto* leave = ir.CreateStore(ir.CreateLoad(ptr, saved), offset(current, Thread_m_pTransitionFrame), true);
        leave->setAtomic(llvm::AtomicOrdering::Release);
        ir.CreateRetVoid();
    }
#endif

    // See Thread::InlinePInvoke and InlinePInvokeReturn. The suspender issues the
    // process-wide barrier. Publish cooperative mode before reading the trap flag.
    void transition(StringRef name, bool returning)
    {
        Function* helper = module.getFunction(name);
        if ((helper == nullptr) || !helper->isDeclaration() ||
            (helper->getFunctionType() != FunctionType::get(ir.getVoidTy(), {ptr}, false)))
        {
            return;
        }
        Function* fn = redirect(helper, /* takesThread */ true);
        Value* frame = fn->getArg(0);
        Value* value = returning ? llvm::Constant::getNullValue(ptr) : frame;
        ir.CreateStore(value, offset(thread(), Thread_m_pTransitionFrame), true);
        if (returning)
        {
            auto* trap = module.getOrInsertGlobal("RhpTrapThreads", ir.getInt32Ty());
            auto* flags = ir.CreateLoad(ir.getInt32Ty(), trap, true);
            auto* wait = block(fn, "wait");
            auto* done = block(fn, "done");
            ir.CreateCondBr(ir.CreateIsNotNull(ir.CreateAnd(flags, 1)), wait, done);
            ir.SetInsertPoint(wait);
            auto slow = module.getOrInsertFunction("RhpWaitForGC2", ir.getVoidTy(), ptr);
            ir.CreateCall(slow, frame);
            ir.CreateBr(done);
            ir.SetInsertPoint(done);
        }
        ir.CreateRetVoid();
    }

    // TODO-LLVM: IR copy of the runtime allocation helper, kept in sync by hand; remove once the helper bitcode
    // can be inlined directly. See issue #400.
    // Mirror Runtime/Llvm/AllocFast.cpp. Finalizable and specially aligned objects
    // retain their dedicated helpers. Never advance alloc_ptr on a failing allocation.
    void allocation(StringRef name, bool array)
    {
        Function* helper = module.getFunction(name);
        FunctionType* signature = array ? FunctionType::get(objectPtr, {ptr, ptr, sizeType}, false)
                                        : FunctionType::get(objectPtr, {ptr, ptr}, false);
        if ((helper == nullptr) || !helper->isDeclaration() || (helper->getFunctionType() != signature))
        {
            return;
        }
        // Group direct EEType references by physical size. Retarget only the
        // original sites so the specialized slow paths still call the runtime.
        const auto& triple = module.getTargetTriple();
        bool share = (JitConfig.LlvmConsoleOz() != 0) &&
                     (IsHorizonTarget(triple, true) || (JitConfig.LlvmMovableCode() != 0));
        Function* fn = redirect(helper, /* takesThread */ true, /* redirectAll */ true, share);
        if (!array && !compactSizes.empty())
        {
            llvm::DenseMap<unsigned, Function*> stubs;
            for (auto& [call, target] : threadCalls)
            {
                unsigned bytes = (target == fn) ? compactSizes.lookup(call->getArgOperand(1)) : 0;
                if (bytes == 0)
                    continue;
                Function*& stub = stubs[bytes];
                if (stub == nullptr)
                {
                    llvm::IRBuilderBase::InsertPointGuard guard(ir);
                    stub = redirect(helper, /* takesThread */ true, /* redirectAll */ false);
                    allocationBody(helper, stub, false, bytes);
                }
                target = stub;
            }
        }
        allocationBody(helper, fn, array, 0);
    }

    void allocationBody(Function* helper, Function* fn, bool array, unsigned fixedSize)
    {
        if (objectPtr != ptr)
        {
            // The allocation slow edge has the original managed ABI. Lower
            // both edges in nativeAbi before the wrapper is inlined by O2.
            fn->addFnAttr("dotnet.inline-allocator");
            fn->addFnAttr("dotnet.native-size", "0");
            fn->addParamAttr(0, llvm::Attribute::get(module.getContext(), "dotnet.shadow"));
        }
        Value* mt = fn->getArg(1);
        auto* slow = block(fn, "slow");
        auto* fast = block(fn, "fast");
        Value* bytes = fixedSize ? llvm::ConstantInt::get(sizeType, fixedSize)
                                 : ir.CreateZExtOrTrunc(ir.CreateLoad(ir.getInt32Ty(), offset(mt, MethodTable_m_uBaseSize)), sizeType);
        // Only non-finalizable objects reach these helpers. EEType sizes
        // still describe the logical layout used by GC series and frozen data.
        if (!fixedSize && JitConfig.JitCompactObjectHeaders() != 0)
            bytes = ir.CreateSub(bytes, llvm::ConstantInt::get(sizeType, TARGET_POINTER_SIZE));
        if (array)
        {
            Value* count = fn->getArg(2);
            // Handle negative counts, large arrays and 32-bit multiplication overflow in the runtime.
            auto* valid = block(fn, "valid");
            ir.CreateCondBr(ir.CreateICmpULE(count, llvm::ConstantInt::get(sizeType, TARGET_POINTER_SIZE == 8 ? INT32_MAX : 0x10000)),
                            valid, slow);
            ir.SetInsertPoint(valid);
            // TODO-LLVM: reads the component size through the flags word; remove once the GC and MethodTable layout
            // support big-endian targets. See issue #396.
            // The component size is the low half of m_uFlags, which a big-endian target stores second.
            Value* flags = ir.CreateLoad(ir.getInt32Ty(), offset(mt, MethodTable_m_uFlags));
            Value* component = ir.CreateTrunc(flags, ir.getInt16Ty());
            bytes = ir.CreateAdd(bytes, ir.CreateMul(count, ir.CreateZExt(component, sizeType)));
            Value* rounded = ir.CreateAdd(bytes, llvm::ConstantInt::get(sizeType, TARGET_POINTER_SIZE - 1));
            bytes = ir.CreateAnd(rounded, -TARGET_POINTER_SIZE);
        }

        Value* context = offset(thread(), Thread_m_eeAllocContext + ee_alloc_context_m_rgbAllocContextBuffer);
        Value* allocPtr = offset(context, gc_alloc_context_alloc_ptr);
        Value* obj = ir.CreateLoad(ptr, allocPtr);
        Value* limit = ir.CreateLoad(ptr, offset(context, gc_alloc_context_alloc_limit));
        Value* remaining = ir.CreateSub(ir.CreatePtrToInt(limit, sizeType), ir.CreatePtrToInt(obj, sizeType));
        ir.CreateCondBr(ir.CreateICmpUGE(remaining, bytes), fast, slow);
        ir.SetInsertPoint(fast);
        ir.CreateStore(ir.CreateGEP(ir.getInt8Ty(), obj, bytes), allocPtr);
        ir.CreateStore(mt, obj);
        if (array)
        {
            ir.CreateStore(ir.CreateTruncOrBitCast(fn->getArg(2), ir.getInt32Ty()), offset(obj, Array_m_Length));
        }
        // The bump pointer is not an object until initialization completes.
        ir.CreateRet(objectPtr == ptr ? obj : ir.CreateAddrSpaceCast(obj, objectPtr));

        ir.SetInsertPoint(slow);
        llvm::SmallVector<Value*, 3> args;
        for (auto& arg : helper->args())
        {
            args.push_back(fn->getArg(arg.getArgNo()));
        }
        auto* result = ir.CreateCall(helper, args);
        if (objectPtr != ptr)
            result->addFnAttr(llvm::Attribute::get(module.getContext(), "dotnet.managed-edge"));
        ir.CreateRet(result);
    }

    // Tell LLVM that the access is to a known region of memory (see "LlvmMemoryRegion").
    template <typename T>
    T* inRegion(T* access, LlvmMemoryRegion region)
    {
        access->setMetadata(llvm::LLVMContext::MD_tbaa, GetMemoryRegionTag(module.getContext(), region));
        return access;
    }

    // Like the native barriers, which read the bounds and tables without any ordering, these are plain
    // loads: the GC changes them only while the managed threads are suspended, and LLVM can then reuse
    // them within a method between safe points.
    Value* loadTable(StringRef name)
    {
        return inRegion(ir.CreateLoad(ptr, module.getOrInsertGlobal(name, ptr)), LlvmMemoryRegion::GcTable);
    }

    Value* inRange(Value* address, StringRef low, StringRef high)
    {
        Value* first = loadTable(low);
        Value* last = loadTable(high);
        return ir.CreateAnd(ir.CreateICmpUGE(address, first), ir.CreateICmpULT(address, last));
    }

    Value* tableByte(Value* table, Value* address, unsigned shift)
    {
        return ir.CreateGEP(ir.getInt8Ty(), table, ir.CreateLShr(ir.CreatePtrToInt(address, sizeType), shift));
    }

    void markWriteWatch(Value* table, Value* dst, llvm::BasicBlock* mark, llvm::BasicBlock* next)
    {
        Value* entry = tableByte(table, dst, 12);
        ir.CreateCondBr(ir.CreateIsNull(inRegion(ir.CreateLoad(ir.getInt8Ty(), entry), LlvmMemoryRegion::GcCard)),
                        mark, next);
        ir.SetInsertPoint(mark);
        inRegion(ir.CreateStore(ir.getInt8(0xff), entry), LlvmMemoryRegion::GcCard);
        ir.CreateBr(next);
    }

    void markCard(Value* address, Value* dst)
    {
        inRegion(ir.CreateStore(ir.getInt8(0xff), address), LlvmMemoryRegion::GcCard);
#ifdef TARGET_64BIT
        Value* bundle = tableByte(loadTable("g_card_bundle_table"), dst, 21);
        inRegion(ir.CreateStore(ir.getInt8(0xff), bundle), LlvmMemoryRegion::GcCard);
#endif
    }

    Function* createBarrierUpdate(StringRef name)
    {
        auto* type = FunctionType::get(ir.getVoidTy(), {ptr, ptr}, false);
        Function* fn = Function::Create(type, Function::InternalLinkage, name, &module);
        fn->addFnAttr(llvm::Attribute::NoInline);
        fn->addFnAttr(llvm::Attribute::Cold);
        if (objectPtr != ptr)
            fn->addFnAttr("gc-leaf-function");
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        ir.SetInsertPoint(block(fn, "entry"));
        return fn;
    }

    // One pair per module, shared by checked, unchecked and array stores. These
    // are leaf functions: no suspension, allocation or second reference store.
    Function* barrierUpdate(bool watch)
    {
        StringRef name = watch ? "RhpAssignRef.watch" : "RhpAssignRef.dirty";
        if (Function* existing = module.getFunction(name))
        {
            return existing;
        }
        llvm::IRBuilderBase::InsertPointGuard guard(ir);
        Function* fn = createBarrierUpdate(name);
        if (watch)
        {
            auto* done = block(fn, "done");
            markWriteWatch(fn->getArg(0), fn->getArg(1), block(fn, "mark"), done);
            ir.SetInsertPoint(done);
        }
        else
        {
            markCard(fn->getArg(0), fn->getArg(1));
        }
        ir.CreateRetVoid();
        return fn;
    }

    Value* cardAddress(Value* dst)
    {
        Value* cardByte = ir.CreateLShr(ir.CreatePtrToInt(dst, sizeType), Offset_LOG2_CLUMP_SIZE);
        if (JitConfig.JitBigEndian() != 0)
        {
            // TODO-LLVM: swaps the card byte within its word; remove once the GC and MethodTable layout support big-
            // endian targets. See issue #396.
            // The GC reads the card table as uint32_t words with the first card in bit 0, so a
            // big-endian target keeps the card bytes of each word in reverse order.
            cardByte = ir.CreateXor(cardByte, sizeof(uint32_t) - 1);
        }
        return ir.CreateGEP(ir.getInt8Ty(), loadTable("g_card_table"), cardByte);
    }

    Value* cardIsDirty(Value* address)
    {
        Value* state = inRegion(ir.CreateLoad(ir.getInt8Ty(), address), LlvmMemoryRegion::GcCard);
        return ir.CreateICmpEQ(state, ir.getInt8(0xff));
    }

    void emitUpdates(Function* fn, Value* dst, Value* ref, llvm::BasicBlock* done, bool split)
    {
#ifdef TARGET_64BIT
        auto* watch = block(fn, "watch");
        auto* mark = split ? nullptr : block(fn, "mark");
        auto* check = block(fn, "check");
        Value* table = loadTable("g_write_watch_table");
        ir.CreateCondBr(ir.CreateIsNotNull(table), watch, check,
                        split ? llvm::MDBuilder(module.getContext()).createBranchWeights(1, 32) : nullptr);
        ir.SetInsertPoint(watch);
        if (split)
        {
            ir.CreateCall(barrierUpdate(true), {table, dst});
            ir.CreateBr(check);
        }
        else
        {
            markWriteWatch(table, dst, mark, check);
        }
        ir.SetInsertPoint(check);
#endif
        auto* card = block(fn, "card");
        auto* dirty = block(fn, "dirty");
        ir.CreateCondBr(inRange(ref, "g_ephemeral_low", "g_ephemeral_high"), card, done);
        ir.SetInsertPoint(card);
        Value* address = cardAddress(dst);
        ir.CreateCondBr(cardIsDirty(address), done, dirty,
                        split ? llvm::MDBuilder(module.getContext()).createBranchWeights(32, 1) : nullptr);
        ir.SetInsertPoint(dirty);
        if (split)
        {
            ir.CreateCall(barrierUpdate(false), {address, dst});
        }
        else
        {
            markCard(address, dst);
        }
        ir.CreateBr(done);
    }

#ifdef TARGET_64BIT
    // Keep both exits terminal. In particular, do not keep dst and ref live
    // across a write-watch call. On the rare path recompute the table entries
    // from the original arguments. The helper has no calls or suspension points.
    void emitSharedExit(Function* fn, Value* dst, Value* ref, llvm::BasicBlock* done)
    {
        Function* update = module.getFunction("RhpAssignRef.update");
        if (update == nullptr)
        {
            llvm::IRBuilderBase::InsertPointGuard guard(ir);
            update = createBarrierUpdate("RhpAssignRef.update");
            auto* finish = block(update, "done");
            emitUpdates(update, update->getArg(0), update->getArg(1), finish, false);
            ir.SetInsertPoint(finish);
            ir.CreateRetVoid();
        }

        auto* check = block(fn, "check");
        auto* card = block(fn, "card");
        auto* slow = block(fn, "slow");
        auto* likely = llvm::MDBuilder(module.getContext()).createBranchWeights(32, 1);
        ir.CreateCondBr(ir.CreateIsNull(loadTable("g_write_watch_table")), check, slow, likely);
        ir.SetInsertPoint(check);
        ir.CreateCondBr(inRange(ref, "g_ephemeral_low", "g_ephemeral_high"), card, done);
        ir.SetInsertPoint(card);
        ir.CreateCondBr(cardIsDirty(cardAddress(dst)), done, slow, likely);
        ir.SetInsertPoint(slow);
        ir.CreateCall(update, {dst, ref});
        ir.CreateBr(done);
    }
#endif

    // TODO-LLVM: IR copy of the runtime write barrier, kept in sync by hand; remove once the helper bitcode
    // can be inlined directly. See issue #400.
    // Keep in sync with Runtime/Llvm/WriteBarrier.inl. In particular write watch must
    // run even for null and old-generation references, before the ephemeral range test.
    void barrier(StringRef name, bool checked)
    {
        Function* helper = module.getFunction(name);
        if ((helper == nullptr) || !helper->isDeclaration() ||
            (helper->getFunctionType() != FunctionType::get(ir.getVoidTy(), {ptr, objectPtr}, false)))
        {
            return;
        }
        Function* fn = redirect(helper);
        Value* dst = fn->getArg(0);
        Value* ref = fn->getArg(1);
        auto* done = block(fn, "done");
        // Publish the object: on weakly ordered targets, its initialization must be visible to
        // any thread that observes the reference. GC references are always pointer-aligned.
        llvm::StoreInst* store = inRegion(ir.CreateAlignedStore(ref, dst, llvm::Align(TARGET_POINTER_SIZE)),
                                          LlvmMemoryRegion::Heap);
        store->setAtomic(llvm::AtomicOrdering::Release);
        if (objectPtr != ptr)
            ref = ir.CreateAddrSpaceCast(ref, ptr);
        if (checked)
        {
            auto* heap = block(fn, "heap");
            ir.CreateCondBr(inRange(dst, "g_lowest_address", "g_highest_address"), heap, done);
            ir.SetInsertPoint(heap);
        }
        bool split = false;
#ifdef TARGET_64BIT
        const auto& target = module.getTargetTriple();
        if (target.isOSWindows() && target.getArch() == llvm::Triple::x86_64)
        {
            const int mode = JitConfig.JitLlvmSplitWriteBarrier();
            if (mode == 2 || objectPtr != ptr)
            {
                emitSharedExit(fn, dst, ref, done);
                ir.SetInsertPoint(done);
                ir.CreateRetVoid();
                return;
            }
            split = mode == 1;
        }
#endif
        emitUpdates(fn, dst, ref, done, split);
        ir.SetInsertPoint(done);
        ir.CreateRetVoid();
    }

public:
    explicit RuntimeHelpers(SingleThreadedCompilationContext& context)
        : module(context.Module), compactSizes(context.CompactAllocationSizes), ir(module.getContext()),
          ptr(ir.getPtrTy()), objectPtr(context.NativeGcMaps ? ir.getPtrTy(1) : ptr),
          sizeType(ir.getIntPtrTy(module.getDataLayout()))
    {
    }

    // The array element store helper ("TypeCast.StelemRef") tests for a null store and for an element type that
    // matches the type of the stored object exactly, before it falls back to the cast cache. Do the same inline,
    // so that the common stores need neither a call nor a frame, and let the helper handle everything else,
    // including the null array and the index out of range that it throws for.
    // TODO-LLVM: IR copy of the fast paths of the managed helper, kept in sync by hand; remove once the helper
    // bitcode can be inlined directly. See issue #400.
    // Keep in sync with "StelemRef" in Runtime.Base\src\System\Runtime\TypeCast.cs.
    void arrayElementStore()
    {
        Function* helper = module.getFunction("S_P_CoreLib_System_Runtime_TypeCast__StelemRef");
        Function* assign = module.getFunction("RhpAssignRef.inline");
        // The inlined fast path adds code to every array element store, which a WebAssembly module pays for
        // in size, while its call is cheap there.
        if (module.getTargetTriple().isWasm() || (helper == nullptr) || (assign == nullptr) || (helper->arg_size() != 4) ||
            !helper->getReturnType()->isVoidTy() || !helper->getArg(0)->getType()->isPointerTy() ||
            !helper->getArg(1)->getType()->isPointerTy() || (helper->getArg(2)->getType() != sizeType) ||
            !helper->getArg(3)->getType()->isPointerTy())
        {
            return;
        }

        // The method table of "object[]" of this image, which any object can be stored into.
        Value* objectArrayType = module.getOrInsertGlobal("__MethodTable___Array<Object>", ir.getInt8Ty());
        Function* fn = redirect(helper);
        fn->setAttributes(helper->getAttributes());
        fn->addFnAttr(llvm::Attribute::AlwaysInline);
        fn->setCallingConv(helper->getCallingConv());
        Value* shadowStack = fn->getArg(0);
        Value* array = fn->getArg(1);
        Value* index = fn->getArg(2);
        Value* obj = fn->getArg(3);

        auto* slow = block(fn, "slow");
        auto* bounds = block(fn, "bounds");
        auto* storeNull = block(fn, "storenull");
        auto* typed = block(fn, "typed");
        auto* notExact = block(fn, "notexact");
        auto* write = block(fn, "write");
        llvm::MDNode* likely = llvm::MDBuilder(module.getContext()).createLikelyBranchWeights();
        llvm::Align align(TARGET_POINTER_SIZE);

        ir.CreateCondBr(ir.CreateIsNotNull(array), bounds, slow, likely);
        ir.SetInsertPoint(bounds);
        Value* length = inRegion(ir.CreateLoad(ir.getInt32Ty(), offset(array, Array_m_Length)), LlvmMemoryRegion::Heap);
        Value* element = ir.CreateGEP(ptr, offset(array, 2 * TARGET_POINTER_SIZE), index);
        auto* nullCheck = block(fn, "nullcheck");
        ir.CreateCondBr(ir.CreateICmpULT(index, ir.CreateZExt(length, sizeType)), nullCheck, slow, likely);
        ir.SetInsertPoint(nullCheck);
        ir.CreateCondBr(ir.CreateIsNull(obj), storeNull, typed);

        ir.SetInsertPoint(storeNull);
        inRegion(ir.CreateAlignedStore(llvm::Constant::getNullValue(ptr), element, align), LlvmMemoryRegion::Heap);
        ir.CreateRetVoid();

        ir.SetInsertPoint(typed);
        // The method table of an object, and what it refers to, never change.
        auto invariant = [this](llvm::LoadInst* load) {
            load->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(module.getContext(), {}));
            return inRegion(load, LlvmMemoryRegion::Heap);
        };
        Value* arrayType = invariant(ir.CreateLoad(ptr, array));
        // "RelatedParameterType" follows the flags and the base size of the method table.
        Value* elementType = invariant(ir.CreateLoad(ptr, offset(arrayType, 8)));
        Value* objType = invariant(ir.CreateLoad(ptr, obj));
        ir.CreateCondBr(ir.CreateICmpEQ(elementType, objType), write, notExact, likely);

        ir.SetInsertPoint(notExact);
        ir.CreateCondBr(ir.CreateICmpEQ(arrayType, objectArrayType), write, slow);

        ir.SetInsertPoint(write);
        ir.CreateCall(assign, {element, obj});
        ir.CreateRetVoid();

        ir.SetInsertPoint(slow);
        llvm::CallInst* call = ir.CreateCall(helper, {shadowStack, array, index, obj});
        call->setCallingConv(helper->getCallingConv());
        ir.CreateRetVoid();
    }

    // Keep the original Runtime ABI and EH edge. Mark the call, not the
    // declaration: LTO may import the definition from a different module.
    void shareHelper(StringRef name)
    {
        if (Function* fn = module.getFunction(name))
        {
            for (llvm::Use& use : fn->uses())
            {
                auto* call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
                if (call != nullptr && call->isCallee(&use) && !call->hasFnAttr(llvm::Attribute::AlwaysInline))
                    call->addFnAttr(llvm::Attribute::NoInline);
            }
        }
    }

    void emit()
    {
        const auto& triple = module.getTargetTriple();
        int compact = (triple.isOSWindows() && triple.getArch() == llvm::Triple::x86_64)
                          ? JitConfig.JitLlvmCompact() : 0;
        if (objectPtr != ptr)
        {
            // P/Invoke, dispatch and StelemRef depend on shadow-frame or
            // exception contracts that are not part of these fast paths.
            if (!(compact & 2))
            {
                barrier("RhpAssignRef", false);
                barrier("RhpCheckedAssignRef", true);
            }
            if (!(compact & 4))
            {
                allocation("RhpNewFast", false);
                allocation("RhpNewArrayFast", true);
                allocation("RhpNewPtrArrayFast", true);
                allocation("RhNewString", true);
                passThread();
            }
            return;
        }
        if (compact & 16)
            shareHelper("RhpResolveInterfaceDispatch");
        else
            dispatch();
#ifdef TARGET_64BIT
        if (module.getTargetTriple().isOSWindows() && module.getTargetTriple().isX86())
        {
            reverseTransition();
            reverseTransitionReturn();
        }
#endif
        Function* elementStore = module.getFunction("S_P_CoreLib_System_Runtime_TypeCast__StelemRef");
        if (elementStore != nullptr)
        {
            // The inline element store needs the inline barrier even where nothing else calls it.
            module.getOrInsertFunction("RhpAssignRef", FunctionType::get(ir.getVoidTy(), {ptr, ptr}, false));
        }
        if (compact & 2)
        {
            shareHelper("RhpAssignRef");
            shareHelper("RhpCheckedAssignRef");
            shareHelper("S_P_CoreLib_System_Runtime_TypeCast__StelemRef");
        }
        else
        {
            barrier("RhpAssignRef", false);
            barrier("RhpCheckedAssignRef", true);
            arrayElementStore();
        }
        // The Windows x86 runtime uses fastcall for the GC wait helper.
        if (!(module.getTargetTriple().isOSWindows() && (TARGET_POINTER_SIZE == 4)))
        {
            transition("RhpPInvoke", false);
            transition("RhpPInvokeReturn", true);
        }
        if (compact & 4)
        {
            shareHelper("RhpNewFast");
            shareHelper("RhpNewArrayFast");
            shareHelper("RhpNewPtrArrayFast");
            shareHelper("RhNewString");
        }
        else
        {
            allocation("RhpNewFast", false);
            allocation("RhpNewArrayFast", true);
            allocation("RhpNewPtrArrayFast", true);
            allocation("RhNewString", true);
        }
        passThread();
    }
};
}

void SingleThreadedCompilationContext::InlineRuntimeHelpers()
{
    RuntimeHelpers(*this).emit();
}

//------------------------------------------------------------------------
// AlignTightLoops: Align the innermost loops that make no calls to 32 bytes.
//
// Notes:
//    The speed of a loop that is a few instructions long depends on where it starts: the same loop can run 50%
//    slower when it straddles the boundary of the instruction fetch window of the CPU. LLVM aligns loops to at
//    most 16 bytes, and not always. The JIT of the CLR aligns hot loops to 32 bytes for the same reason. Loops
//    with calls (such as those that poll for a GC) run for longer than the fetch of their instructions.
//
void SingleThreadedCompilationContext::AlignTightLoops()
{
    if (!Module.getTargetTriple().isX86())
    {
        return;
    }

    llvm::LLVMContext& context = Module.getContext();
    llvm::Metadata* align[] = {llvm::MDString::get(context, "llvm.loop.align"),
                               llvm::ConstantAsMetadata::get(
                                   llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 32))};
    llvm::MDNode* alignment = llvm::MDNode::get(context, align);

    for (Function& function : Module)
    {
        if (function.isDeclaration())
        {
            continue;
        }

        llvm::DominatorTree domTree(function);
        llvm::LoopInfo loops(domTree);
        for (llvm::Loop* loop : loops.getLoopsInPreorder())
        {
            if (!loop->isInnermost() || (loop->getLoopID() != nullptr))
            {
                continue;
            }

            bool hasCalls = false;
            for (llvm::BasicBlock* block : loop->blocks())
            {
                for (llvm::Instruction& inst : *block)
                {
                    hasCalls |= llvm::isa<llvm::CallBase>(inst) && !llvm::isa<llvm::IntrinsicInst>(inst);
                }
            }

            llvm::BasicBlock* latch = loop->getLoopLatch();
            if (hasCalls || (latch == nullptr))
            {
                continue;
            }

            llvm::MDNode* loopId = llvm::MDNode::getDistinct(context, {nullptr, alignment});
            loopId->replaceOperandWith(0, loopId);
            llvm::Instruction* branch = latch->getTerminator();
            branch->setMetadata(llvm::LLVMContext::MD_loop, loopId);

            // LLVM only pads the entry of a loop that it expects to run for some time, unlike the loop "align"
            // metadata suggests. The static estimate of the JIT for a loop that tests for a value in memory is a
            // few iterations, and it can even take the body for a block that never runs. Say that the branches
            // of the loop go on with it, unless the JIT is certain that they do.
            for (llvm::BasicBlock* block : loop->blocks())
            {
                auto* condBranch = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
                if ((condBranch == nullptr) || !condBranch->isConditional() ||
                    (loop->contains(condBranch->getSuccessor(0)) == loop->contains(condBranch->getSuccessor(1))))
                {
                    continue;
                }

                bool     continuesOnTrue = loop->contains(condBranch->getSuccessor(0));
                uint64_t trueWeight      = 1;
                uint64_t falseWeight     = 1;
                if (llvm::MDNode* prof = condBranch->getMetadata(llvm::LLVMContext::MD_prof))
                {
                    if (prof->getNumOperands() == 3)
                    {
                        trueWeight  = llvm::mdconst::extract<llvm::ConstantInt>(prof->getOperand(1))->getZExtValue();
                        falseWeight = llvm::mdconst::extract<llvm::ConstantInt>(prof->getOperand(2))->getZExtValue();
                    }
                }
                uint64_t continueWeight = continuesOnTrue ? trueWeight : falseWeight;
                uint64_t exitWeight     = continuesOnTrue ? falseWeight : trueWeight;
                if (continueWeight < 15 * exitWeight)
                {
                    uint32_t weights[] = {continuesOnTrue ? 31u : 1u, continuesOnTrue ? 1u : 31u};
                    condBranch->setMetadata(llvm::LLVMContext::MD_prof,
                                            llvm::MDBuilder(context).createBranchWeights(weights));
                }
            }
        }
    }
}
