// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                            LLVM-based codegen                                                |
// ================================================================================================================

#include "llvm.h"
#include "llvmffr.h"
#include "llvmabi.h"
#include "llvmconsole.h"

// TODO-LLVM-Upstream: figure out how to fix these warnings in LLVM headers.
#pragma warning(push)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
// PAL annotations collide with identifiers in the standard library.
#pragma push_macro("__valid")
#undef __valid
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#pragma pop_macro("__valid")
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsWebAssembly.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ProfDataUtils.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#pragma warning(pop)
#include "llvmjitassert.h"

#define BBNAME(prefix, index) Twine(prefix) + ((index < 10) ? "0" : "") + Twine(index)

bool Llvm::IsHorizon() const
{
    return IsHorizonTarget(m_context->Module.getTargetTriple(), JitConfig.LlvmConsoleOz() != 0);
}

//------------------------------------------------------------------------
// MustCopyForwardedStructArg: Must the last use of a local passed by implicit
// reference still be copied before the call?
//
// Horizon marks by-value arguments as word aligned. A whole aligned local can
// be forwarded as it is, but a field of a packed struct or an under-aligned
// local needs a fresh, aligned copy.
//
bool Llvm::MustCopyForwardedStructArg(GenTreeCall* call, LclVarDsc* varDsc, bool implicitByRef, target_ssize_t offset)
{
    if (!IsHorizon() || call->IsUnmanaged())
    {
        return false;
    }

    return (offset != 0) || (!implicitByRef && !varTypeIsStruct(varDsc->TypeGet())) ||
           (varDsc->GetLayout()->GetAlignmentRequirement(_compiler) < TARGET_POINTER_SIZE);
}

using AllocaMap = JitHashTable<unsigned, JitSmallPrimitiveKeyFuncs<unsigned>, llvm::AllocaInst*>;
using InsertPoint = llvm::IRBuilderBase::InsertPoint;

struct LlvmBlockRange
{
    llvm::BasicBlock* FirstBlock;
    llvm::BasicBlock* LastBlock;
    INDEBUG(unsigned Count = 1);

    LlvmBlockRange(llvm::BasicBlock* llvmBlock) : FirstBlock(llvmBlock), LastBlock(llvmBlock)
    {
    }
};

struct EHRegionInfo
{
    llvm::BasicBlock* UnwindBlock;
    Value* CatchArgValue;
};

// The shadow stack of each thread is followed by a no-access region larger than this (see "StackOverflow.cpp" in the
// runtime), so a store this far from the start of a frame that does not fit faults inside it.
static const unsigned SHADOW_STACK_PROBE_MAX_OFFSET = 4096;

struct FunctionInfo
{
    Function* LlvmFunction;
    union {
        llvm::AllocaInst** Allocas; // Dense "lclNum -> Alloca*" mapping used for the main function.
        AllocaMap* AllocaMap; // Sparse "lclNum -> Alloca*" mapping used for funclets.
    };
    Instruction* LastEarlyPrologInst;
    llvm::LoadInst* ShadowLimitLoad;
    llvm::BranchInst* ShadowLimitCheck;
    Value* ExceptionFlagAddress;
    Function* GcPoll;
    Value* FirstNullCheck;
    llvm::BranchInst* ShadowOverflowBranch;
    unsigned ShadowProbeOffset;
    llvm::BasicBlock* BoundedLoopBody;
    bool HasLoweredIntrinsic;
    llvm::BasicBlock* ResumeLlvmBlock;
    llvm::BasicBlock* ExceptionThrownReturnLlvmBlock;
};

#include "llvmfaults.inl"
#include "llvmvectorloop.inl"

// A successful faulting read of base on Windows x64 puts it outside the
// low 64 KiB and below the high reserved address range. Adding a small
// nonnegative byte offset cannot wrap it back into the null region.
static bool boundedAddressCheck(llvm::BranchInst* branch, Value* base, Value* counter)
{
    using namespace llvm::PatternMatch;
    auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    if (!test || test->getPredicate() != llvm::ICmpInst::ICMP_ULT ||
        !match(test->getOperand(1), m_IntToPtr(m_SpecificInt(32768))))
        return false;

    Value* address = test->getOperand(0);
    uint64_t offset = 0;
    // The importer emits either a byte GEP or a native integer addition.
    if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
        gep && gep->getNumIndices() == 1 && gep->getSourceElementType()->isIntegerTy(8) &&
        gep->getOperand(1)->getType()->isIntegerTy(64) && match(gep->getOperand(1), m_ConstantInt(offset)))
        address = gep->getPointerOperand();
    else if (auto* cast = llvm::dyn_cast<llvm::IntToPtrInst>(address))
    {
        if (!match(cast->getOperand(0), m_Add(m_PtrToInt(m_Value(address)), m_ConstantInt(offset))))
            return false;
    }

    auto* indexed = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
    uint64_t shift;
    return indexed && indexed->getNumIndices() == 1 && indexed->getSourceElementType()->isIntegerTy(8) &&
           indexed->getPointerOperand() == base &&
           match(indexed->getOperand(1), m_SExt(m_Shl(m_Specific(counter), m_ConstantInt(shift)))) &&
           shift <= 7 && offset <= 32767 - (255ULL << shift);
}

// Recover pointer provenance lost to native integer addition.
static void refineBoundedAddress(llvm::BranchInst* guard)
{
    // These offsets were just proved not to wrap, so LLVM can
    // distinguish stream stores from earlier fields of the base.
    auto* cmp = llvm::cast<llvm::ICmpInst>(guard->getCondition());
    auto flags = llvm::GEPNoWrapFlags::noUnsignedWrap();
    Value* address = cmp->getOperand(0);
    if (auto* ptr = llvm::dyn_cast<llvm::IntToPtrInst>(address))
    {
        auto* add = llvm::cast<llvm::BinaryOperator>(ptr->getOperand(0));
        address = llvm::cast<llvm::PtrToIntInst>(add->getOperand(0))->getOperand(0);
        llvm::IRBuilder<> builder(ptr);
        ptr->replaceAllUsesWith(builder.CreateGEP(builder.getInt8Ty(), address, add->getOperand(1), "", flags));
    }
    auto* indexed = llvm::cast<llvm::GetElementPtrInst>(address);
    indexed->setNoWrapFlags(indexed->getNoWrapFlags() | flags);
    if (llvm::isa<llvm::ConstantInt>(indexed->getOperand(1)))
    {
        indexed = llvm::cast<llvm::GetElementPtrInst>(indexed->getPointerOperand());
        indexed->setNoWrapFlags(indexed->getNoWrapFlags() | flags);
    }
    auto* ext = llvm::cast<llvm::SExtInst>(indexed->getOperand(1));
    auto* shift = llvm::cast<llvm::BinaryOperator>(ext->getOperand(0));
    shift->setHasNoUnsignedWrap();
    shift->setHasNoSignedWrap();
}

// A straight-line loop with a zero-based induction variable and a byte
// bound runs at most 255 times, even when the bound changes. Recognize
// the poll diamond inserted between the increment and the latch test.
// Only discard it after checking that the whole fast path is a leaf.
static llvm::LoadInst* boundedLoopPoll(llvm::CallInst* poll, Value* base,
                                       llvm::ArrayRef<llvm::BranchInst*> guards)
{
    auto* slow = poll->getParent();
    auto* body = slow->getSinglePredecessor();
    auto* latch = slow->getSingleSuccessor();
    if (!body || !latch || (slow->size() != 3) || !latch->hasNPredecessors(2))
        return nullptr;

    auto* check = llvm::dyn_cast<llvm::BranchInst>(body->getTerminator());
    auto* back = llvm::dyn_cast<llvm::BranchInst>(latch->getTerminator());
    if (!check || !check->isConditional() || (check->getSuccessor(0) != latch) ||
        !back || !back->isConditional())
        return nullptr;

    using namespace llvm::PatternMatch;
    auto* trap = llvm::dyn_cast<llvm::ICmpInst>(check->getCondition());
    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(back->getCondition());
    if (!trap || !trap->hasOneUse() || (trap->getPredicate() != llvm::ICmpInst::ICMP_EQ) ||
        !match(trap->getOperand(1), m_Zero()) ||
        !cmp || (cmp->getPredicate() != llvm::ICmpInst::ICMP_SLT))
        return nullptr;

    // Limit this to small bodies. Large bounded loops still need regular
    // opportunities to suspend, even when they contain no managed calls.
    size_t size = body->size() + latch->size();
    if (size > 256)
        return nullptr;

    auto* load = llvm::dyn_cast<llvm::LoadInst>(trap->getOperand(0));
    if (!load || !load->hasOneUse() || (load->getParent() != body) || !load->isVolatile() ||
        !llvm::isa<llvm::GlobalVariable>(load->getPointerOperand()) ||
        (load->getPointerOperand()->getName() != "RhpTrapThreads"))
        return nullptr;

    Value* bound;
    Value* counter;
    if (!match(cmp->getOperand(1), m_ZExt(m_Value(bound))) || !bound->getType()->isIntegerTy(8) ||
        !match(cmp->getOperand(0), m_Add(m_Value(counter), m_One())) || !counter->getType()->isIntegerTy(32))
        return nullptr;

    // Every extra edge to the shared throw block must be accounted for
    // on the straight path from the induction phi to the poll.
    for (auto* guard : llvm::reverse(guards))
    {
        size += guard->getParent()->size();
        if (size > 256 || body->getSinglePredecessor() != guard->getParent() ||
            guard->getSuccessor(1) != body || !boundedAddressCheck(guard, base, counter))
            return nullptr;
        body = guard->getParent();
    }
    if (back->getSuccessor(0) != body)
        return nullptr;

    auto* phi = llvm::dyn_cast<llvm::PHINode>(counter);
    if (!phi || (phi->getParent() != body) || (phi->getNumIncomingValues() != 2) ||
        (phi->getIncomingValueForBlock(latch) != cmp->getOperand(0)) ||
        !match(phi->getIncomingValue(1 - phi->getBasicBlockIndex(latch)), m_Zero()))
        return nullptr;

    return load;
}

// Lowering the last managed calls to instructions can leave an entry
// poll and an empty unwind frame. Keep the frame on the throwing edge.
static void optimizeIntrinsicFrame(FunctionInfo& info, Value* shadow, bool implicitChecks)
{
    auto* entry = &info.LlvmFunction->getEntryBlock();
    auto* limit = info.ShadowLimitLoad;
    if ((limit == nullptr) || (limit->getParent() != entry))
        return;

    // Marker temporaries may have initial stores before the limit check.
    // Only allow initialization of private allocas in this part of the prolog.
    for (auto it = entry->begin(); it != limit->getIterator(); ++it)
    {
        if (llvm::isa<llvm::AllocaInst, llvm::FreezeInst>(*it))
            continue;
        // The thread local addresses of the runtime flags are computed once, in the entry block.
        if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&*it);
            intrinsic && (intrinsic->getIntrinsicID() == llvm::Intrinsic::threadlocal_address))
            continue;
        auto* init = llvm::dyn_cast<llvm::StoreInst>(&*it);
        if (!init || !init->isSimple() || !llvm::isa<llvm::AllocaInst>(init->getPointerOperand()) ||
            (init->getValueOperand() == shadow))
            return;
    }

    auto* overflow = llvm::cast<llvm::BranchInst>(entry->getTerminator());
    auto* prolog = overflow->getSuccessor(1);
    auto* store = llvm::dyn_cast<llvm::StoreInst>(&prolog->front());
    if ((store == nullptr) || !store->isSimple() || (store->getPointerOperand() != shadow) ||
        !llvm::isa<llvm::Constant>(store->getValueOperand()))
        return;

    auto* branch = llvm::dyn_cast<llvm::BranchInst>(prolog->getTerminator());
    auto* test = branch && branch->isConditional()
                     ? llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition())
                     : nullptr;
    bool guarded = test && (test == info.FirstNullCheck) && (test->getPredicate() == llvm::ICmpInst::ICMP_EQ) &&
                   llvm::isa<llvm::Argument>(test->getOperand(0)) &&
                   llvm::isa<llvm::ConstantPointerNull>(test->getOperand(1));
    if (!guarded && !llvm::isa<llvm::ReturnInst>(prolog->getTerminator()))
        return;

    llvm::SmallVector<llvm::BranchInst*, 2> guards;
    llvm::CallInst* entryPoll = nullptr;
    llvm::CallInst* loopPoll = nullptr;
    llvm::SmallVector<llvm::BasicBlock*, 8> blocks{prolog};
    for (unsigned i = 0; i < blocks.size(); i++)
    {
        if (blocks.size() > 16)
            return;
        auto* block = blocks[i];
        for (Instruction& inst : *block)
        {
            if (&inst == store)
                continue;
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst); call && !llvm::isa<llvm::IntrinsicInst>(call))
            {
                auto* poll = llvm::dyn_cast<llvm::CallInst>(call);
                if (!info.GcPoll || !poll || (poll->getCalledFunction() != info.GcPoll))
                    return;
                if ((block == prolog) && !entryPoll)
                    entryPoll = poll;
                else if (!loopPoll && block != prolog)
                    loopPoll = poll;
                else
                    return;
            }

            for (Value* operand : inst.operands())
            {
                if (operand == shadow)
                {
                    // Lowered markers leave dead callee-frame addresses.
                    // A live address may only feed a GC poll.
                    if (!llvm::isa<llvm::GetElementPtrInst>(inst))
                        return;
                    if (!inst.use_empty())
                    {
                        auto* user = inst.hasOneUse() ? llvm::dyn_cast<llvm::CallInst>(*inst.user_begin()) : nullptr;
                        if (!user || !info.GcPoll || (user->getCalledFunction() != info.GcPoll))
                            return;
                    }
                }
                auto* def = llvm::dyn_cast<Instruction>(operand);
                if (def && (def->getParent() == entry) && !def->comesBefore(limit))
                    return;
            }
        }

        if (block == prolog && guarded)
        {
            if ((prolog->size() != (entryPoll ? 5 : 3)) || !test->hasOneUse() ||
                (branch->getSuccessor(1)->getSinglePredecessor() != prolog) ||
                !branch->getSuccessor(1)->phis().empty())
                return;
            blocks.push_back(branch->getSuccessor(1));
            continue;
        }
        for (auto* succ : llvm::successors(block))
        {
            if (guarded && succ == branch->getSuccessor(0))
            {
                auto* guard = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
                auto& triple = info.LlvmFunction->getParent()->getTargetTriple();
                if (!implicitChecks || !triple.isOSWindows() || triple.getArch() != llvm::Triple::x86_64 ||
                    !guard || !guard->isConditional() || guard->getSuccessor(0) != succ || !succ->phis().empty())
                    return;
                guards.push_back(guard);
                continue;
            }
            if (succ == entry || succ == prolog)
                return;
            if (!llvm::is_contained(blocks, succ))
                blocks.push_back(succ);
        }
    }

    if (!guards.empty() && !loopPoll)
        return;
    if (entryPoll)
        entryPoll->eraseFromParent();
    if (loopPoll)
    {
        // There is no recursive call left, so the entry poll is redundant
        // even when we still need the back-edge poll and its frame.
        auto* trap = boundedLoopPoll(loopPoll, test->getOperand(0), guards);
        if (!trap)
            return;
        info.BoundedLoopBody = trap->getParent();
        trap->replaceAllUsesWith(llvm::ConstantInt::get(trap->getType(), 0));
        trap->eraseFromParent();
        loopPoll->eraseFromParent();
    }
    if (!guarded)
    {
        overflow->setCondition(llvm::ConstantInt::getFalse(entry->getContext()));
        store->eraseFromParent();
        return;
    }

    auto* check = entry->splitBasicBlock(limit);
    entry->getTerminator()->eraseFromParent();
    llvm::BranchInst::Create(branch->getSuccessor(0), branch->getIterator());
    if (implicitChecks && foldVectorNullCheck(entry, branch->getSuccessor(1), check, test->getOperand(0)))
    {
        for (auto* guard : guards)
        {
            refineBoundedAddress(guard);
            llvm::BranchInst::Create(guard->getSuccessor(1), guard->getIterator());
            guard->eraseFromParent();
        }
        branch->eraseFromParent();
        test->eraseFromParent();
        outlineNullThrow(check, shadow);
        return;
    }
    for (auto* guard : guards)
        guard->setSuccessor(0, check);
    branch->setSuccessor(0, check);
    test->moveBefore(*entry, entry->end());
    branch->moveBefore(*entry, entry->end());
}

//------------------------------------------------------------------------
// guardGcPolls: Test the trap flag before the polls that call the GC poll
// helper unconditionally.
//
// Arguments:
//    info - The root function
//
// Notes:
//    The poll on entry to a recursive method is a call, while the polls of
//    loops ("fgCreateGCPoll") test the flag inline. Like those and the test
//    in the helper, a thread that misses the flag stays in cooperative
//    mode, which the suspending thread waits out. With the call on a cold
//    path, "shrinkWrapShadowFrame" can also move the spills it needs there.
//
static void guardGcPolls(FunctionInfo& info)
{
    if (info.GcPoll == nullptr)
    {
        return;
    }

    // A loop poll: "if (RhpTrapThreads == 0) goto done; RhpGcPoll(...);".
    auto isGuarded = [](llvm::CallInst* call) {
        llvm::BasicBlock* pred = call->getParent()->getSinglePredecessor();
        auto* branch = (pred != nullptr) ? llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator()) : nullptr;
        auto* test = ((branch != nullptr) && branch->isConditional())
                         ? llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition()) : nullptr;
        auto* load = (test != nullptr) ? llvm::dyn_cast<llvm::LoadInst>(test->getOperand(0)) : nullptr;
        return (load != nullptr) && load->isVolatile() && (load->getPointerOperand()->getName() == "RhpTrapThreads");
    };

    // In the order of the code, so that the result does not depend on the order of the helper's uses.
    llvm::SmallVector<llvm::CallInst*, 4> polls;
    for (llvm::BasicBlock& block : *info.LlvmFunction)
    {
        for (Instruction& inst : block)
        {
            auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
            if ((call != nullptr) && (call->getCalledFunction() == info.GcPoll) && !isGuarded(call))
            {
                polls.push_back(call);
            }
        }
    }

    Module* module = info.LlvmFunction->getParent();
    llvm::LLVMContext& context = module->getContext();
    Type* flagsType = Type::getInt32Ty(context);
    Value* trap = module->getOrInsertGlobal("RhpTrapThreads", flagsType);
    llvm::MDNode* weights = llvm::MDBuilder(context).createUnlikelyBranchWeights();
    for (llvm::CallInst* call : polls)
    {
        llvm::BasicBlock* head = call->getParent();
        llvm::BasicBlock* poll = head->splitBasicBlock(call->getIterator(), "poll");
        llvm::BasicBlock* tail = poll->splitBasicBlock(std::next(call->getIterator()), "polled");
        head->getTerminator()->eraseFromParent();
        llvm::IRBuilder<> builder(head);
        Value* flags = builder.CreateLoad(flagsType, trap, /* isVolatile */ true);
        builder.CreateCondBr(builder.CreateICmpNE(flags, llvm::ConstantInt::get(flagsType, 0)), poll, tail, weights);
    }
}

//------------------------------------------------------------------------
// shrinkWrapShadowFrame: Move stores to the shadow frame from the hot
// paths to the paths that use the frame.
//
// Arguments:
//    function  - The root function, without EH
//    shadow    - Its shadow stack argument
//    frameSize - The size of its shadow frame
//    mayCopy   - Whether the stores may be copied to several blocks, which
//                makes the code larger
//
// Notes:
//    Only this method, its callees and the runtime, while a callee runs,
//    look at the shadow frame. There is no asynchronous suspension, and GC
//    and EH start from calls (a faulting check calls the throw helper in
//    its recovery block). So a store to the frame (the unwind info, the
//    zeroing, a spill, a pinned local) only has to happen before the next
//    instruction that may look at the frame or store to the same bytes.
//    The stores at the end of a block move to the start of the blocks with
//    the first such instructions, or to their nearest common dominator, so
//    that a path that returns without a call does not store at all. LLVM
//    cannot do this, as the frame is memory its caller can see.
//
static void shrinkWrapShadowFrame(Function* function, Value* shadow, unsigned frameSize, bool mayCopy)
{
    // The overflow check only compares the address of the frame, it does not let it escape.
    std::function<bool(Value*)> isOnlyCompared = [&](Value* value) {
        if (!llvm::isa<llvm::PtrToIntInst, llvm::BinaryOperator>(value))
        {
            return false;
        }
        return llvm::all_of(value->users(), [&](llvm::User* user) {
            return llvm::isa<llvm::ICmpInst>(user) || isOnlyCompared(user);
        });
    };

    // Copies at more blocks than this go to their common dominator instead.
    const unsigned MAX_COPIES = mayCopy ? 4 : 1;
    static const unsigned MAX_BLOCKS = 1000;
    if (function->size() > MAX_BLOCKS)
    {
        return;
    }

    // Find the addresses that may point into the frame. The shadow stack of the callees starts at its end. If
    // an address escapes, any access to memory may be one to the frame.
    const llvm::DataLayout& dataLayout = function->getParent()->getDataLayout();
    auto getFrameOffset = [&](Value* address, uint64_t* offset) {
        llvm::APInt value(dataLayout.getIndexTypeSizeInBits(address->getType()), 0);
        Value* base = address->stripAndAccumulateInBoundsConstantOffsets(dataLayout, value);
        if ((base != shadow) || value.isNegative())
        {
            return false;
        }
        *offset = value.getZExtValue();
        return true;
    };
    llvm::SmallPtrSet<Value*, 16> addresses{shadow};
    llvm::SmallVector<Value*, 16> worklist{shadow};
    bool escaped = false;
    while (!worklist.empty())
    {
        for (llvm::Use& use : worklist.pop_back_val()->uses())
        {
            llvm::User* user = use.getUser();
            uint64_t offset;
            if (llvm::isa<llvm::GetElementPtrInst>(user))
            {
                if ((!getFrameOffset(user, &offset) || (offset < frameSize)) && addresses.insert(user).second)
                {
                    worklist.push_back(user);
                }
            }
            else if (!llvm::isa<llvm::LoadInst>(user) && !isOnlyCompared(user) &&
                     !(llvm::isa<llvm::StoreInst>(user) && (use.getOperandNo() == 1)) &&
                     !(llvm::isa<llvm::MemSetInst>(user) && (use.getOperandNo() == 0)))
            {
                escaped = true;
            }
        }
    }

    // A store to known bytes of the frame.
    auto getFrameStoreRange = [&](Instruction& inst, uint64_t* start, uint64_t* end) {
        Value* address;
        uint64_t size;
        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
        {
            if (!store->isSimple())
            {
                return false;
            }
            address = store->getPointerOperand();
            size = dataLayout.getTypeStoreSize(store->getValueOperand()->getType());
        }
        else if (auto* memset = llvm::dyn_cast<llvm::MemSetInst>(&inst))
        {
            auto* length = llvm::dyn_cast<llvm::ConstantInt>(memset->getLength());
            if ((length == nullptr) || memset->isVolatile())
            {
                return false;
            }
            address = memset->getDest();
            size = length->getZExtValue();
        }
        else
        {
            return false;
        }

        if (!getFrameOffset(address, start) || (*start + size > frameSize))
        {
            return false;
        }
        *end = *start + size;
        return true;
    };
    auto mayObserveFrame = [&](Instruction& inst) {
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst))
        {
            if (!call->isInlineAsm() && !llvm::isa<llvm::IntrinsicInst>(call))
            {
                return true;
            }
        }
        if (escaped && inst.mayReadOrWriteMemory())
        {
            return true;
        }
        if (llvm::isa<llvm::GetElementPtrInst>(inst) && addresses.contains(&inst))
        {
            return false;
        }
        uint64_t start;
        uint64_t end;
        return !getFrameStoreRange(inst, &start, &end) &&
               llvm::any_of(inst.operands(), [&](Value* operand) { return addresses.contains(operand); });
    };

    // Locals that live on the frame, such as pinned ones, are reloaded after each store. Forward the stored
    // value within the block, so that the load does not keep the store in place.
    for (llvm::BasicBlock& block : *function)
    {
        llvm::SmallVector<llvm::StoreInst*, 8> stored;
        for (Instruction& inst : llvm::make_early_inc_range(block))
        {
            uint64_t start;
            uint64_t end;
            if (getFrameStoreRange(inst, &start, &end))
            {
                llvm::erase_if(stored, [&](llvm::StoreInst* store) {
                    uint64_t storeStart;
                    uint64_t storeEnd;
                    getFrameStoreRange(*store, &storeStart, &storeEnd);
                    return (storeStart < end) && (start < storeEnd);
                });
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
                {
                    stored.push_back(store);
                }
                continue;
            }

            auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst);
            if ((load != nullptr) && load->isSimple())
            {
                auto match = llvm::find_if(stored, [&](llvm::StoreInst* store) {
                    return (store->getPointerOperand() == load->getPointerOperand()) &&
                           (store->getValueOperand()->getType() == load->getType());
                });
                if (match != stored.end())
                {
                    load->replaceAllUsesWith((*match)->getValueOperand());
                    load->eraseFromParent();
                }
                continue;
            }
            if (inst.mayWriteToMemory() || mayObserveFrame(inst))
            {
                stored.clear();
            }
        }
    }

    llvm::DominatorTree dominators(*function);
    llvm::LoopInfo loops(dominators);
    llvm::ReversePostOrderTraversal<Function*> order(function);
    for (llvm::BasicBlock* block : order)
    {
        if (loops.getLoopFor(block) != nullptr)
        {
            continue;
        }

        // The stores after the last instruction of the block that may look at the frame.
        llvm::SmallVector<Instruction*, 8> stores;
        uint64_t start = UINT64_MAX;
        uint64_t end = 0;
        for (Instruction& inst : llvm::reverse(*block))
        {
            uint64_t storeStart;
            uint64_t storeEnd;
            if (getFrameStoreRange(inst, &storeStart, &storeEnd))
            {
                stores.push_back(&inst);
                start = std::min(start, storeStart);
                end = std::max(end, storeEnd);
            }
            else if (mayObserveFrame(inst))
            {
                break;
            }
        }
        if (stores.empty())
        {
            continue;
        }
        std::reverse(stores.begin(), stores.end());

        // Find the blocks with the first instructions after these stores that look at the frame or store
        // to the same bytes ("targets"), and the blocks on the way there ("region").
        auto isUse = [&](Instruction& inst) {
            uint64_t storeStart;
            uint64_t storeEnd;
            if (getFrameStoreRange(inst, &storeStart, &storeEnd))
            {
                return (storeStart < end) && (start < storeEnd);
            }
            return mayObserveFrame(inst);
        };
        llvm::SmallPtrSet<llvm::BasicBlock*, 16> region;
        llvm::SmallVector<llvm::BasicBlock*, 4> targets;
        llvm::SmallVector<llvm::BasicBlock*, 16> blocks(llvm::successors(block));
        while (!blocks.empty())
        {
            llvm::BasicBlock* next = blocks.pop_back_val();
            if (region.contains(next) || llvm::is_contained(targets, next))
            {
                continue;
            }
            // The block is not in a loop, so it cannot be reached again.
            assert(next != block);
            if (llvm::any_of(*next, isUse))
            {
                targets.push_back(next);
            }
            else
            {
                region.insert(next);
                blocks.append(llvm::succ_begin(next), llvm::succ_end(next));
            }
        }
        if (targets.empty())
        {
            continue;
        }

        // A copy at each target is right if every path to the target comes from these stores: no other path
        // gets the stores, and the target sees what it saw before. A path may pass another target first if no
        // target stores to these bytes and no address of the frame escapes, as storing the same values again
        // then changes nothing. The values are the same, since this block is not in a loop. Copies in loops
        // would run on each iteration, so only cold blocks (throws, polls) get them.
        auto isPure = [&](llvm::BasicBlock* target) {
            return llvm::none_of(*target, [&](Instruction& inst) {
                uint64_t storeStart;
                uint64_t storeEnd;
                if (getFrameStoreRange(inst, &storeStart, &storeEnd))
                {
                    return (storeStart < end) && (start < storeEnd);
                }
                return !llvm::isa<llvm::CallBase>(inst) && inst.mayWriteToMemory() &&
                       llvm::any_of(inst.operands(), [&](Value* operand) { return addresses.contains(operand); });
            });
        };
        bool pure = !escaped && llvm::all_of(targets, isPure);
        auto isEnteredFromStores = [&](llvm::BasicBlock* target) {
            return llvm::all_of(llvm::predecessors(target), [&](llvm::BasicBlock* pred) {
                return (pred == block) || region.contains(pred) || (pure && llvm::is_contained(targets, pred));
            });
        };
        auto isCold = [&](llvm::BasicBlock* target) {
            if (llvm::isa<llvm::UnreachableInst>(target->getTerminator()))
            {
                return true;
            }
            return llvm::all_of(llvm::predecessors(target), [&](llvm::BasicBlock* pred) {
                llvm::SmallVector<uint32_t, 2> weights;
                auto* branch = llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
                if ((branch == nullptr) || !branch->isConditional() || !llvm::extractBranchWeights(*branch, weights))
                {
                    return false;
                }
                uint64_t weight = (branch->getSuccessor(0) == target) ? weights[0] : weights[1];
                return weight * 16 <= uint64_t(weights[0]) + weights[1];
            });
        };
        bool copy = (targets.size() <= MAX_COPIES) && llvm::all_of(region, isEnteredFromStores) &&
                    llvm::all_of(targets, [&](llvm::BasicBlock* target) {
                        return isEnteredFromStores(target) && ((loops.getLoopFor(target) == nullptr) || isCold(target));
                    });
        if (!copy)
        {
            // Otherwise, the nearest common dominator of the targets comes before each of them on every path
            // from these stores, which it must be dominated by.
            llvm::BasicBlock* dominator = targets[0];
            for (llvm::BasicBlock* target : targets)
            {
                dominator = dominators.findNearestCommonDominator(dominator, target);
            }
            if ((dominator == block) || !dominators.dominates(block, dominator) ||
                (loops.getLoopFor(dominator) != nullptr))
            {
                continue;
            }
            targets.clear();
            targets.push_back(dominator);
        }

        for (llvm::BasicBlock* target : targets)
        {
            Instruction* insertionPoint = &*target->getFirstInsertionPt();
            for (Instruction* store : stores)
            {
                store->clone()->insertBefore(insertionPoint->getIterator());
            }
        }
        for (Instruction* store : stores)
        {
            store->eraseFromParent();
        }
    }
}

//------------------------------------------------------------------------
// sinkShadowStackOverflowCheck: Move the shadow stack overflow check of
// the prolog to the paths that pass the shadow stack on.
//
// Arguments:
//    function  - The root function, without EH
//    shadow    - Its shadow stack argument
//    frameSize - The size of its shadow frame, which is not over-aligned
//    check     - The branch of the check, in the prolog
//    mayCopy   - Whether the cold blocks may get copies of the check, which
//                makes the code larger
//
// Return Value:
//    Whether the check was moved or removed.
//
// Notes:
//    The check keeps the end of the frame at or below the limit, so that
//    the callees, which get it as their shadow stack, start at or below the
//    limit too. The frame itself may end above the limit: the runtime
//    leaves a guard zone there for what is stored before a check. So a
//    small frame needs the check only before its first call or access past
//    its end. The check moves to the nearest common dominator of those,
//    outside of loops, and cold blocks that end in a throw get their own
//    copy, so that a path that returns without a call does not check at
//    all. Targets without a guard page, such as WASM, check every frame,
//    so this matters most there.
//
static bool sinkShadowStackOverflowCheck(
    Function* function, Value* shadow, unsigned frameSize, llvm::BranchInst* check, bool mayCopy)
{
    // Well within the guard zone above the limit ("SHADOW_STACK_GUARD_SIZE" in the runtime), which is 16K, or a
    // quarter of a small stack.
    static const unsigned MAX_FRAME_SIZE = 1024;
    auto* condition = llvm::dyn_cast<Instruction>(check->getCondition());
    if ((frameSize > MAX_FRAME_SIZE) || (condition == nullptr))
    {
        return false;
    }

    llvm::BasicBlock* checkBlock = check->getParent();
    llvm::BasicBlock* overflowBlock = check->getSuccessor(0);
    llvm::BasicBlock* prologBlock = check->getSuccessor(1);
    if (condition->getParent() != checkBlock)
    {
        return false;
    }

    // The instructions that compute the condition: the load of the limit and the arithmetic.
    llvm::SmallPtrSet<Instruction*, 8> chain;
    llvm::SmallVector<Instruction*, 8> worklist{condition};
    while (!worklist.empty())
    {
        Instruction* inst = worklist.pop_back_val();
        if ((inst->getParent() != checkBlock) || !chain.insert(inst).second)
        {
            continue;
        }
        if (inst->mayHaveSideEffects() || llvm::isa<llvm::PHINode, llvm::AllocaInst>(inst))
        {
            return false;
        }
        for (Value* operand : inst->operands())
        {
            if (auto* operandInst = llvm::dyn_cast<Instruction>(operand))
            {
                worklist.push_back(operandInst);
            }
        }
    }

    // Find the blocks that pass the shadow stack on, or access it past the end of the frame.
    const llvm::DataLayout& dataLayout = function->getParent()->getDataLayout();
    // Ordered by insertion, so that the copies of the check, and with them the code, do not depend on where
    // the blocks were allocated.
    llvm::SmallSetVector<llvm::BasicBlock*, 8> uses;
    for (llvm::User* user : shadow->users())
    {
        auto* inst = llvm::dyn_cast<Instruction>(user);
        if ((inst == nullptr) || chain.contains(inst))
        {
            continue;
        }
        if (auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(inst))
        {
            llvm::APInt offset(dataLayout.getIndexTypeSizeInBits(address->getType()), 0);
            if (address->isInBounds() && address->accumulateConstantOffset(dataLayout, offset) &&
                !offset.isNegative() && (offset.getZExtValue() < frameSize))
            {
                // An address within the frame may only be accessed, or passed to a call, which is a use below.
                for (llvm::User* addressUser : address->users())
                {
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(addressUser);
                    if (!llvm::isa<llvm::LoadInst, llvm::StoreInst, llvm::MemSetInst, llvm::CallBase>(addressUser) ||
                        ((store != nullptr) && (store->getValueOperand() == address)))
                    {
                        return false;
                    }
                }
                continue;
            }
            uses.insert(address->getParent());
            for (llvm::User* addressUser : address->users())
            {
                uses.insert(llvm::cast<Instruction>(addressUser)->getParent());
            }
            continue;
        }
        // The first slot of the frame is accessed through the shadow stack itself.
        auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
        if (llvm::isa<llvm::LoadInst, llvm::MemSetInst>(inst) ||
            ((store != nullptr) && (store->getValueOperand() != shadow)))
        {
            continue;
        }
        if (!llvm::isa<llvm::CallBase>(inst))
        {
            return false;
        }
        uses.insert(inst->getParent());
    }
    for (llvm::BasicBlock& block : *function)
    {
        for (Instruction& inst : block)
        {
            auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if ((call != nullptr) && !call->isInlineAsm() && !llvm::isa<llvm::IntrinsicInst>(call))
            {
                uses.insert(&block);
                break;
            }
        }
    }
    uses.remove(overflowBlock);

    // The cold blocks that throw get their own check. The others share one.
    llvm::DominatorTree dominators(*function);
    llvm::LoopInfo loops(dominators);
    llvm::SmallVector<llvm::BasicBlock*, 4> locations;
    llvm::BasicBlock* dominator = nullptr;
    for (llvm::BasicBlock* block : uses)
    {
        if (mayCopy && llvm::isa<llvm::UnreachableInst>(block->getTerminator()) &&
            (loops.getLoopFor(block) == nullptr) && (block != prologBlock) && dominators.dominates(prologBlock, block))
        {
            locations.push_back(block);
            continue;
        }
        dominator = (dominator == nullptr) ? block : dominators.findNearestCommonDominator(dominator, block);
    }
    while ((dominator != nullptr) && (loops.getLoopFor(dominator) != nullptr))
    {
        dominator = dominators.getNode(dominator)->getIDom()->getBlock();
    }
    if ((dominator == checkBlock) || (dominator == prologBlock) ||
        ((dominator != nullptr) && !dominators.dominates(prologBlock, dominator)))
    {
        return false;
    }
    if (dominator != nullptr)
    {
        locations.push_back(dominator);
    }

    llvm::MDNode* weights = llvm::MDBuilder(function->getContext()).createUnlikelyBranchWeights();
    for (llvm::BasicBlock* location : locations)
    {
        llvm::BasicBlock* rest = location->splitBasicBlock(location->getFirstInsertionPt(), location->getName());
        Instruction* terminator = location->getTerminator();
        llvm::ValueToValueMapTy map;
        for (Instruction& inst : *checkBlock)
        {
            if (chain.contains(&inst))
            {
                Instruction* clone = inst.clone();
                clone->insertBefore(terminator->getIterator());
                llvm::RemapInstruction(clone, map, llvm::RF_IgnoreMissingLocals | llvm::RF_NoModuleLevelChanges);
                map[&inst] = clone;
            }
        }
        llvm::BranchInst::Create(overflowBlock, rest, map[condition], terminator->getIterator())
            ->setMetadata(llvm::LLVMContext::MD_prof, weights);
        terminator->eraseFromParent();
    }

    llvm::BranchInst::Create(prologBlock, check->getIterator());
    check->eraseFromParent();
    llvm::RecursivelyDeleteTriviallyDeadInstructions(condition);
    if (llvm::pred_empty(overflowBlock))
    {
        llvm::DeleteDeadBlock(overflowBlock);
    }
    return true;
}

//------------------------------------------------------------------------
// Compile: Compile IR to LLVM, adding to the LLVM Module
//
void Llvm::Compile()
{
    initializeFunctions();
    initializeDebugInfo();

    JITDUMPEXEC(_compiler->fgDispBasicBlocks());
    JITDUMPEXEC(_compiler->fgDispHandlerTab());

    initializeBlocks();
    generateBlocks();
    generatePhis();
    finalizeTailCalls();
    FunctionInfo& root = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX);
    if (root.HasLoweredIntrinsic && _compiler->opts.OptimizationEnabled() && (_compiler->compHndBBtabCount == 0) &&
        (m_virtualUnwindModel == CILVUM_Precise) && (getShadowFrameSize(ROOT_FUNC_IDX) == TARGET_POINTER_SIZE) &&
        (root.ShadowLimitLoad != nullptr))
    {
        optimizeIntrinsicFrame(root, root.LlvmFunction->getArg(SHADOW_STACK_ARG_INDEX), m_context->ImplicitChecks);
        // "optimizeIntrinsicFrame" may have moved the check to the throwing path, so leave it there.
        root.ShadowLimitCheck = nullptr;
    }
    else
    {
        // A frame the guard page probes needs neither the check nor a probe store.
        elideShadowStackOverflowCheck();
        convertShadowStackCheckToProbe();
    }
    if (m_context->ImplicitChecks && _compiler->opts.OptimizationEnabled())
    {
        for (unsigned funcIdx = 0; funcIdx < _compiler->compFuncCount(); funcIdx++)
        {
            if (Function* llvmFunc = getLlvmFunctionInfoForIndex(funcIdx).LlvmFunction)
            {
                if (!llvmFunc->isDeclaration())
                    removeRedundantFaultingAccesses(llvmFunc);
            }
        }
    }
    if (m_context->GuardGcPolls && !(CompactOptions() & 8))
    {
        guardGcPolls(root);
    }
    if (_compiler->opts.OptimizationEnabled() && (_compiler->compHndBBtabCount == 0) &&
        _compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam && (getShadowFrameSize(ROOT_FUNC_IDX) != 0))
    {
        // Code optimized for size does not get copies of the stores or the check.
        Value* shadowStack = root.LlvmFunction->getArg(SHADOW_STACK_ARG_INDEX);
        bool mayCopy = _compiler->opts.compCodeOpt != Compiler::SMALL_CODE;
        if (m_context->ShrinkWrapShadowFrame)
        {
            shrinkWrapShadowFrame(root.LlvmFunction, shadowStack, getShadowFrameSize(ROOT_FUNC_IDX), mayCopy);
        }
        if (m_context->SinkShadowStackCheck && (root.ShadowLimitCheck != nullptr) &&
            (m_shadowFrameAlignment <= TARGET_POINTER_SIZE) &&
            sinkShadowStackOverflowCheck(root.LlvmFunction, shadowStack, getShadowFrameSize(ROOT_FUNC_IDX),
                                         root.ShadowLimitCheck, mayCopy))
        {
            root.ShadowLimitCheck = nullptr;
            root.ShadowLimitLoad = nullptr;
        }
    }
    emitNativeFrameOverflowCheck();
    finalizeDebugInfo();
    generateAuxiliaryArtifacts();

    if (root.BoundedLoopBody && m_context->Module.getTargetTriple().getArch() == llvm::Triple::x86_64)
        splitVectorRecurrence(root.BoundedLoopBody);

    displayGeneratedCode();
    verifyGeneratedCode();
}

void Llvm::initializeFunctions()
{
    const char* mangledName = GetMangledMethodName(m_info->compMethodHnd);
    Function* rootLlvmFunction = getOrCreateKnownLlvmFunction(mangledName, [=]() { return createFunctionType(); });
    assert(rootLlvmFunction->isDeclaration());

    // NAOT-LLVM: ldftn may declare the managed signature before its Win64 callback definition.
    // A prior use (such as an address-taken helper) may also have declared
    // raw pointer arguments before the managed definition supplied GC types.
    if (_compiler->opts.IsReversePInvoke() || m_context->NativeGcMaps)
    {
        FunctionType* type = createFunctionType();
        if (type != rootLlvmFunction->getFunctionType())
        {
            Function* definition = Function::Create(type, Function::ExternalLinkage, "", m_context->Module);
            if (m_context->NativeGcMaps && !_compiler->opts.IsReversePInvoke())
                definition->copyAttributesFrom(rootLlvmFunction);
            definition->takeName(rootLlvmFunction);
            rootLlvmFunction->replaceAllUsesWith(definition);
            rootLlvmFunction->eraseFromParent();
            rootLlvmFunction = definition;
        }
    }

    // First function is always the root.
    m_functions = new (_compiler->getAllocator(CMK_Codegen)) FunctionInfo[_compiler->compFuncCount()]();
    m_functions[ROOT_FUNC_IDX] = {rootLlvmFunction};

    for (unsigned funcIdx = 1; funcIdx < _compiler->compFuncCount(); funcIdx++)
    {
        FuncInfoDsc* funcInfo = _compiler->funGetFunc(funcIdx);
        unsigned ehIndex = funcInfo->funEHIndex;
        EHblkDsc* ehDsc = _compiler->ehGetDsc(ehIndex);

        // We won't generate code for unreachable handlers so we will not create functions for them.
        if (!isReachable(getFirstBlockForFunction(funcIdx)))
        {
            continue;
        }

        FunctionType* llvmFuncType;
        Type* ptrLlvmType = getPtrLlvmType();
        Type* int32LlvmType = Type::getInt32Ty(m_context->Context);
        if (funcInfo->funKind == FUNC_FILTER)
        {
            // (shadow stack, original shadow stack, exception) -> result.
            llvmFuncType =
                FunctionType::get(int32LlvmType, {ptrLlvmType, ptrLlvmType, getLlvmTypeForVarType(TYP_REF)},
                                  /* isVarArg */ false);
        }
        else
        {
            // (shadow stack) -> void.
            assert(ehDsc->HasFinallyOrFaultHandler());
            llvmFuncType = FunctionType::get(Type::getVoidTy(m_context->Context), {ptrLlvmType}, /* isVarArg */ false);
        }

        Function* llvmFunc;
        if (funcInfo->funKind != FUNC_FILTER)
        {
            const char* kindName;
            switch (ehDsc->ebdHandlerType)
            {
                case EH_HANDLER_FAULT:
                case EH_HANDLER_FAULT_WAS_FINALLY:
                    kindName = "Fault";
                    break;
                case EH_HANDLER_FINALLY:
                    kindName = "Finally";
                    break;
                default:
                    unreached();
            }

            llvmFunc = Function::Create(llvmFuncType, Function::InternalLinkage,
                                        mangledName + Twine("$F") + Twine(funcIdx) + "_" + kindName,
                                        &m_context->Module);
        }
        else
        {
            llvmFunc = Function::Create(llvmFuncType, Function::ExternalLinkage,
                                        GetMangledFilterFuncletName(ehIndex), &m_context->Module);
        }

        m_functions[funcIdx] = {llvmFunc};
    }

    if (_compiler->opts.IsReversePInvoke())
    {
        annotateNativeSignature(rootLlvmFunction, nullptr);
        // NAOT-LLVM: Win64 ThunkPoolThunks.asm supplies the hidden delegate context in R10.
        // On x86-64 LLVM's nest parameter lives in R10 and consumes no regular argument slot.
        const auto& triple = m_context->Module.getTargetTriple();
        if (_compiler->compHasSecretStubArgument() && triple.isOSWindows() && triple.getArch() == llvm::Triple::x86_64)
        {
            unsigned index = _compiler->lvaGetDesc(_compiler->lvaGetSecretStubArgumentVar())->lvLlvmArgNum;
            rootLlvmFunction->addParamAttr(index, llvm::Attribute::Nest);
        }
    }
    annotateFunctions();
}

void Llvm::annotateFunctions()
{
    auto addDerefAttr = [this](Function* llvmFunc, unsigned argNum, unsigned derefSize, bool mayBeNull = false) {
        llvm::Attribute derefAttr = mayBeNull
            ? llvm::Attribute::getWithDereferenceableOrNullBytes(m_context->Context, derefSize)
            : llvm::Attribute::getWithDereferenceableBytes(m_context->Context, derefSize);
        llvmFunc->addParamAttr(argNum, derefAttr);
    };

    // TODO-LLVM: with WASM exceptions, LLVM mishandles a pad that rethrows its exception after a protected region
    // nested in the same pad: legacy EH gets the "rethrow" depth wrong (an invalid module) and exnref EH crashes the
    // compiler (https://github.com/GerardSmit/runtimelab/issues/207). The pads of finally handlers call the finally
    // funclet and then rethrow, so keep funclets with protected regions out of them by not inlining these funclets.
    // TODO-LLVM: remove once LLVM handles such pads correctly. See issue #404.
    jitstd::vector<bool> funcHasProtectedRegion(_compiler->compFuncCount(), false, _compiler->getAllocator(CMK_Codegen));
    if (m_ehModel == CORINFO_LLVM_EH_WASM)
    {
        for (unsigned ehIndex = 0; ehIndex < _compiler->compHndBBtabCount; ehIndex++)
        {
            funcHasProtectedRegion[getLlvmFunctionIndexForProtectedRegion(ehIndex)] = true;
        }
    }

    // Native targets keep buffers on the native stack next to the return address. Protect methods with a localloc
    // or an unsafe buffer the way the GS cookie of other targets does. WASM has no return address in linear memory.
    bool protectStack = false;
    if (!isWasm())
    {
        protectStack = _compiler->compLocallocUsed;
        for (unsigned lclNum = 0; !protectStack && (lclNum < _compiler->lvaCount); lclNum++)
        {
            protectStack = _compiler->lvaGetDesc(lclNum)->lvIsUnsafeBuffer;
        }
    }

    for (unsigned funcIdx = 0; funcIdx < _compiler->compFuncCount(); funcIdx++)
    {
        Function* llvmFunc = m_functions[funcIdx].LlvmFunction;
        if (llvmFunc == nullptr)
        {
            continue;
        }

        if (m_context->NativeGcMaps && (CompactOptions() & 0x200))
        {
            // This layout is consumed only by the Win64 native-frame pass.
            // Filters use the parent's explicit context, as do finally blocks.
            if (funcIdx == ROOT_FUNC_IDX)
            {
                llvmFunc->addFnAttr("dotnet.native-size", std::to_string(getShadowFrameSize(funcIdx)));
                if (m_nativeRoots != nullptr)
                    llvmFunc->addFnAttr("dotnet.native-roots", m_nativeRoots);
                if (_compiler->opts.IsReversePInvoke())
                    llvmFunc->addFnAttr("dotnet.reverse-entry");
            }
            else if (_compiler->funGetFunc(funcIdx)->funKind == FUNC_FILTER)
                llvmFunc->addFnAttr("dotnet.native-filter");
            else
                llvmFunc->addFnAttr("dotnet.parent-context");
            // The v4 pass checks the complete body after removing the shadow
            // argument. Do not erase independent NoInline requests below.
            // Bit 0x400 keeps the v4 NoInline baseline independently of helper expansion.
            if (funcIdx == ROOT_FUNC_IDX && !_compiler->opts.IsReversePInvoke() &&
                getShadowFrameSize(funcIdx) == 0 && !(CompactOptions() & 0x400))
                llvmFunc->addFnAttr("dotnet.inline-candidate");
            else
                llvmFunc->addFnAttr(llvm::Attribute::NoInline);
            // Until native lowering the front end still describes each
            // callee's locals at the end of its caller's LSSA range. LLVM
            // tail recursion elimination would carry that advanced address
            // into a loop, past the single fixed native alloca.
            llvmFunc->addFnAttr("disable-tail-calls", "true");
        }

        if (m_context->NativeGcMaps && !_compiler->opts.IsReversePInvoke())
        {
            llvmFunc->setGC("coreclr");
            if (funcIdx == ROOT_FUNC_IDX)
            {
                // Both kinds use AS1. Retain the distinction at managed boundaries,
                // where a byref need not point at the beginning of a heap object.
                auto byref = llvm::Attribute::get(m_context->Context, "dotnet.byref");
                if (_compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam)
                {
                    llvmFunc->addParamAttr(SHADOW_STACK_ARG_INDEX,
                                           llvm::Attribute::get(m_context->Context, "dotnet.shadow"));
                    if (m_physicalFrameWords != 0)
                        llvmFunc->addFnAttr("dotnet.gc-prefix", std::to_string(m_physicalFrameWords - 1));
                }
                if (m_info->compMethodInfo->args.retType == CORINFO_TYPE_BYREF)
                    llvmFunc->addRetAttr(byref);
                for (unsigned i = 0; i < m_info->compArgsCount; i++)
                {
                    LclVarDsc* arg = _compiler->lvaGetDesc(i);
                    if (arg->lvIsParam && arg->TypeIs(TYP_BYREF) &&
                        llvmFunc->getArg(arg->lvLlvmArgNum)->getType() == getLlvmTypeForVarType(TYP_BYREF))
                        llvmFunc->addParamAttr(arg->lvLlvmArgNum, byref);
                }
            }
        }

        if (protectStack)
        {
            llvmFunc->addFnAttr(llvm::Attribute::StackProtectStrong);
        }

        // Without these, only the functions that use hardware intrinsics would know the instruction sets that the
        // application requires, and the rest would be compiled for the baseline of the target.
        if (!m_context->TargetCpu.empty())
        {
            llvmFunc->addFnAttr("target-cpu", m_context->TargetCpu);

            // Without a tuning CPU, "x86-64-v2" and the other levels take the tuning of the Intel CPUs
            // that LLVM models, which spells a rotate as a funnel shift ("shld") that has a higher
            // latency than "rol", for instance.
            if (m_context->Module.getTargetTriple().isX86())
            {
                llvmFunc->addFnAttr("tune-cpu", "generic");
            }
        }
        if (!m_context->TargetFeatures.empty())
        {
            llvmFunc->addFnAttr("target-features", m_context->TargetFeatures);
        }

        // Emulated exceptions propagate by normal returns, including from funclets.
        // NAOT-LLVM: WASM keeps its existing attributes.
        if ((m_ehModel == CORINFO_LLVM_EH_EMULATED) && !isWasm())
        {
            llvmFunc->setDoesNotThrow();
        }

        // The native unwinder must also cross managed methods that have no handlers. On Windows, it has to
        // unwind through them to reach the unhandled exception filter that diagnoses a hardware fault.
        if ((m_ehModel == CORINFO_LLVM_EH_NATIVE) || m_context->Module.getTargetTriple().isOSWindows())
        {
            llvmFunc->setUWTableKind(llvm::UWTableKind::Sync);
        }

        if ((funcIdx != ROOT_FUNC_IDX) && funcHasProtectedRegion[funcIdx])
        {
            llvmFunc->addFnAttr(llvm::Attribute::NoInline);
        }

        // NAOT-LLVM: without a poll, the stack must grow with each call, see "InsertEntryGcPoll".
        if (m_disableTailCalls)
        {
            llvmFunc->addFnAttr("disable-tail-calls", "true");
        }

        if (_compiler->opts.jitFlags->IsSet(JitFlags::JIT_FLAG_MIN_OPT))
        {
            llvmFunc->addFnAttr(llvm::Attribute::NoInline);
            llvmFunc->addFnAttr(llvm::Attribute::OptimizeNone);
        }

        if (funcIdx == ROOT_FUNC_IDX)
        {
            if ((_compiler->info.compFlags & CORINFO_FLG_DONT_INLINE) != 0)
            {
                llvmFunc->addFnAttr(llvm::Attribute::NoInline);
            }

            // The runtime stack trace logic relies on a 1-to-1 correspondence between WASM (and therefore LLVM)
            // frames and virtual unwind frames; it uses this to determine when to stop appending stack frames.
            // We therefore cannot let LLVM inline methods with virtual unwind frames (~= with catch handlers).
            // TODO-LLVM-StackTrace: do we need to apply this to (finally) funclets too?
            if (m_sparseVirtualUnwindFrameLclNum != BAD_VAR_NUM)
            {
                llvmFunc->addFnAttr(llvm::Attribute::NoInline);
            }
        }

        if (_compiler->opts.OptimizationEnabled())
        {
            // NAOT-LLVM: Let explicitly hot methods use the ARM registers and
            // instruction selection that the size-oriented build would forgo.
            const ConsoleCpu cpu = GetConsoleCpu(m_context->Module.getTargetTriple());
            if (((_compiler->info.compFlags & CORINFO_FLG_AGGRESSIVE_OPT) != 0) &&
                ((cpu == ConsoleCpu::Arm9) || (cpu == ConsoleCpu::Arm11)))
            {
                llvmFunc->addFnAttr(llvm::Attribute::Hot);
            }
            else if (!m_anyReturnsViaLowering || (_compiler->opts.compCodeOpt == Compiler::SMALL_CODE))
            {
                assert(!llvmFunc->hasFnAttribute(llvm::Attribute::OptimizeNone));
                llvmFunc->addFnAttr(llvm::Attribute::OptimizeForSize);
            }

            if ((CompactOptions() & 1) && llvmFunc->hasOptSize())
            {
                llvmFunc->addFnAttr(llvm::Attribute::MinSize);
            }

            if ((_compiler->info.compFlags & CORINFO_FLG_FORCEINLINE) != 0)
            {
                // LLVM's "alwaysinline" is stronger than the CLR's 'AggressiveInlining'; use "inlinehint" instead.
                llvmFunc->addFnAttr(llvm::Attribute::InlineHint);
            }

            // Mark the shadow stack dereferenceable. Funclets get the frame of their parent, which has been checked
            // to fit, but the root method only knows its frame fits after the overflow check in its prolog.
            if ((funcIdx != ROOT_FUNC_IDX) ||
                (_compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam && (JitConfig.JitStackOverflowChecks() == 0)))
            {
                unsigned derefSize = getShadowFrameSize(funcIdx);
                if (derefSize != 0)
                {
                    addDerefAttr(llvmFunc, SHADOW_STACK_ARG_INDEX, derefSize);
                }
            }

            // Callers pass the shadow stack at the end of their frame, which is aligned to the pointer size.
            if ((funcIdx != ROOT_FUNC_IDX) || _compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam)
            {
                llvmFunc->addParamAttr(SHADOW_STACK_ARG_INDEX,
                                       llvm::Attribute::getWithAlignment(m_context->Context,
                                                                         llvm::Align(TARGET_POINTER_SIZE)));
            }

            if (funcIdx == ROOT_FUNC_IDX)
            {
                // Mark the return buffer dereferenceable.
                if (m_info->compRetBuffArg != BAD_VAR_NUM)
                {
                    unsigned argNum = _compiler->lvaGetDesc(m_info->compRetBuffArg)->lvLlvmArgNum;
                    unsigned derefSize = m_info->compCompHnd->getClassSize(m_info->compMethodInfo->args.retTypeClass);
                    addDerefAttr(llvmFunc, argNum, derefSize, /* mayBeNull */ true);
                }

                // Objects are aligned to the pointer size. The "this" object is not marked non-null: a call (not
                // callvirt) on a null receiver, or a delegate closed over null, is valid in .NET.
                if (!_compiler->opts.IsReversePInvoke())
                {
                    for (unsigned lclNum = 0; lclNum < m_info->compArgsCount; lclNum++)
                    {
                        LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);
                        if (varDsc->lvIsParam && (varDsc->TypeGet() == TYP_REF))
                        {
                            llvmFunc->addParamAttr(varDsc->lvLlvmArgNum,
                                                   llvm::Attribute::getWithAlignment(m_context->Context,
                                                                                     llvm::Align(TARGET_POINTER_SIZE)));
                        }
                    }
                }

                // Mark implicit byrefs dereferenceable.
                for (unsigned lclNum = 0; lclNum < m_info->compArgsCount; lclNum++)
                {
                    if (_compiler->lvaIsImplicitByRefLocal(lclNum))
                    {
                        LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);
                        assert(varDsc->lvIsParam);
                        ClassLayout* layout = varDsc->GetLayout();
                        addDerefAttr(llvmFunc, varDsc->lvLlvmArgNum, layout->GetSize());
                        // A managed by-value copy retains the local's alignment even when its LLVM
                        // aggregate type is packed. Explicit byrefs can point into arbitrary storage.
                        if (IsHorizon() && !_compiler->opts.IsReversePInvoke() &&
                            (layout->GetAlignmentRequirement(_compiler) >= TARGET_POINTER_SIZE))
                        {
                            llvmFunc->addParamAttr(varDsc->lvLlvmArgNum, llvm::Attribute::getWithAlignment(
                                m_context->Context, llvm::Align(TARGET_POINTER_SIZE)));
                        }
                    }
                }
            }
        }
    }
}

void Llvm::initializeBlocks()
{
    for (BasicBlock* block : _compiler->Blocks())
    {
        if (!isReachable(block) && (block != _compiler->fgFirstBB))
        {
            block->bbEmitCookie = nullptr;
            continue;
        }

        Function* llvmFunc = getLlvmFunctionForIndex(getLlvmFunctionIndexForBlock(block));
        llvm::BasicBlock* llvmBlock =
            llvm::BasicBlock::Create(m_context->Context, BBNAME("BB", block->bbNum), llvmFunc);
        block->bbEmitCookie = new (_compiler->getAllocator(CMK_Codegen)) LlvmBlockRange(llvmBlock);
    }

    // Mixing funclets and "inline" handlers can create situations where the first funclet block isn't the entry.
    for (unsigned funcIdx = 1; funcIdx < _compiler->compFuncCount(); funcIdx++)
    {
        if (!isLlvmFunctionReachable(funcIdx))
        {
            continue;
        }

        Function* llvmFunc = getLlvmFunctionForIndex(funcIdx);
        llvm::BasicBlock* firstLlvmBlock = getFirstLlvmBlockForBlock(getFirstBlockForFunction(funcIdx));
        if (firstLlvmBlock != &llvmFunc->getEntryBlock())
        {
            firstLlvmBlock->moveBefore(&llvmFunc->getEntryBlock());
        }
    }
}

void Llvm::generateEarlyProlog()
{
    // "fgFirstBB" is guaranteed to not have any incoming flow, so we can reuse its LLVM blocks for the prolog.
    assert(isFirstBlockCanonical());
    JITDUMP("=============== Generating early prolog:\n");
    _builder.SetCurrentDebugLocation(nullptr); // By convention, prologs have no debug info.

    initializeLocals();

    Instruction* lastInst =
        _builder.GetInsertPoint() == _builder.GetInsertBlock()->end() ? nullptr : &*_builder.GetInsertPoint();
    getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).LastEarlyPrologInst = lastInst;

    // Check the frame fits before anything is stored on it, including the padding the prolog may add to align
    // it. Methods that get the shadow stack from the reverse P/Invoke helper check it right after the helper call.
    if (_compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam)
    {
        emitShadowStackOverflowCheck(getRootLlvmFunction()->getArg(SHADOW_STACK_ARG_INDEX), m_shadowFrameAlignment,
                                     /* mayStartAboveLimit */ false);
    }
    JITDUMP("\n");
}

AllocaInst* Llvm::createLocalAlloca(LclVarDsc* varDsc, Type* llvmType)
{
    AllocaInst* allocaInst = _builder.CreateAlloca(llvmType);
    if (varDsc->TypeIs(TYP_STRUCT) && !isWasm())
    {
        // Packed LLVM types preserve field offsets but lose the alignment of the struct itself.
        // A local's address can escape, e.g. to native code or an Interlocked operation.
        llvm::Align alignment(varDsc->GetLayout()->GetAlignmentRequirement(_compiler));
        allocaInst->setAlignment(std::max(allocaInst->getAlign(), alignment));
    }
    return allocaInst;
}

void Llvm::initializeLocals()
{
    llvm::AllocaInst** allocas = new (_compiler->getAllocator(CMK_Codegen)) llvm::AllocaInst*[_compiler->lvaCount];
    for (unsigned lclNum = 0; lclNum < _compiler->lvaCount; lclNum++)
    {
        LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);

        // Don't look at unreferenced temporaries.
        if (varDsc->lvRefCnt() == 0)
        {
            continue;
        }

        ValueInitKind initValueKind = getInitKindForLocal(lclNum);
        JITDUMPEXEC(displayInitKindForLocal(lclNum, initValueKind));

        Value* initValue;
        Type* lclLlvmType = getLlvmTypeForLclVar(varDsc);
        switch (initValueKind)
        {
            case ValueInitKind::None:
                initValue = nullptr;
                break;
            case ValueInitKind::Param:
                assert(varDsc->lvLlvmArgNum != BAD_LLVM_ARG_NUM);
                initValue = getRootLlvmFunction()->getArg(varDsc->lvLlvmArgNum);
                if (getRootLlvmFunction()->hasParamAttribute(varDsc->lvLlvmArgNum, llvm::Attribute::Nest))
                {
                    initValue = _builder.CreatePtrToInt(initValue, lclLlvmType);
                }
                if (_compiler->opts.IsReversePInvoke() && varDsc->TypeIs(TYP_STRUCT))
                {
                    if (initValue->getType()->isPointerTy() && lclLlvmType->isStructTy())
                    {
                        // SysV passed the entire aggregate on the stack (byval).
                        initValue = _builder.CreateLoad(lclLlvmType, initValue);
                    }
                    else
                    {
                        initValue = reinterpretStructValue(initValue, lclLlvmType);
                    }
                }
                break;
            case ValueInitKind::Zero:
                initValue = llvm::Constant::getNullValue(lclLlvmType);
                break;
            case ValueInitKind::Uninit:
                // Using a frozen undef value here should ensure we don't run into UB issues
                // with undefined values (which uninitialized allocas produce, see LangRef).
                initValue = llvm::UndefValue::get(lclLlvmType);
                initValue = _builder.CreateFreeze(initValue);
                JITDUMPEXEC(displayValue(initValue));
                break;
            default:
                unreached();
        }

        // Reset the bit so that subsequent dumping reflects our decision here.
        varDsc->lvMustInit = initValueKind == ValueInitKind::Zero;

        assert((initValue == nullptr) || (initValue->getType() == lclLlvmType));
        if (_compiler->lvaInSsa(lclNum))
        {
            if (initValue != nullptr)
            {
                // Make sure to verify that the first definition is implicit as we expect.
                assert(varDsc->GetPerSsaData(SsaConfig::FIRST_SSA_NUM)->GetDefNode() == nullptr);
                _localsMap.Set({lclNum, SsaConfig::FIRST_SSA_NUM}, initValue);
                assignDebugVariable(lclNum, initValue);
            }
        }
        else
        {
            llvm::AllocaInst* allocaInst = createLocalAlloca(varDsc, lclLlvmType);
            allocas[lclNum] = allocaInst;
            JITDUMPEXEC(displayValue(allocaInst));

            if (initValue != nullptr)
            {
                Instruction* storeInst = _builder.CreateStore(initValue, allocaInst);
                JITDUMPEXEC(displayValue(storeInst));
            }
        }
    }

    getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).Allocas = allocas;
}

void Llvm::generateLateProlog()
{
    // Now that we have the shadow stack set up by LSSA in its IR prolog, generate EH and debug declares.
    JITDUMP("\n=============== Generating late prolog:\n");
    declareDebugVariables();
    generateUnwindBlocks();
    JITDUMP("\n");
}

void Llvm::generateUnwindBlocks()
{
    if (!_compiler->ehHasCallableHandlers())
    {
        return;
    }

    // Generate the unwind blocks used to catch native exceptions during the second pass.
    // We generate these before the rest of the code because throwing calls need a certain
    // amount of pieces filled in (in particular, "catchswitch"es in the Wasm EH model).
    BasicBlock* ambientEmitContextBlock = CurrentBlock();
    CompAllocator alloc = _compiler->getAllocator(CMK_Codegen);
    m_EHRegionsInfo = new (alloc) EHRegionInfo[_compiler->compHndBBtabCount]();

    struct FunctionData
    {
        llvm::BasicBlock* InsertBeforeLlvmBlock;
        llvm::AllocaInst* CppExcTupleAlloca;
    };

    // Set up variables used in the loop below.
    Type* ptrLlvmType = getPtrLlvmType();
    llvm::StructType* cppExcTupleLlvmType = llvm::StructType::get(ptrLlvmType, Type::getInt32Ty(m_context->Context));

    CorInfoLlvmEHModel model = m_ehModel;
    llvm::Constant* nullValue = llvm::Constant::getNullValue(ptrLlvmType);
    Function* personalityLlvmFunc = getOrCreatePersonalityLlvmFunction(m_ehModel);
    Function* cppBeginCatchFunc = nullptr;
    if (model == CORINFO_LLVM_EH_CPP)
    {
        cppBeginCatchFunc = getOrCreateKnownLlvmFunction("__cxa_begin_catch", [ptrLlvmType]() {
            return FunctionType::get(ptrLlvmType, {ptrLlvmType}, /* isVarArg */ false);
        });
    }

    // The main loop will need to map an outermost mutually protecting region to the innermost. While usually
    // mutually protecting handlers form a contiguous 'run' in the table, this is not guaranteed, and disjoint
    // regions, or regions nested inside the respective handlers can 'break up' the run.
    jitstd::vector<unsigned> innermostMutuallyProtectingRegionMap(_compiler->compHndBBtabCount, -1, alloc);
    for (unsigned ehIndex = 0; ehIndex < _compiler->compHndBBtabCount; ehIndex++)
    {
        EHblkDsc* ehDsc = _compiler->ehGetDsc(ehIndex);
        if (!ehDsc->HasCatchHandler())
        {
            continue; // Of no interest.
        }

        unsigned innermostEHIndex = innermostMutuallyProtectingRegionMap[ehIndex];
        if (innermostEHIndex == -1)
        {
            innermostEHIndex = ehIndex;
            innermostMutuallyProtectingRegionMap[ehIndex] = innermostEHIndex;
        }

        unsigned outerEHIndex = ehDsc->ebdEnclosingTryIndex;
        if ((outerEHIndex != EHblkDsc::NO_ENCLOSING_INDEX) && ehDsc->ebdIsSameTry(_compiler, outerEHIndex))
        {
            innermostMutuallyProtectingRegionMap[outerEHIndex] = innermostEHIndex;
        }
    }

    jitstd::vector<FunctionData> functionData(_compiler->compFuncCount(), FunctionData{}, alloc);

    // Note the iteration order: outer -> inner.
    for (unsigned ehIndex = _compiler->compHndBBtabCount - 1; ehIndex != -1; ehIndex--)
    {
        EHblkDsc* ehDsc = _compiler->ehGetDsc(ehIndex);
        if (!isReachable(ehDsc->ExFlowBlock()))
        {
            continue;
        }

        EHRegionInfo* pEHRegionInfo = &getEHRegionInfo(ehIndex);
        if (pEHRegionInfo->UnwindBlock != nullptr)
        {
            // Already emitted this part of the unwind sequence for mutually protecting handlers.
            continue;
        }

        // The unwind block is part of the function with the protected region.
        unsigned funcIdx = getLlvmFunctionIndexForProtectedRegion(ehIndex);
        Function* llvmFunc = getLlvmFunctionForIndex(funcIdx);
        FunctionData& funcData = functionData[funcIdx];
        llvm::BasicBlock* unwindLlvmBlock = llvm::BasicBlock::Create(m_context->Context, BBNAME("BT", ehIndex),
                                                                     llvmFunc, funcData.InsertBeforeLlvmBlock);

        if ((personalityLlvmFunc != nullptr) && !llvmFunc->hasPersonalityFn())
        {
            llvmFunc->setPersonalityFn(personalityLlvmFunc);
        }

        // The code we will generate uses native unwinding to call second-pass handlers.
        //
        // For CORINFO_LLVM_EH_CPP:
        //
        // UNWIND_INNER:
        //   __cxa_begin_catch(landingPadInst.ExceptionData);
        //   cppExcTuple = landingPadInst;
        //   goto LOCAL_UNWIND_INNER;
        //
        // LOCAL_UNWIND_INNER:
        //   exceptionObj = RhpHandleExceptionWasmCatch(<unwind index of the protected region>)
        //   if (catchRetDest == null) {
        //       goto LOCAL_UNWIND_OUTER / goto RESUME; // Depending on whether the region is top-level.
        //   }
        //   <Catch handler code...>
        //
        // RESUME:
        //   resume(cppExcTuple); // Rethrow the exception and unwind to caller.
        //
        // CORINFO_LLVM_EH_WASM has the same structure but uses Windows EH instructions and rethrows:
        //
        // UNWIND_INNER:
        //   catchswitch unwind to UNWIND_OUTER
        //   catchpad within UNWIND_INNER
        //
        //   exceptionObj = RhpHandleExceptionWasmCatch(<unwind index of the protected region>)
        //   if (exceptionObj == null) {
        //       @llvm.wasm.rethrow() unwind to UNWIND_OUTER;
        //   }
        //   <Catch handler code...>
        //
        // CORINFO_LLVM_EH_EMULATED uses fully "manual" unwinding based on early returns:
        //
        // UNWIND_INNER:
        //   RhpExceptionThrown = 0; // Stop the unwinding before calling managed code.
        //   goto LOCAL_UNWIND_INNER;
        //
        // LOCAL_UNWIND_INNER:
        //   exceptionObj = RhpHandleExceptionWasmCatch(<unwind index of the protected region>)
        //   if (catchRetDest == null) {
        //       goto LOCAL_UNWIND_OUTER / goto RESUME; // Depending on whether the region is top-level.
        //   }
        //   <Catch handler code...>
        //
        // RESUME:
        //   RhpExceptionThrown = 1; // Resume unwinding.
        //   goto EXCEPTIONAL_RETURN;
        //
        // EXCEPTIONAL_RETURN:
        //   return 0; // Return "zero" of the appropriate type.
        //
        // Create the C++ exception data alloca, to store the active landing pad value.
        FunctionInfo& funcInfo = getLlvmFunctionInfoForIndex(funcIdx);
        llvm::AllocaInst* cppExcTupleAlloca = funcData.CppExcTupleAlloca;
        if ((model == CORINFO_LLVM_EH_CPP) && (cppExcTupleAlloca == nullptr))
        {
            _builder.restoreIP(getOrCreateEarlyPrologForFunction(funcIdx));
            _builder.SetCurrentDebugLocation(nullptr); // By convention, prologs have no debug info.
            cppExcTupleAlloca = _builder.CreateAlloca(cppExcTupleLlvmType);

            funcData.CppExcTupleAlloca = cppExcTupleAlloca;
        }

        // All but the WebAssembly catchpad model can branch directly to an enclosing handler.
        if ((funcInfo.ResumeLlvmBlock == nullptr) && (model != CORINFO_LLVM_EH_WASM))
        {
            llvm::BasicBlock* resumeLlvmBlock =
                llvm::BasicBlock::Create(m_context->Context, "BBRE", llvmFunc, funcData.InsertBeforeLlvmBlock);
            LlvmBlockRange resumeLlvmBlocks(resumeLlvmBlock);
            setCurrentEmitContext(
                funcIdx, EHblkDsc::NO_ENCLOSING_INDEX, EHblkDsc::NO_ENCLOSING_INDEX, &resumeLlvmBlocks);

            if (model == CORINFO_LLVM_EH_CPP)
            {
                Value* resumeOperandValue = _builder.CreateLoad(cppExcTupleLlvmType, cppExcTupleAlloca);

                // NAOT-LLVM: undo the "__cxa_begin_catch" of the landing pad before unwinding further. Each landing
                // pad the exception passes adds it to the runtime's stack of caught exceptions, and the exception
                // is only released ("__cxa_end_catch") once, where it is caught. The entries left behind would make
                // a later "__cxa_end_catch" pop (and release) the wrong exception, and decrement the reference count
                // of one that is already freed. "__cxa_end_catch" pops the entry; taking a reference before keeps
                // the exception alive.
                Value* exceptionDataValue = _builder.CreateExtractValue(resumeOperandValue, 0);
                Function* cppIncrementRefCountFunc =
                    getOrCreateKnownLlvmFunction("__cxa_increment_exception_refcount", [ptrLlvmType, this]() {
                    return FunctionType::get(Type::getVoidTy(m_context->Context), {ptrLlvmType}, /* isVarArg */ false);
                });
                Function* cppEndCatchFunc = getOrCreateKnownLlvmFunction("__cxa_end_catch", [this]() {
                    return FunctionType::get(Type::getVoidTy(m_context->Context), {}, /* isVarArg */ false);
                });
                _builder.CreateCall(cppIncrementRefCountFunc, exceptionDataValue);
                _builder.CreateCall(cppEndCatchFunc);

                _builder.CreateResume(resumeOperandValue);
            }
            else if (model == CORINFO_LLVM_EH_NATIVE)
            {
                // We have consumed the native exception. Resume the second pass at our caller.
                Function* resume = getOrCreateKnownLlvmFunction("RhpLlvmResumeException", [this]() {
                    return FunctionType::get(_builder.getVoidTy(), false);
                });
                _builder.CreateCall(resume);
                _builder.CreateUnreachable();
            }
            else
            {
                setRegion(_builder.CreateStore(_builder.getInt32(1), getOrCreateExceptionThrownAddressValue()),
                          LlvmMemoryRegion::RuntimeData);

                llvm::BasicBlock* exceptionReturnLlvmBlock = getOrCreateExceptionThrownReturnBlock();
                exceptionReturnLlvmBlock->moveAfter(resumeLlvmBlock);
                _builder.CreateBr(exceptionReturnLlvmBlock);
            }

            funcInfo.ResumeLlvmBlock = resumeLlvmBlock;
            funcData.InsertBeforeLlvmBlock = resumeLlvmBlock;
        }

        // We will consider unwind blocks to be inside the handler itself for this emit context.
        LlvmBlockRange unwindLlvmBlocks(unwindLlvmBlock);
        setCurrentEmitContext(funcIdx, ehDsc->ebdEnclosingTryIndex, ehIndex, &unwindLlvmBlocks);

        // The unwind blocks are not "user" code, but when LLVM inlines the funclets they call, the frames of the
        // funclets show the line of the call: use the one of the handler, not line zero.
        _builder.SetCurrentDebugLocation(m_diFunction != nullptr ? getDebugLocationForHandler(ehDsc) : nullptr);

        // Set up entry to the native "catch".
        if (model == CORINFO_LLVM_EH_NATIVE)
        {
            // As in the C++ model, local unwinds branch to the block immediately after the
            // landing pad. Do not retain native exception state while executing managed code.
            llvm::BasicBlock* localUnwind = createInlineLlvmBlock();
            if (m_context->Module.getTargetTriple().isOSWindows())
            {
                Function* filter = getOrCreateKnownLlvmFunction("RhpLlvmExceptionFilter", [this, ptrLlvmType]() {
                    return FunctionType::get(_builder.getInt32Ty(), {ptrLlvmType, ptrLlvmType}, false);
                });
                auto* dispatch = _builder.CreateCatchSwitch(llvm::ConstantTokenNone::get(m_context->Context), nullptr, 1);
                auto* pad = llvm::BasicBlock::Create(m_context->Context, "seh", llvmFunc);
                dispatch->addHandler(pad);
                _builder.SetInsertPoint(pad);
                _builder.CreateCatchRet(_builder.CreateCatchPad(dispatch, filter), localUnwind);
            }
            else
            {
                // Match only the transport thrown by NativeExceptionHandling.cpp.
                auto* landingPad = _builder.CreateLandingPad(cppExcTupleLlvmType, 1);
                landingPad->addClause(getOrCreateDataSymbol("_ZTI20LlvmManagedException"));
                Function* endCatch = getOrCreateKnownLlvmFunction("RhpLlvmEndCatch", [this, ptrLlvmType]() {
                    return FunctionType::get(_builder.getVoidTy(), {ptrLlvmType}, false);
                });
                _builder.CreateCall(endCatch, _builder.CreateExtractValue(landingPad, 0));
                _builder.CreateBr(localUnwind);
            }
            _builder.SetInsertPoint(localUnwind);
        }
        else if ((model == CORINFO_LLVM_EH_CPP) || (model == CORINFO_LLVM_EH_EMULATED))
        {
            if (model == CORINFO_LLVM_EH_CPP)
            {
                llvm::LandingPadInst* landingPadInst = _builder.CreateLandingPad(cppExcTupleLlvmType, 1);
                landingPadInst->addClause(nullValue); // Catch all C++ exceptions.

                Value* exceptionDataValue = _builder.CreateExtractValue(landingPadInst, 0);
                _builder.CreateCall(cppBeginCatchFunc, exceptionDataValue);
                _builder.CreateStore(landingPadInst, cppExcTupleAlloca);
            }
            else
            {
                setRegion(_builder.CreateStore(_builder.getInt32(0), getOrCreateExceptionThrownAddressValue()),
                          LlvmMemoryRegion::RuntimeData);
            }

            // The "local" unwind block. Nested dispatches (if any) will branch to it.
            llvm::BasicBlock* localUnwindLlvmBlock = createInlineLlvmBlock();
            _builder.CreateBr(localUnwindLlvmBlock);
            _builder.SetInsertPoint(localUnwindLlvmBlock);
        }
        else
        {
            Value* enclosingPad;
            llvm::CatchPadInst* enclosingCatchPad = getCatchPadForHandler(ehDsc->ebdEnclosingHndIndex);
            if ((enclosingCatchPad != nullptr) && (enclosingCatchPad->getFunction() == llvmFunc))
            {
                enclosingPad = enclosingCatchPad;
            }
            else
            {
                enclosingPad = llvm::ConstantTokenNone::get(m_context->Context);
            }
            llvm::BasicBlock* outerUnwindLlvmBlock = getUnwindLlvmBlockForCurrentInvoke();
            llvm::CatchSwitchInst* catchSwitchInst = _builder.CreateCatchSwitch(enclosingPad, outerUnwindLlvmBlock, 1);

            llvm::BasicBlock* catchPadLlvmBlock = createInlineLlvmBlock();
            catchSwitchInst->addHandler(catchPadLlvmBlock);

            _builder.SetInsertPoint(catchPadLlvmBlock); // Catch all C++ exceptions.
            llvm::CatchPadInst* catchPadInst = _builder.CreateCatchPad(catchSwitchInst, nullValue);

            // Emit this intrinsic so that we get "typed" WASM "catch" instructions, which will not catch any foreign
            // exceptions, like "catch_all" would. While foreign exceptions propagating through managed code are UB in
            // the general case, "exit" C call and thus "Environment.Exit" use them and so are exempted.
            _builder.CreateIntrinsic(llvm::Intrinsic::wasm_get_exception, {catchPadInst});
        }

        // Eagerly initialize the unwind block to emit the calls below.
        pEHRegionInfo->UnwindBlock = unwindLlvmBlock;

        if (ehDsc->HasCatchHandler())
        {
            // Generate the full set of mutually protecting handlers we have, inner (first) to outer (last).
            unsigned hndEHIndex = innermostMutuallyProtectingRegionMap[ehIndex];
            while (hndEHIndex <= ehIndex)
            {
                EHRegionInfo* pHndRegionInfo = &getEHRegionInfo(hndEHIndex);

                // Call the runtime to determine whether this catch should handle the exception. Note how we must do so
                // even if we know the catch handler is statically unreachable. This is both because the runtime assumes
                // we will (in other words, it assumes that for a given first pass, the second pass will visit the exact
                // same set of "unwind sites" as was specified in the EH info), and because we may need to unlink some
                // virtual unwind frames. Now, if "m_unwindIndexMap" is null, this catch is truly unreachable, still, we
                // generate it to simpify the rest of the system (unwind index insertion is more precise than SSA).
                unsigned hndUnwindIndex = (m_unwindIndexMap != nullptr) ? m_unwindIndexMap->Bottom(hndEHIndex)
                                                                        : UNWIND_INDEX_NOT_IN_TRY;
                Value* caughtValue = emitHelperCall(CORINFO_HELP_LLVM_EH_CATCH, getIntPtrConst(hndUnwindIndex));
                pHndRegionInfo->CatchArgValue = caughtValue;

                // Yes if we get not-"null" back, otherwise continue unwinding.
                Value* callCatchValue = _builder.CreateIsNotNull(caughtValue);
                llvm::BasicBlock* continueUnwindLlvmBlock;
                if (hndEHIndex == ehIndex)
                {
                    llvm::BasicBlock* currentLlvmBlock = _builder.GetInsertBlock();

                    continueUnwindLlvmBlock = createInlineLlvmBlock();
                    _builder.SetInsertPoint(continueUnwindLlvmBlock);
                    emitUnwindToOuterHandler();

                    _builder.SetInsertPoint(currentLlvmBlock);
                }
                else
                {
                    pHndRegionInfo->UnwindBlock = unwindLlvmBlock;
                    continueUnwindLlvmBlock = createInlineLlvmBlock();
                }

                EHblkDsc* hndDsc = _compiler->ehGetDsc(hndEHIndex);
                if (isReachable(hndDsc->ebdHndBeg))
                {
                    llvm::BasicBlock* catchLlvmBlock = getFirstLlvmBlockForBlock(hndDsc->ebdHndBeg);
                    _builder.CreateCondBr(callCatchValue, catchLlvmBlock, continueUnwindLlvmBlock);
                }
                else // An unreachable handler; the runtime will always continue unwinding.
                {
                    _builder.CreateBr(continueUnwindLlvmBlock);
                }

                _builder.SetInsertPoint(continueUnwindLlvmBlock);
                hndEHIndex = hndDsc->ebdEnclosingTryIndex;
            }
        }
        else if (ehDsc->HasFinallyHandler())
        {
            emitCallOrInvoke(getLlvmFunctionForIndex(ehDsc->ebdFuncIndex), getShadowStack(), CSF_FUNCLET);
            emitUnwindToOuterHandlerFromFault();
        }
        else
        {
            assert(ehDsc->HasFaultHandler());
            _builder.CreateBr(getFirstLlvmBlockForBlock(ehDsc->ebdHndBeg));
        }

        funcData.InsertBeforeLlvmBlock = unwindLlvmBlocks.FirstBlock;
    }

    setCurrentEmitContextForBlock(ambientEmitContextBlock);
}

void Llvm::generateBlocks()
{
    // When optimizing, we'll have built SSA and so have to process the blocks in the dominator pre-order
    // for SSA uses to be available at the point we request them.
    if (_compiler->m_domTree != nullptr)
    {
        class LlvmCompileDomTreeVisitor : public DomTreeVisitor<LlvmCompileDomTreeVisitor>
        {
            Llvm* m_llvm;

        public:
            LlvmCompileDomTreeVisitor(Compiler* compiler, Llvm* llvm)
                : DomTreeVisitor(compiler)
                , m_llvm(llvm)
            {
            }

            void PreOrderVisit(BasicBlock* block) const
            {
                m_llvm->generateBlock(block);
            }
        };

        LlvmCompileDomTreeVisitor visitor(_compiler, this);
        visitor.WalkTree(_compiler->m_domTree);
    }
    else
    {
        // When not optimizing, simply generate all of the blocks in layout order.
        for (BasicBlock* block : _compiler->Blocks())
        {
            generateBlock(block);
        }
    }
}

void Llvm::generateBlock(BasicBlock* block)
{
    JITDUMP("\n=============== Generating ");
    JITDUMPEXEC(block->dspBlockHeader(_compiler, /* showKind */ true, /* showFlags */ true));

    setCurrentEmitContextForBlock(block);
    m_lastAsyncCallContinuationValue = nullptr;

    if (block == _compiler->fgFirstBB)
    {
        assert(m_prologEnd != nullptr);
        generateEarlyProlog();
    }

    for (GenTree* node : LIR::AsRange(block))
    {
        if (node == m_prologEnd)
        {
            generateLateProlog();
        }

        visitNode(node);

        if (node == m_reversePInvokeShadowStackDef)
        {
            // The reverse P/Invoke helper has only stored the transition frame, which fits in the guard zone the
            // runtime leaves above the limit. Check the rest of the frame fits before the prolog stores to it. The
            // helper has already aligned the shadow stack.
            emitShadowStackOverflowCheck(getShadowStack(), TARGET_POINTER_SIZE, /* mayStartAboveLimit */ true);
        }
    }

    switch (block->GetKind())
    {
        case BBJ_ALWAYS:
        case BBJ_CALLFINALLYRET:
            _builder.CreateBr(getFirstLlvmBlockForBlock(block->GetTarget()));
            break;
        case BBJ_THROW:
            _builder.CreateUnreachable();
            break;
        case BBJ_EHFINALLYRET:
            // NAOT-LLVM: main represents endfinally by the block kind alone.
            if (getTerminatorOrNull(_builder.GetInsertBlock()) == nullptr)
            {
                _builder.CreateRetVoid();
            }
            break;
        case BBJ_EHFAULTRET:
            // "fgCreateMonitorTree" forgets to insert RETFILT nodes for some faults. Compensate.
            if (getTerminatorOrNull(_builder.GetInsertBlock()) == nullptr)
            {
                emitUnwindToOuterHandlerFromFault();
            }
            break;
        case BBJ_EHCATCHRET:
            buildCatchRet(block);
            break;
        case BBJ_CALLFINALLY:
            buildCallFinally(block);
            break;
        default:
            break;
    }
}

void Llvm::generatePhis()
{
    // LLVM requires PHI inputs to match the list of predecessors exactly, which is different from IR in two ways:
    //
    // 1. IR doesn't insert inputs for the same definition coming from multiple blocks (it picks the first block
    //    renamer encounters as the "gtPredBB" one). We deal with this by disabling this behavior in SSA builder
    //    directly.
    // 2. IR doesn't insert inputs for different outgoing edges from the same block. For conditional branches,
    //    we simply don't generate the degenerate case. For switches, we compensate for this here, by inserting
    //    "duplicate" entries into PHIs in case the count of incoming LLVM edges did not match the count of IR
    //    entries. This is simpler to do here than in SSA builder because SSA builder uses successor iterators
    //    which explicitly filter out duplicates; creating those that do not would be an intrusive change. This
    //    can (should) be reconsidered this once/if we are integrated directly into upstream.
    //
    struct PredEdge
    {
        BasicBlock* PredBlock;
        BasicBlock* SuccBlock;

        static bool Equals(const PredEdge& left, const PredEdge& right)
        {
            return (left.PredBlock == right.PredBlock) && (left.SuccBlock == right.SuccBlock);
        }

        static unsigned GetHashCode(const PredEdge& edge)
        {
            return edge.PredBlock->bbNum ^ edge.SuccBlock->bbNum;
        }
    };

    SmallHashTable<PredEdge, unsigned, 8, PredEdge> predCountMap(_compiler->getAllocator(CMK_Codegen));
    auto getPhiPredCount = [&](BasicBlock* predBlock, BasicBlock* phiBlock) -> unsigned {
        if (predBlock->GetKind() != BBJ_SWITCH)
        {
            return 1;
        }

        unsigned predCount = 0;
        if (!predCountMap.TryGetValue({predBlock, phiBlock}, &predCount))
        {
            // Eagerly memoize all of the switch edge counts to avoid quadratic behavior.
            for (FlowEdge* edge : phiBlock->PredEdges())
            {
                BasicBlock* edgePredBlock = edge->getSourceBlock();
                if (edgePredBlock->GetKind() == BBJ_SWITCH)
                {
                    predCountMap.AddOrUpdate({edgePredBlock, phiBlock}, edge->getDupCount());

                    if (edgePredBlock == predBlock)
                    {
                        predCount = edge->getDupCount();
                    }
                }
            }
        }

        assert(predCount != 0);
        return predCount;
    };

    for (PhiPair phiPair : m_phiPairs)
    {
        llvm::PHINode* llvmPhiNode = phiPair.LlvmPhiNode;
        GenTreeLclVar* phiStore = phiPair.StoreNode;

        unsigned lclNum = phiStore->GetLclNum();
        BasicBlock* phiBlock = _compiler->lvaGetDesc(lclNum)->GetPerSsaData(phiStore->GetSsaNum())->GetBlock();

        for (GenTreePhi::Use& use : phiStore->Data()->AsPhi()->Uses())
        {
            GenTreePhiArg* phiArg = use.GetNode()->AsPhiArg();
            Value* phiArgValue = _localsMap[{lclNum, phiArg->GetSsaNum()}];
            BasicBlock* predBlock = phiArg->gtPredBB;
            llvm::BasicBlock* llvmPredBlock = getLastLlvmBlockForBlock(predBlock);

            unsigned llvmPredCount = getPhiPredCount(predBlock, phiBlock);
            for (unsigned i = 0; i < llvmPredCount; i++)
            {
                llvmPhiNode->addIncoming(phiArgValue, llvmPredBlock);
            }
        }
    }
}

void Llvm::generateAuxiliaryArtifacts()
{
    // Currently, the only auxiliary artifact we may need is an alternative exported name for the compiled function.
    int       isExported     = 0;
    StringRef alternativeName = GetAlternativeFunctionName(&isExported);
    if (!alternativeName.empty())
    {
        Function* llvmFuncDef = getRootLlvmFunction();
        llvm::GlobalValue* existingDecl = m_context->Module.getNamedValue(alternativeName);
        if (existingDecl != nullptr)
        {
            // We already have something under this name. Currenly, this can only be a function declaration, e. g.
            // if something referenced a helper using this alternative name, which is usually the unmangled one,
            // so it's pretty common. We need to replace the declaration with the defined function to avoid double
            // definition problems.
            assert(llvm::isa<Function>(existingDecl));
            if (!existingDecl->isDeclaration())
            {
                // E. g. two different UCOs exported under the same name. This BADCODE is not very deterministic,
                // since it depends on whether we happen to have the two offending functions in the same module
                // or not. Ideally, we would devise a more robust scheme for dealing with this error.
                BADCODE("Double definition");
            }

            existingDecl->replaceAllUsesWith(llvmFuncDef);
            existingDecl->eraseFromParent();
        }

        llvm::GlobalAlias* alias = llvm::GlobalAlias::create(alternativeName, llvmFuncDef);
        const llvm::Triple& triple = m_context->Module.getTargetTriple();
        if (isExported && triple.isOSBinFormatCOFF())
        {
            alias->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
        }
        else if (!triple.isWasm() && !triple.isOSBinFormatCOFF() && !isExported)
        {
            alias->setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
    }
}

void Llvm::verifyGeneratedCode()
{
#ifdef DEBUG
    VerifyAllOptimizationRequirementsSatisfied();

    for (unsigned funcIdx = 0; funcIdx < _compiler->compFuncCount(); funcIdx++)
    {
        Function* llvmFunc = m_functions[funcIdx].LlvmFunction;
        if (llvmFunc != nullptr)
        {
            assert(!llvm::verifyFunction(*llvmFunc, &llvm::errs()));
        }
    }
#endif // DEBUG
}

void Llvm::displayGeneratedCode()
{
    if (VERBOSE || _compiler->opts.disAsm)
    {
        JITDUMP("\n===================================================================================================================\n");
        JITDUMP("LLVM IR for %s after codegen:\n", _compiler->info.compFullName);
        JITDUMP("-------------------------------------------------------------------------------------------------------------------\n\n");

        for (unsigned funcIdx = 0; funcIdx < _compiler->compFuncCount(); funcIdx++)
        {
            Function* llvmFunc = m_functions[funcIdx].LlvmFunction;
            if (llvmFunc != nullptr)
            {
                displayValue(llvmFunc);
            }
        }
    }
}

Value* Llvm::getGenTreeValue(GenTree* op)
{
    return _sdsuMap[op];
}

//------------------------------------------------------------------------
// consumeValue: Get the Value* "node" produces when consumed as "targetLlvmType".
//
// During codegen, we follow the "normalize on demand" convention, i. e.
// the IR nodes produce "raw" values that have exactly the types of nodes,
// preserving small types, pointers, etc. However, the user in the IR
// consumes "actual" types, and this is the method where we normalize
// to those types. We could have followed the reverse convention and
// normalized on production of "Value*"s, but we presume the "on demand"
// convention is more efficient LLVM-IR-size-wise. It allows us to avoid
// situations where we'd be upcasting only to immediately truncate, which
// would be the case for small typed arguments and relops feeding jumps,
// to name a few examples.
//
// Arguments:
//    node           - the node for which to obtain the normalized value of
//    targetLlvmType - the LLVM type through which the user uses "node"
//
// Return Value:
//    The normalized value, of "targetLlvmType" type.
//
Value* Llvm::consumeValue(GenTree* node, Type* targetLlvmType)
{
    assert(!node->isContained());
    Value* nodeValue = getGenTreeValue(node);
    Value* finalValue = nodeValue;

    if (nodeValue->getType() != targetLlvmType)
    {
        if (nodeValue->getType()->isPointerTy() && targetLlvmType->isPointerTy())
        {
            return _builder.CreateAddrSpaceCast(nodeValue, targetLlvmType);
        }

        // Pointer -> integer.
        if (nodeValue->getType()->isPointerTy() && targetLlvmType->isIntegerTy())
        {
            assert(targetLlvmType->getPrimitiveSizeInBits() <= TARGET_POINTER_BITS);
            return _builder.CreatePtrToInt(nodeValue, targetLlvmType);
        }

        // Integer -> pointer.
        Type* targetPtrType = nullptr;
        if (nodeValue->getType()->isIntegerTy() && targetLlvmType->isPointerTy())
        {
            Type* intPtrLlvmType = getIntPtrLlvmType();
            if (nodeValue->getType() == intPtrLlvmType)
            {
                return _builder.CreateIntToPtr(nodeValue, targetLlvmType);
            }

            targetPtrType = targetLlvmType;
            targetLlvmType = intPtrLlvmType;
        }

        // int and smaller int conversions
        assert(targetLlvmType->isIntegerTy() && nodeValue->getType()->isIntegerTy() &&
               nodeValue->getType()->getPrimitiveSizeInBits() <= TARGET_POINTER_BITS &&
               targetLlvmType->getPrimitiveSizeInBits() <= TARGET_POINTER_BITS);
#ifdef TARGET_64BIT
        if ((nodeValue->getType()->getPrimitiveSizeInBits() == 32) && (targetLlvmType->getPrimitiveSizeInBits() == 64))
        {
            // Implicit widening of "int" to "native int", which IL defines as sign-extending.
            finalValue = _builder.CreateSExt(nodeValue, targetLlvmType);
        }
        else
#endif // TARGET_64BIT
        if (nodeValue->getType()->getPrimitiveSizeInBits() < targetLlvmType->getPrimitiveSizeInBits())
        {
            var_types trueNodeType = TYP_UNDEF;

            switch (node->OperGet())
            {
                case GT_CALL:
                    trueNodeType = JITtype2varType(node->AsCall()->gtCorInfoType);
                    break;

                case GT_LCL_VAR:
                    trueNodeType = _compiler->lvaGetDesc(node->AsLclVarCommon())->TypeGet();
                    break;

                case GT_EQ:
                case GT_NE:
                case GT_LT:
                case GT_LE:
                case GT_GE:
                case GT_GT:
                    // This is the special case for relops. Ordinary codegen "just knows" they need zero-extension.
                    assert(nodeValue->getType() == Type::getInt1Ty(m_context->Context));
                    trueNodeType = TYP_UBYTE;
                    break;

                case GT_CAST:
                    trueNodeType = node->AsCast()->CastToType();
                    break;

                default:
                    trueNodeType = node->TypeGet();
                    break;
            }

            assert(varTypeIsSmall(trueNodeType));

            finalValue = varTypeIsSigned(trueNodeType) ? _builder.CreateSExt(nodeValue, targetLlvmType)
                                                       : _builder.CreateZExt(nodeValue, targetLlvmType);
        }
        else
        {
            // Truncate.
            finalValue = _builder.CreateTrunc(nodeValue, targetLlvmType);
        }

        if (targetPtrType != nullptr)
        {
            finalValue = _builder.CreateIntToPtr(finalValue, targetPtrType);
        }
    }

    return finalValue;
}

// Keep the base address space on GEPs and memory operations. Only integer
// addresses need conversion to a raw pointer.
Value* Llvm::consumeAddress(GenTree* node)
{
    Value* value = getGenTreeValue(node);
    return value->getType()->isPointerTy() ? value : consumeValue(node, getPtrLlvmType());
}

void Llvm::mapGenTreeToValue(GenTree* node, Value* nodeValue)
{
    assert(nodeValue != nullptr);
    if (node->IsValue())
    {
        _sdsuMap.Set(node, nodeValue);
    }
}

void Llvm::visitNode(GenTree* node)
{
#ifdef DEBUG
    JITDUMPEXEC(_compiler->gtDispLIRNode(node, "Generating: "));
    auto lastInstrIter = --_builder.GetInsertPoint();
    llvm::BasicBlock* lastLlvmBlock = _builder.GetInsertBlock(); // For instructions spanning multiple blocks.
#endif // DEBUG

    if (node->isContained())
    {
        // Contained nodes generate code as part of the parent.
        return;
    }

    switch (node->OperGet())
    {
        case GT_ADD:
            buildAdd(node->AsOp());
            break;
        case GT_SUB:
            buildSub(node->AsOp());
            break;
        case GT_LEA:
            buildAddrMode(node->AsAddrMode());
            break;
        case GT_DIV:
        case GT_MOD:
        case GT_UDIV:
        case GT_UMOD:
            buildDivMod(node);
            break;
        case GT_ROL:
        case GT_ROR:
            buildRotate(node->AsOp());
            break;
        case GT_CALL:
        {
            // A call can be on another line than the statement containing it.
            llvm::DebugLoc statementLocation = _builder.getCurrentDebugLocation();
            llvm::DILocation* callLocation = getCallDebugLocation(node->AsCall());
            if (callLocation != nullptr)
            {
                _builder.SetCurrentDebugLocation(callLocation);
            }

            buildCall(node->AsCall());

            if (callLocation != nullptr)
            {
                _builder.SetCurrentDebugLocation(statementLocation);
            }
        }
        break;
        case GT_CAST:
            buildCast(node->AsCast());
            break;
        case GT_LCLHEAP:
            buildLclHeap(node->AsUnOp());
            break;
        case GT_CNS_DBL:
            buildCnsDouble(node->AsDblCon());
            break;
        case GT_CNS_INT:
        case GT_CNS_LNG:
            buildIntegralConst(node->AsIntConCommon());
            break;
        case GT_PHYSREG:
            buildPhysReg(node->AsPhysReg());
            break;
        case GT_IND:
            buildInd(node->AsIndir());
            break;
        case GT_SELECT:
        {
            // NAOT-LLVM: main also runs if-conversion for the portable target.
            GenTreeConditional* select = node->AsConditional();
            Value* cond = getGenTreeValue(select->gtCond);
            if (!cond->getType()->isIntegerTy(1))
            {
                cond = _builder.CreateIsNotNull(cond);
            }
            Type* type = getLlvmTypeForVarType(node->TypeGet());
            Value* whenTrue = consumeValue(select->gtOp1, type);
            Value* whenFalse = consumeValue(select->gtOp2, type);
            mapGenTreeToValue(node, _builder.CreateSelect(cond, whenTrue, whenFalse));
            break;
        }
        case GT_JTRUE:
            buildJTrue(node);
            break;
        case GT_SWITCH:
            buildSwitch(node->AsUnOp());
            break;
        case GT_PHI:
            buildEmptyPhi(node->AsPhi());
            break;
        case GT_LCL_FLD:
            buildLocalField(node->AsLclFld());
            break;
        case GT_STORE_LCL_FLD:
            buildStoreLocalField(node->AsLclFld());
            break;
        case GT_LCL_VAR:
            buildLocalVar(node->AsLclVar());
            break;
        case GT_STORE_LCL_VAR:
            buildStoreLocalVar(node->AsLclVar());
            break;
        case GT_LCL_ADDR:
            buildLocalVarAddr(node->AsLclVarCommon());
            break;
        case GT_LSH:
        case GT_RSH:
        case GT_RSZ:
            buildShift(node->AsOp());
            break;
        case GT_INTRINSIC:
            buildIntrinsic(node->AsIntrinsic());
            break;
        case GT_XAND:
        case GT_XORR:
        case GT_XADD:
        case GT_XCHG:
            buildAtomicOp(node->AsIndir());
            break;
        case GT_CMPXCHG:
            buildCmpXchg(node->AsCmpXchg());
            break;
        case GT_MEMORYBARRIER:
            buildMemoryBarrier(node);
            break;
        case GT_EQ:
        case GT_NE:
        case GT_LE:
        case GT_LT:
        case GT_GE:
        case GT_GT:
            buildCmp(node->AsOp());
            break;
        case GT_NEG:
        case GT_NOT:
        case GT_BSWAP:
        case GT_BSWAP16:
        case GT_BITCAST:
            buildUnaryOperation(node);
            break;
        case GT_NULLCHECK:
            buildNullCheck(node->AsIndir());
            break;
        case GT_BOUNDS_CHECK:
            buildBoundsCheck(node->AsBoundsChk());
            break;
        case GT_CKFINITE:
            buildCkFinite(node->AsUnOp());
            break;
        case GT_BLK:
            buildBlk(node->AsBlk());
            break;
        case GT_PHI_ARG:
            break;
        case GT_CATCH_ARG:
            buildCatchArg(node);
            break;
        case GT_RETURN:
        case GT_RETFILT:
            buildReturn(node);
            break;
        case GT_RETURN_SUSPEND:
            buildReturnSuspend(node->AsUnOp());
            break;
        case GT_ASYNC_CONTINUATION:
            buildAsyncContinuation(node);
            break;
        case GT_ASYNC_RESUME_INFO:
            buildAsyncResumeInfo(node->AsVal());
            break;
        case GT_RECORD_ASYNC_RESUME:
            // Used for reporting the native offsets of resumption points; we do not have those.
            break;
        case GT_STOREIND:
            buildStoreInd(node->AsStoreInd());
            break;
        case GT_STORE_BLK:
            buildStoreBlk(node->AsBlk());
            break;
        case GT_MUL:
        case GT_AND:
        case GT_OR:
        case GT_XOR:
            buildBinaryOperation(node);
            break;
        case GT_KEEPALIVE:
            buildKeepAlive(node->AsUnOp());
            break;
        case GT_IL_OFFSET:
            buildILOffset(node->AsILOffset());
            break;
        case GT_NO_OP:
        case GT_NOP:
            // NOP is a true no-op, while NO_OP is usually used to help generate correct debug info.
            // The latter use case is not representable in LLVM, so we don't need to do anything.
            break;
        case GT_JMP:
            NYI("LLVM/GT_JMP"); // Requires support for explicit tailcalls.
            break;
#ifdef FEATURE_SIMD
        case GT_CNS_VEC:
            buildCnsVec(node->AsVecCon());
            break;
#endif // FEATURE_SIMD
#ifdef FEATURE_HW_INTRINSICS
        case GT_HWINTRINSIC:
            buildHWIntrinsic(node->AsHWIntrinsic());
            break;
#endif // FEATURE_HW_INTRINSICS
        default:
            unreached();
    }

#ifdef DEBUG
    // Dump all instructions that contributed to the code generated by this node.
    //
    if (_compiler->verbose)
    {
        for (llvm::BasicBlock* llvmBlock = lastLlvmBlock; llvmBlock != _builder.GetInsertBlock()->getNextNode();
             llvmBlock = llvmBlock->getNextNode())
        {
            for (auto instrIter = (llvmBlock == lastLlvmBlock) ? ++lastInstrIter : llvmBlock->begin();
                 instrIter != llvmBlock->end(); ++instrIter)
            {
                displayValue(&*instrIter);
            }
        }
    }
#endif // DEBUG
}

void Llvm::buildLocalVar(GenTreeLclVar* lclVar)
{
    Value*       llvmRef;
    unsigned int lclNum = lclVar->GetLclNum();
    unsigned int ssaNum = lclVar->GetSsaNum();
    LclVarDsc*   varDsc = _compiler->lvaGetDesc(lclVar);

    if (lclVar->HasSsaName())
    {
        llvmRef = _localsMap[{lclNum, ssaNum}];
    }
    else
    {
        llvmRef = _builder.CreateLoad(getLlvmTypeForLclVar(varDsc), getLocalAddr(lclNum));
        setSimdAccessAlignment(llvmRef);
    }

    // Implicit truncating from long to int.
    if ((varDsc->TypeGet() == TYP_LONG) && lclVar->TypeIs(TYP_INT))
    {
        // On 64 bit targets, native int locals (e. g. "ptr" parameters) may be represented as LLVM pointers.
        Type* int32Type = Type::getInt32Ty(m_context->Context);
        llvmRef = llvmRef->getType()->isPointerTy() ? _builder.CreatePtrToInt(llvmRef, int32Type)
                                                    : _builder.CreateTrunc(llvmRef, int32Type);
    }

    mapGenTreeToValue(lclVar, llvmRef);
}

void Llvm::buildStoreLocalVar(GenTreeLclVar* lclVar)
{
    unsigned lclNum = lclVar->GetLclNum();
    LclVarDsc* varDsc = _compiler->lvaGetDesc(lclVar);
    Type* destLlvmType = getLlvmTypeForLclVar(varDsc);
    Value* localValue = nullptr;

    // zero initialization check
    if (lclVar->TypeIs(TYP_STRUCT) && lclVar->gtGetOp1()->IsIntegralConst(0))
    {
        localValue = llvm::Constant::getNullValue(destLlvmType);
    }
    else
    {
        localValue = consumeValue(lclVar->Data(), destLlvmType);
    }

    if (lclVar->HasSsaName())
    {
        if (lclVar->Data()->OperIs(GT_PHI))
        {
            m_phiPairs.push_back({lclVar, llvm::cast<llvm::PHINode>(localValue)});
        }

        _localsMap.Set({lclNum, lclVar->GetSsaNum()}, localValue);
        assignDebugVariable(lclNum, localValue);
    }
    else
    {
        setSimdAccessAlignment(_builder.CreateStore(localValue, getLocalAddr(lclNum)));
    }
}

// in case we haven't seen the phi args yet, create just the phi nodes and fill in the args at the end
void Llvm::buildEmptyPhi(GenTreePhi* phi)
{
    LclVarDsc* varDsc = _compiler->lvaGetDesc(phi->Uses().begin()->GetNode()->AsPhiArg());
    Type* lclLlvmType = getLlvmTypeForLclVar(varDsc);
    llvm::PHINode* llvmPhiNode = _builder.CreatePHI(lclLlvmType, 2);

    mapGenTreeToValue(phi, llvmPhiNode);
}

void Llvm::buildLocalField(GenTreeLclFld* lclFld)
{
    unsigned lclNum = lclFld->GetLclNum();

    ClassLayout* layout = lclFld->TypeIs(TYP_STRUCT) ? lclFld->GetLayout() : nullptr;
    Type* llvmLoadType = (layout != nullptr) ? getLlvmTypeForStruct(lclFld->GetLayout())
                                             : getLlvmTypeForVarType(lclFld->TypeGet());

    // TODO-LLVM: if this is an only value type field, or at offset 0, we can optimize.
    Value* structAddrValue = getLocalAddr(lclNum);
    Value* fieldAddressValue = gepOrAddrInBounds(structAddrValue, lclFld->GetLclOffs());

    llvm::LoadInst* loadValue = _builder.CreateLoad(llvmLoadType, fieldAddressValue);
    setSimdAccessAlignment(loadValue);
    setLocalFieldAccessAlignment(structAddrValue, lclFld->GetLclOffs(), loadValue);
    mapGenTreeToValue(lclFld, loadValue);
}

void Llvm::buildStoreLocalField(GenTreeLclFld* lclFld)
{
    GenTree* data = lclFld->Data();
    ClassLayout* layout = lclFld->TypeIs(TYP_STRUCT) ? lclFld->GetLayout() : nullptr;
    Value* lclAddrValue = getLocalAddr(lclFld->GetLclNum());
    Value* addrValue = gepOrAddrInBounds(lclAddrValue, lclFld->GetLclOffs());

    if (lclFld->TypeIs(TYP_STRUCT) && genActualTypeIsInt(data))
    {
        consumeInitValAndEmitInitBlk(data, addrValue, layout, llvm::Align(1));
    }
    else
    {
        Type* llvmStoreType =
            (layout != nullptr) ? getLlvmTypeForStruct(layout) : getLlvmTypeForVarType(lclFld->TypeGet());
        Value* dataValue = consumeValue(data, llvmStoreType);
        llvm::StoreInst* storeInst = _builder.CreateStore(dataValue, addrValue);
        setSimdAccessAlignment(storeInst);
        setLocalFieldAccessAlignment(lclAddrValue, lclFld->GetLclOffs(), storeInst);
    }
}

//------------------------------------------------------------------------
// setLocalFieldAccessAlignment: Limit the alignment of a local field access.
//
// "GT_LCL_FLD" nodes carry no "unaligned" flag. The access is only as
// aligned as the field's offset within the local allows, which is not
// necessarily the natural alignment of the accessed type (e. g. fields
// of "Pack=1" structs, or reinterpretations of a local).
//
// Arguments:
//    lclAddrValue - The address of the local
//    lclOffs      - Offset of the field within the local
//    loadOrStore  - The load or store instruction accessing the field
//
void Llvm::setLocalFieldAccessAlignment(Value* lclAddrValue, unsigned lclOffs, Instruction* loadOrStore)
{
    llvm::Align lclAlign = llvm::Align(1);
    if (llvm::AllocaInst* allocaInst = llvm::dyn_cast<llvm::AllocaInst>(lclAddrValue))
    {
        lclAlign = allocaInst->getAlign();
    }

    llvm::Align fieldAlign = llvm::commonAlignment(lclAlign, lclOffs);
    if (llvm::LoadInst* load = llvm::dyn_cast<llvm::LoadInst>(loadOrStore))
    {
        load->setAlignment(std::min(load->getAlign(), fieldAlign));
    }
    else
    {
        llvm::StoreInst* store = llvm::cast<llvm::StoreInst>(loadOrStore);
        store->setAlignment(std::min(store->getAlign(), fieldAlign));
    }
}

void Llvm::buildLocalVarAddr(GenTreeLclVarCommon* lclAddr)
{
    unsigned int lclNum = lclAddr->GetLclNum();
    Value* localAddr = getLocalAddr(lclNum);
    mapGenTreeToValue(lclAddr, gepOrAddrInBounds(localAddr, lclAddr->GetLclOffs()));
}

void Llvm::buildAdd(GenTreeOp* node)
{
    GenTree* op1 = node->gtGetOp1();
    GenTree* op2 = node->gtGetOp2();
    Type* op1RawType = getGenTreeValue(op1)->getType();
    Type* op2RawType = getGenTreeValue(op2)->getType();

    Value* addValue;
    if (!node->gtOverflow() && (op1RawType->isPointerTy() || op2RawType->isPointerTy()))
    {
        Value* baseValue = getGenTreeValue(op1RawType->isPointerTy() ? op1 : op2);
        Value* offsetValue = consumeValue(op1RawType->isPointerTy() ? op2 : op1, getIntPtrLlvmType());

        // GEPs scale indices, use type i8 makes them equivalent to the raw offsets we have in IR
        addValue = _builder.CreateGEP(Type::getInt8Ty(m_context->Context), baseValue, offsetValue);
    }
    else
    {
        Type* addLlvmType = getLlvmTypeForVarType(node->TypeGet());
        if (addLlvmType->isPointerTy())
        {
            // ADD<byref>(native int, native int) is valid IR.
            addLlvmType = getIntPtrLlvmType();
        }
        Value* op1Value = consumeValue(op1, addLlvmType);
        Value* op2Value = consumeValue(op2, addLlvmType);

        if (varTypeIsFloating(node))
        {
            addValue = _builder.CreateFAdd(op1Value, op2Value);
        }
        else if (node->gtOverflow())
        {
            llvm::Intrinsic::ID intrinsicId =
                node->IsUnsigned() ? llvm::Intrinsic::uadd_with_overflow : llvm::Intrinsic::sadd_with_overflow;
            addValue = emitCheckedArithmeticOperation(intrinsicId, op1Value, op2Value DEBUGARG(node));
        }
        else
        {
            addValue = _builder.CreateAdd(op1Value, op2Value);
        }
    }

    mapGenTreeToValue(node, addValue);
}

void Llvm::buildSub(GenTreeOp* node)
{
    GenTree* op1 = node->gtGetOp1();
    GenTree* op2 = node->gtGetOp2();

    Value* subValue;
    if (!node->gtOverflow() && getGenTreeValue(op1)->getType()->isPointerTy())
    {
        Value* baseValue = getGenTreeValue(op1);
        Value* subOffsetValue = consumeValue(op2, getIntPtrLlvmType());
        Value* addOffsetValue = _builder.CreateNeg(subOffsetValue);

        // GEPs scale indices, use type i8 makes them equivalent to the raw offsets we have in IR
        subValue = _builder.CreateGEP(Type::getInt8Ty(m_context->Context), baseValue, addOffsetValue);
    }
    else
    {
        Type* subLlvmType = getLlvmTypeForVarType(node->TypeGet());
        if (subLlvmType->isPointerTy())
        {
            // SUB<byref>(native int, ...) is valid (if rare) IR.
            subLlvmType = getIntPtrLlvmType();
        }
        Value* op1Value = consumeValue(op1, subLlvmType);
        Value* op2Value = consumeValue(op2, subLlvmType);

        if (varTypeIsFloating(node))
        {
            subValue = _builder.CreateFSub(op1Value, op2Value);
        }
        else if (node->gtOverflow())
        {
            llvm::Intrinsic::ID intrinsicId =
                node->IsUnsigned() ? llvm::Intrinsic::usub_with_overflow: llvm::Intrinsic::ssub_with_overflow;
            subValue = emitCheckedArithmeticOperation(intrinsicId, op1Value, op2Value DEBUGARG(node));
        }
        else
        {
            subValue = _builder.CreateSub(op1Value, op2Value);
        }
    }

    mapGenTreeToValue(node, subValue);
}

void Llvm::buildAddrMode(GenTreeAddrMode* addrMode)
{
    // Address mode nodes (LEAs) as used in this backend signify two assumptions:
    //  1) The base address points (dynamically) at an allocated object (not null).
    //  2) The offset addition will never overflow.
    // Using LEAs in such a manner allows us to translate them to inbounds geps.
    //
    assert(addrMode->HasBase() && !addrMode->HasIndex());

    Value* baseValue = consumeAddress(addrMode->Base());
    Value* addrModeValue = gepOrAddrInBounds(baseValue, addrMode->Offset());

    mapGenTreeToValue(addrMode, addrModeValue);
}

void Llvm::buildDivMod(GenTree* node)
{
    GenTree* dividendNode = node->gtGetOp1();
    GenTree* divisorNode = node->gtGetOp2();
    Type* llvmType = getLlvmTypeForVarType(node->TypeGet());
    Value* dividendValue = consumeValue(dividendNode, llvmType);
    Value* divisorValue  = consumeValue(divisorNode, llvmType);
    Value* divModValue   = nullptr;

    ExceptionSetFlags exceptions = node->OperExceptions(_compiler);
    if (m_context->ImplicitChecks && node->TypeIs(TYP_INT, TYP_LONG) && !divisorNode->OperIsConst() &&
        ((exceptions & (ExceptionSetFlags::DivideByZeroException | ExceptionSetFlags::ArithmeticException)) != ExceptionSetFlags::None))
    {
        bool isSigned = node->OperIs(GT_DIV, GT_MOD);
        bool isLong = node->TypeIs(TYP_LONG);
        StringRef instruction = isSigned ? (isLong ? "cqto\n0: idivq $3" : "cltd\n0: idivl $3")
                                         : (isLong ? "xorl %edx, %edx\n0: divq $3" : "xorl %edx, %edx\n0: divl $3");
        // The divisor must survive the high-half setup, even when the dividend
        // and divisor are identical. idiv and div define both quotient and remainder.
        Type* pair = llvm::StructType::get(m_context->Context, {llvmType, llvmType});
        Value* result = emitFaultingInstruction(node, pair, {dividendValue, divisorValue}, instruction,
            "=&{ax},=&{dx},0,r,!i,~{flags}", isSigned ? CORINFO_HELP_OVERFLOW : CORINFO_HELP_THROWDIVZERO,
            isSigned ? divisorValue : nullptr);
        mapGenTreeToValue(node, _builder.CreateExtractValue(result, node->OperIs(GT_MOD, GT_UMOD) ? 1 : 0));
        return;
    }
    if ((exceptions & ExceptionSetFlags::DivideByZeroException) != ExceptionSetFlags::None)
    {
        Value* isDivisorZeroValue = _builder.CreateICmpEQ(divisorValue, llvm::ConstantInt::get(llvmType, 0));
        emitJumpToThrowHelper(isDivisorZeroValue, CORINFO_HELP_THROWDIVZERO DEBUGARG(node));
    }
    if ((exceptions & ExceptionSetFlags::ArithmeticException) != ExceptionSetFlags::None)
    {
        // Check for "INT_MIN / -1" (which throws ArithmeticException).
        int64_t minDividend = node->TypeIs(TYP_LONG) ? INT64_MIN : INT32_MIN;
        Value* isDivisorMinusOneValue = _builder.CreateICmpEQ(divisorValue, llvm::ConstantInt::getSigned(llvmType, -1));
        Value* isDividendMinValue = _builder.CreateICmpEQ(dividendValue, llvm::ConstantInt::getSigned(llvmType, minDividend));
        Value* isOverflowValue = _builder.CreateAnd(isDivisorMinusOneValue, isDividendMinValue);
        emitJumpToThrowHelper(isOverflowValue, CORINFO_HELP_OVERFLOW DEBUGARG(node));
    }

    switch (node->OperGet())
    {
        case GT_DIV:
            divModValue = varTypeIsFloating(node) ? _builder.CreateFDiv(dividendValue, divisorValue)
                                                  : _builder.CreateSDiv(dividendValue, divisorValue);
            break;
        case GT_MOD:
            divModValue = varTypeIsFloating(node) ? _builder.CreateFRem(dividendValue, divisorValue)
                                                  : _builder.CreateSRem(dividendValue, divisorValue);
            break;
        case GT_UDIV:
            divModValue = _builder.CreateUDiv(dividendValue, divisorValue);
            break;
        case GT_UMOD:
            divModValue = _builder.CreateURem(dividendValue, divisorValue);
            break;
        default:
            unreached();
    }

    mapGenTreeToValue(node, divModValue);
}

void Llvm::buildRotate(GenTreeOp* node)
{
    assert(node->OperIs(GT_ROL, GT_ROR));

    Type* rotateLlvmType = getLlvmTypeForVarType(node->TypeGet());
    Value* srcValue = consumeValue(node->gtGetOp1(), rotateLlvmType);
    Value* indexValue = consumeValue(node->gtGetOp2(), Type::getInt32Ty(m_context->Context));
    if (indexValue->getType() != rotateLlvmType)
    {
        // The intrinsics require all operands have the same type.
        indexValue = _builder.CreateZExt(indexValue, rotateLlvmType);
    }

    // "Funnel shifts" are the recommended way to implement rotates in LLVM.
    llvm::Intrinsic::ID intrinsicId = node->OperIs(GT_ROL) ? llvm::Intrinsic::fshl : llvm::Intrinsic::fshr;
    Value* rotateValue = _builder.CreateIntrinsic(intrinsicId, rotateLlvmType, {srcValue, srcValue, indexValue});

    mapGenTreeToValue(node, rotateValue);
}

void Llvm::buildCast(GenTreeCast* cast)
{
    var_types castFromType = genActualType(cast->CastOp());
    var_types castToType = cast->CastToType();
    Type* castToLlvmType = getLlvmTypeForVarType(castToType);
    Type* castFromLlvmType = getLlvmTypeForVarType(castFromType);
    Value* castFromValue = consumeValue(cast->CastOp(), castFromLlvmType);
    Value* castValue = nullptr;

    if (cast->gtOverflow())
    {
        Value* isOverflowValue;
        if (varTypeIsFloating(castFromType))
        {
            // Algorithm and values taken verbatim from "utils.cpp", 'Casting from floating point to integer types',
            // with the modification to produce "!isNotOverflow" value directly (via condition reversal).
            double lowerBound;
            double upperBound;
            llvm::CmpInst::Predicate lowerCond = llvm::CmpInst::FCMP_ULE;
            llvm::CmpInst::Predicate upperCond = llvm::CmpInst::FCMP_UGE;
            switch (castToType)
            {
                case TYP_BYTE:
                    lowerBound = -129.0;
                    upperBound = 128.0;
                    break;
                case TYP_UBYTE:
                    lowerBound = -1.0;
                    upperBound = 256.0;
                    break;
                case TYP_SHORT:
                    lowerBound = -32769.0;
                    upperBound = 32768.0;
                    break;
                case TYP_USHORT:
                    lowerBound = -1.0;
                    upperBound = 65536.0;
                    break;
                case TYP_INT:
                    if (castFromType == TYP_FLOAT)
                    {
                        lowerCond = llvm::CmpInst::FCMP_ULT;
                        lowerBound = -2147483648.0;
                    }
                    else
                    {
                        lowerBound = -2147483649.0;
                    }
                    upperBound = 2147483648.0;
                    break;
                case TYP_UINT:
                    lowerBound = -1.0;
                    upperBound = 4294967296.0;
                    break;
                case TYP_LONG:
                    lowerCond = llvm::CmpInst::FCMP_ULT;
                    lowerBound = -9223372036854775808.0;
                    upperBound = 9223372036854775808.0;
                    break;
                case TYP_ULONG:
                    lowerBound = -1.0;
                    upperBound = 18446744073709551616.0;
                    break;
                default:
                    unreached();
            }

            Value* lowerBoundValue = llvm::ConstantFP::get(castFromLlvmType, lowerBound);
            Value* upperBoundValue = llvm::ConstantFP::get(castFromLlvmType, upperBound);
            Value* lowerTestValue = _builder.CreateCmp(lowerCond, castFromValue, lowerBoundValue);
            Value* upperTestValue = _builder.CreateCmp(upperCond, castFromValue, upperBoundValue);
            isOverflowValue = _builder.CreateOr(lowerTestValue, upperTestValue);
        }
        else
        {
            // There are no checked casts to FP types.
            assert(varTypeIsIntegralOrI(castFromType) && varTypeIsIntegral(castToType));

            IntegralRange checkedRange = IntegralRange::ForCastInput(cast);
            int64_t lowerBound = IntegralRange::SymbolicToRealValue(checkedRange.GetLowerBound());
            int64_t upperBound = IntegralRange::SymbolicToRealValue(checkedRange.GetUpperBound());

            Value* checkedValue = castFromValue;
            if (checkedValue->getType()->isPointerTy())
            {
                // Checked casts with byref sources are legal.
                checkedValue = _builder.CreatePtrToInt(checkedValue, getIntPtrLlvmType());
            }

            if (lowerBound != 0)
            {
                // This "add" checking technique was taken from the IR clang generates for "(l <= x) && (x <= u)".
                int64_t addDelta = -lowerBound;
                Value* deltaValue = llvm::ConstantInt::getSigned(castFromLlvmType, addDelta);
                checkedValue = _builder.CreateAdd(checkedValue, deltaValue);

                upperBound += addDelta;
            }

            Value* upperBoundValue = llvm::ConstantInt::get(castFromLlvmType, upperBound);
            isOverflowValue = _builder.CreateCmp(llvm::CmpInst::ICMP_UGT, checkedValue, upperBoundValue);
        }

        emitJumpToThrowHelper(isOverflowValue, CORINFO_HELP_OVERFLOW DEBUGARG(cast));
    }

    switch (castFromType)
    {
        case TYP_BYREF:
            assert(castFromValue->getType()->isPointerTy());
            if (castToType == TYP_I_IMPL)
            {
                // The user is likely to consume this as a pointer; leave the value unchanged.
                castValue = castFromValue;
                break;
            }
            castFromValue = _builder.CreatePtrToInt(castFromValue, getIntPtrLlvmType());
            FALLTHROUGH;

        case TYP_INT:
        case TYP_LONG:
            switch (castToType)
            {
                case TYP_BYTE:
                case TYP_UBYTE:
                case TYP_SHORT:
                case TYP_USHORT:
                case TYP_INT:
                case TYP_UINT:
                    // "Cast(integer -> small type)" is "s/zext<int>(truncate<small type>)".
                    // Here we will truncate and leave the extension for the user to consume.
                    castValue = _builder.CreateTrunc(castFromValue, castToLlvmType);
                    break;

                case TYP_LONG:
                case TYP_ULONG:
                    castValue = cast->IsUnsigned()
                        ? _builder.CreateZExt(castFromValue, castToLlvmType)
                        : _builder.CreateSExt(castFromValue, castToLlvmType);
                    break;

                case TYP_FLOAT:
                case TYP_DOUBLE:
                    castValue = cast->IsUnsigned()
                        ? _builder.CreateUIToFP(castFromValue, castToLlvmType)
                        : _builder.CreateSIToFP(castFromValue, castToLlvmType);
                    break;

                default:
                    unreached();
            }
            break;

        case TYP_FLOAT:
        case TYP_DOUBLE:
            switch (castToType)
            {
                case TYP_FLOAT:
                case TYP_DOUBLE:
                    castValue = _builder.CreateFPCast(castFromValue, castToLlvmType);
                    break;

                // Casts to small types saturate at the bounds of the small type (see "fgMorphExpandCast").
                case TYP_BYTE:
                case TYP_SHORT:
                case TYP_INT:
                case TYP_LONG:
                    castValue = _builder.CreateIntrinsic(castToLlvmType, llvm::Intrinsic::fptosi_sat, castFromValue);
                    break;

                case TYP_UBYTE:
                case TYP_USHORT:
                case TYP_UINT:
                case TYP_ULONG:
                    castValue = _builder.CreateIntrinsic(castToLlvmType, llvm::Intrinsic::fptoui_sat, castFromValue);
                    break;

                default:
                    unreached();
            }
            break;

        default:
            unreached();
    }

    mapGenTreeToValue(cast, castValue);
}

void Llvm::buildLclHeap(GenTreeUnOp* lclHeap)
{
    GenTree* sizeNode = lclHeap->gtGetOp1();
    assert(genActualTypeIsIntOrI(sizeNode));

    Value* sizeValue = consumeValue(sizeNode, getLlvmTypeForVarType(genActualType(sizeNode)));
    Value* lclHeapValue;

    // A zero-sized LCLHEAP yields a null pointer.
    if (sizeNode->IsIntegralConst(0))
    {
        lclHeapValue = llvm::Constant::getNullValue(getPtrLlvmType());
    }
    else
    {
        // Check before the branches below are created: the check adds blocks of its own, and the join block
        // has to stay the last one, for the PHIs in the successors.
        emitNativeStackOverflowCheck(sizeValue);

        llvm::BasicBlock* beforeAllocLlvmBlock = nullptr;
        llvm::BasicBlock* joinLlvmBlock = nullptr;
        if (!sizeNode->IsIntegralConst())
        {
            beforeAllocLlvmBlock = _builder.GetInsertBlock();
            llvm::BasicBlock* allocLlvmBlock = createInlineLlvmBlock();
            joinLlvmBlock = createInlineLlvmBlock();

            Value* zeroSizeValue = llvm::Constant::getNullValue(sizeValue->getType());
            Value* isSizeZeroValue = _builder.CreateICmpEQ(sizeValue, zeroSizeValue);
            _builder.CreateCondBr(isSizeZeroValue, joinLlvmBlock, allocLlvmBlock);
            _builder.SetInsertPoint(allocLlvmBlock);
        }

        // LCLHEAP (aka IL's "localloc") is specified to return a pointer "...aligned so that any built-in
        // data type can be stored there using the stind instructions"; that means 8 bytes for a double.
        llvm::Align lclHeapAlignment(genTypeSize(TYP_DOUBLE));
        llvm::AllocaInst* allocaInst = _builder.CreateAlloca(Type::getInt8Ty(m_context->Context), sizeValue);
        allocaInst->setAlignment(lclHeapAlignment);
        lclHeapValue = allocaInst;

        // "If the localsinit flag on the method is true, the block of memory returned is initialized to 0".
        if (_compiler->info.compInitMem)
        {
            _builder.CreateMemSet(lclHeapValue, _builder.getInt8(0), sizeValue, lclHeapAlignment);
        }

        if (joinLlvmBlock != nullptr)
        {
            llvm::BasicBlock* allocLlvmBlock = _builder.GetInsertBlock();
            _builder.CreateBr(joinLlvmBlock);

            _builder.SetInsertPoint(joinLlvmBlock);
            llvm::PHINode* lclHeapPhi = _builder.CreatePHI(lclHeapValue->getType(), 2);
            lclHeapPhi->addIncoming(lclHeapValue, allocLlvmBlock);
            lclHeapPhi->addIncoming(llvm::Constant::getNullValue(getPtrLlvmType()), beforeAllocLlvmBlock);

            lclHeapValue = lclHeapPhi;
        }
    }

    mapGenTreeToValue(lclHeap, lclHeapValue);
}

// Materialize TLS addresses together with the reverse transition so
// Windows x64 can reuse the module TLS base across calls. Only the
// addresses are invariant. The flag and limit still need fresh loads.
static Value* callbackTlsAddress(Function* fn, Value* symbol)
{
    auto& entry = fn->getEntryBlock();
    llvm::IRBuilder<> builder(&entry, entry.getFirstInsertionPt());
    return builder.CreateThreadLocalAddress(symbol);
}

//------------------------------------------------------------------------
// emitShadowStackOverflowCheck: Fail fast if this method's shadow frame
// does not fit on the shadow stack.
//
// Arguments:
//    shadowStack        - The shadow stack pointer this method's frame starts at
//    alignment          - The alignment the prolog rounds "shadowStack" up to
//    mayStartAboveLimit - Whether "shadowStack" itself may be above the limit
//
// Notes:
//    The shadow stack grows up. A method with a frame passes the end of
//    its frame to its callees, so checking that the end does not pass the
//    limit ("RhpShadowStackLimit", set by the runtime for each thread) is
//    enough to catch any recursion that uses the shadow stack. Methods
//    without a frame pass on the pointer they got and need no check, so
//    managed code never passes a pointer above the limit. The reverse
//    P/Invoke helper may return one, as it aligns the pointer and stores
//    the transition frame there; the runtime leaves a guard zone above the
//    limit for that frame.
//
void Llvm::emitShadowStackOverflowCheck(Value* shadowStack, unsigned alignment, bool mayStartAboveLimit)
{
    if (m_context->NativeGcMaps && (CompactOptions() & 0x200))
        return; // Real allocas use the Windows x64 stack probe.
    unsigned frameSize = getShadowFrameSize(ROOT_FUNC_IDX);
    if ((frameSize == 0) || (JitConfig.JitStackOverflowChecks() == 0))
    {
        return;
    }

    Type* intPtrLlvmType = getIntPtrLlvmType();
    // Defined by the runtime in "Runtime\Llvm\StackOverflow.cpp".
    Value* limitAddrValue = getOrCreateDataSymbol("RhpShadowStackLimit", /* isThreadLocal */ true);
    if (_compiler->opts.IsReversePInvoke() && m_context->Module.getTargetTriple().isOSWindows() &&
        m_context->Module.getTargetTriple().getArch() == llvm::Triple::x86_64)
        limitAddrValue = callbackTlsAddress(_builder.GetInsertBlock()->getParent(), limitAddrValue);
    auto* limit = _builder.CreateLoad(getPtrLlvmType(), limitAddrValue);
    setRegion(limit, LlvmMemoryRegion::RuntimeData);
    if (!mayStartAboveLimit)
        getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).ShadowLimitLoad = limit;
    Value* limitValue = _builder.CreatePtrToInt(limit, intPtrLlvmType);
    Value* shadowStackValue = _builder.CreatePtrToInt(shadowStack, intPtrLlvmType);

    // Compare the room left with the size, as "shadowStack + size" could wrap.
    Value* sizeValue = getIntPtrConst(frameSize);
    if (alignment > TARGET_POINTER_SIZE)
    {
        // Add the padding before the aligned frame: "-shadowStack & (alignment - 1)".
        Value* paddingValue =
            _builder.CreateAnd(_builder.CreateNeg(shadowStackValue), getIntPtrConst(alignment - 1));
        sizeValue = _builder.CreateAdd(sizeValue, paddingValue);
    }
    Value* availableValue = _builder.CreateSub(limitValue, shadowStackValue);
    Value* isOverflowValue = _builder.CreateICmpULT(availableValue, sizeValue);
    // Frames probed by the guard page pass on a pointer that may be above the limit, see
    // "isShadowFrameProbedByGuardPage".
    if (mayStartAboveLimit || m_context->ShadowStackGuardPage)
    {
        // "limit - shadowStack" wraps in this case.
        isOverflowValue = _builder.CreateOr(isOverflowValue, _builder.CreateICmpUGT(shadowStackValue, limitValue));
    }
    emitStackOverflowFailFast(isOverflowValue);
    if (!mayStartAboveLimit)
    {
        llvm::BasicBlock* checkLlvmBlock = _builder.GetInsertBlock()->getSinglePredecessor();
        getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).ShadowLimitCheck =
            llvm::cast<llvm::BranchInst>(checkLlvmBlock->getTerminator());
    }

    // NAOT-LLVM: see "convertShadowStackCheckToProbe".
    unsigned probeOffset = frameSize + alignment - 1;
    if (!mayStartAboveLimit && m_context->ImplicitChecks && !isWasm() && (probeOffset < SHADOW_STACK_PROBE_MAX_OFFSET))
    {
        FunctionInfo& root = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX);
        root.ShadowOverflowBranch =
            llvm::cast<llvm::BranchInst>(_builder.GetInsertBlock()->getSinglePredecessor()->getTerminator());
        root.ShadowProbeOffset = probeOffset;
    }
}

//------------------------------------------------------------------------
// isShadowFrameProbedByGuardPage: Does the guard page at the end of the
// shadow stack catch an overflow of this method's frame?
//
// Notes:
//    The shadow stack of a native thread ends in a no-access page, and the
//    runtime reports a fault in it as a stack overflow. A frame that starts
//    at or below the end of the stack and is no larger than that page can
//    only write to the stack or fault in the page. The prolog stores the
//    precise virtual unwind info in the last slot of the frame before the
//    method calls anything, so a callee is only reached when the whole
//    frame fits, and its own frame starts at or below the end as well.
//
//    Such a frame may end above the limit, in the guard zone of the stack,
//    so the frames that still check compare the start with the limit too.
//
bool Llvm::isShadowFrameProbedByGuardPage()
{
    // The smallest page size of the targets with a guard page.
    static const unsigned GUARD_PAGE_SIZE = 4096;

    if (!m_context->ShadowStackGuardPage || !_compiler->lvaGetDesc(m_shadowStackLclNum)->lvIsParam)
    {
        return false;
    }

    unsigned frameSize = getShadowFrameSize(ROOT_FUNC_IDX);
    unsigned frameLclNum = m_preciseVirtualUnwindFrameLclNum;
    if ((frameSize + m_shadowFrameAlignment - TARGET_POINTER_SIZE > GUARD_PAGE_SIZE) || (frameLclNum == BAD_VAR_NUM))
    {
        return false;
    }

    // The unwind info is the last field of the precise virtual unwind frame.
    LclVarDsc* frameVarDsc = _compiler->lvaGetDesc(frameLclNum);
    return (frameVarDsc->GetRegNum() == REG_STK) &&
           (frameVarDsc->GetStackOffset() + _compiler->lvaLclStackHomeSize(frameLclNum) == frameSize);
}

//------------------------------------------------------------------------
// elideShadowStackOverflowCheck: Drop the shadow stack overflow check of
// the prolog if the guard page catches the overflow instead.
//
void Llvm::elideShadowStackOverflowCheck()
{
    FunctionInfo& root = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX);
    llvm::BranchInst* check = root.ShadowLimitCheck;
    if ((check == nullptr) || !isShadowFrameProbedByGuardPage())
    {
        return;
    }

    // Remove the check now, so that later passes do not see the load of the limit or the call of the failure.
    Value* isOverflowValue = check->getCondition();
    llvm::BasicBlock* overflowLlvmBlock = check->getSuccessor(0);
    llvm::BranchInst::Create(check->getSuccessor(1), check->getIterator());
    check->eraseFromParent();
    llvm::RecursivelyDeleteTriviallyDeadInstructions(isOverflowValue);
    if (llvm::pred_empty(overflowLlvmBlock))
    {
        llvm::DeleteDeadBlock(overflowLlvmBlock);
    }
    root.ShadowLimitCheck = nullptr;
    root.ShadowLimitLoad = nullptr;
    // The frame needs no probe store either.
    root.ShadowOverflowBranch = nullptr;
}

//------------------------------------------------------------------------
// convertShadowStackCheckToProbe: Replace the comparison with the limit in the
// prolog of a method with a small frame by a store at the end of the frame.
//
// Notes:
//    The runtime leaves a no-access region beyond the end of the shadow stack
//    that is larger than any frame this applies to, so a frame that does not
//    fit stores into it and faults, which the runtime reports as a stack
//    overflow. A frame that fits has no frame before it that did not. This
//    saves the loads of the thread local limit and the comparison in every
//    call. The store is volatile so that it stays, but it may be scheduled
//    after other stores to the frame, which fault as well.
//
void Llvm::convertShadowStackCheckToProbe()
{
    FunctionInfo& root = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX);
    llvm::BranchInst* branch = root.ShadowOverflowBranch;
    if (branch == nullptr)
    {
        return;
    }

    // The check is gone, so there is nothing left to sink.
    root.ShadowLimitCheck = nullptr;
    llvm::BasicBlock* continueBlock = branch->getSuccessor(1);
    branch->setCondition(llvm::ConstantInt::getFalse(m_context->Context));
    _builder.SetInsertPoint(continueBlock, continueBlock->getFirstInsertionPt());
    _builder.SetCurrentDebugLocation(nullptr);
    Value* shadowStack = getRootLlvmFunction()->getArg(SHADOW_STACK_ARG_INDEX);
    Value* probeAddress = _builder.CreateConstInBoundsGEP1_32(Type::getInt8Ty(m_context->Context), shadowStack,
                                                              root.ShadowProbeOffset);
    llvm::StoreInst* probe = _builder.CreateStore(_builder.getInt8(0), probeAddress, /* isVolatile */ true);
    probe->setAlignment(llvm::Align(1));
}

//------------------------------------------------------------------------
// emitNativeStackOverflowCheck: Fail fast if a "localloc" of the given
// size does not fit on the native (LLVM) stack.
//
// Arguments:
//    sizeValue - The size of the allocation
//
// Notes:
//    The native stack grows down, to "RhpNativeStackLimit", set by the
//    runtime for each thread. The runtime keeps a reserve below the limit
//    for the native code (the GC, the fail fast itself) that may run on
//    top of the allocation, and for the alignment padding of the alloca.
//
void Llvm::emitNativeStackOverflowCheck(Value* sizeValue)
{
    if (JitConfig.JitStackOverflowChecks() == 0)
    {
        return;
    }

    Type* ptrLlvmType = getPtrLlvmType();
    Type* intPtrLlvmType = getIntPtrLlvmType();
    // Defined by the runtime in "Runtime\Llvm\StackOverflow.cpp".
    Value* limitAddrValue = getOrCreateDataSymbol("RhpNativeStackLimit", /* isThreadLocal */ true);
    llvm::LoadInst* limitLoad = _builder.CreateLoad(ptrLlvmType, limitAddrValue);
    setRegion(limitLoad, LlvmMemoryRegion::RuntimeData);
    Value* limitValue = _builder.CreatePtrToInt(limitLoad, intPtrLlvmType);
    Value* stackPointerValue = _builder.CreatePtrToInt(_builder.CreateStackSave(), intPtrLlvmType);
    Value* sizeIntPtrValue = _builder.CreateZExtOrTrunc(sizeValue, intPtrLlvmType);

    // "sp < limit" covers a native stack already overflowed by something else; "sp - limit" would wrap then.
    Value* isBelowLimitValue = _builder.CreateICmpULT(stackPointerValue, limitValue);
    Value* availableValue = _builder.CreateSub(stackPointerValue, limitValue);
    Value* isTooLargeValue = _builder.CreateICmpUGT(sizeIntPtrValue, availableValue);
    emitStackOverflowFailFast(_builder.CreateOr(isBelowLimitValue, isTooLargeValue));
}

//------------------------------------------------------------------------
// emitNativeFrameOverflowCheck: Fail fast in the prolog of a method whose
// native (LLVM) frame has been allocated below the native stack limit.
//
// Notes:
//    NAOT-LLVM: methods can recurse through frames that only use the native
//    stack, which no shadow stack check catches. On WASI, the native stack
//    sits right after the static data, so such a recursion would overwrite
//    it. The native frame size is only known after LLVM's optimizations, so
//    this estimates it from the allocas that are likely to stay in memory.
//    Methods without calls cannot recurse and are left out. On WASM, these
//    are all the methods that move the native stack pointer, so a check at
//    every one of their entries catches any recursion through native frames,
//    provided a single frame fits in the reserve below the limit, which the
//    frames of the methods that do not move the pointer do not use.
//
//    To keep the code small, the check is a call to a runtime helper that
//    compares the native stack pointer, which the prolog has already moved
//    to the end of the frame and stored, with "RhpNativeStackLimit". Native
//    targets have guard pages instead.
//
void Llvm::emitNativeFrameOverflowCheck()
{
    int threshold = JitConfig.JitNativeFrameCheckThreshold();
    if (!isWasm() || (threshold < 0) || (JitConfig.JitStackOverflowChecks() == 0))
    {
        return;
    }

    Function* llvmFunc = getRootLlvmFunction();
    const llvm::DataLayout& dataLayout = m_context->Module.getDataLayout();
    uint64_t frameSize = 0;
    bool hasCalls = false;
    for (llvm::BasicBlock& llvmBlock : *llvmFunc)
    {
        for (Instruction& inst : llvmBlock)
        {
            if (llvm::AllocaInst* allocaInst = llvm::dyn_cast<llvm::AllocaInst>(&inst))
            {
                // Dynamic allocas ("localloc") are checked where they are allocated.
                std::optional<llvm::TypeSize> allocaSize = allocaInst->getAllocationSize(dataLayout);
                if (allocaInst->isStaticAlloca() && allocaSize.has_value() && mayStayInMemory(allocaInst))
                {
                    frameSize += allocaSize->getFixedValue();
                }
            }
            else if (llvm::CallBase* call = llvm::dyn_cast<llvm::CallBase>(&inst))
            {
                Function* callee = call->getCalledFunction();
                if ((callee == nullptr) || (!callee->isIntrinsic() && !callee->doesNotReturn()))
                {
                    hasCalls = true;
                }
            }
        }
    }

    if (!hasCalls || (frameSize == 0) || (frameSize <= static_cast<unsigned>(threshold)))
    {
        return;
    }

    JITDUMP("Native frame of about %u bytes: checking the native stack in the prolog\n", (unsigned)frameSize);

    // Defined by the runtime in "Runtime\Llvm\StackOverflow.cpp".
    Function* checkLlvmFunc = getOrCreateKnownLlvmFunction("RhpCheckNativeStack", [this]() {
        return FunctionType::get(Type::getVoidTy(m_context->Context), /* isVarArg */ false);
    });
    if (!checkLlvmFunc->doesNotThrow())
    {
        checkLlvmFunc->setDoesNotThrow();
    }

    // Static allocas stay static anywhere in the entry block, so the check can precede them and every store to
    // the frame.
    llvm::BasicBlock* entryLlvmBlock = &llvmFunc->getEntryBlock();
    llvm::IRBuilder<> builder(entryLlvmBlock, entryLlvmBlock->getFirstInsertionPt());
    builder.CreateCall(checkLlvmFunc);
}

//------------------------------------------------------------------------
// mayStayInMemory: Whether LLVM is likely to keep the given alloca in
// memory instead of promoting it to registers.
//
// Arguments:
//    allocaInst - The alloca
//
// Return Value:
//    Whether the alloca's address escapes, or is used other than with
//    constant offsets by loads, stores and memory intrinsics.
//
bool Llvm::mayStayInMemory(llvm::AllocaInst* allocaInst)
{
    llvm::SmallVector<Value*, 8> worklist{allocaInst};
    while (!worklist.empty())
    {
        Value* address = worklist.pop_back_val();
        for (llvm::User* user : address->users())
        {
            if (llvm::isa<llvm::LoadInst>(user))
            {
                continue;
            }
            if (llvm::StoreInst* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (store->getValueOperand() == address)
                {
                    return true;
                }
                continue;
            }
            if (llvm::GetElementPtrInst* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user))
            {
                if (!gep->hasAllConstantIndices())
                {
                    return true;
                }
                worklist.push_back(gep);
                continue;
            }
            if (llvm::IntrinsicInst* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user))
            {
                if (intrinsic->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic))
                {
                    continue;
                }
                if (llvm::MemIntrinsic* memIntrinsic = llvm::dyn_cast<llvm::MemIntrinsic>(intrinsic))
                {
                    if (llvm::isa<llvm::ConstantInt>(memIntrinsic->getLength()))
                    {
                        continue;
                    }
                }
            }
            return true;
        }
    }
    return false;
}

//------------------------------------------------------------------------
// emitStackOverflowFailFast: Fail fast with a stack overflow if the given
// condition is true, and continue in a new block otherwise.
//
// Arguments:
//    isOverflowValue - The condition
//
void Llvm::emitStackOverflowFailFast(Value* isOverflowValue)
{
    // Defined by the runtime in "Runtime\Llvm\StackOverflow.cpp".
    Function* failFastLlvmFunc = getOrCreateKnownLlvmFunction("RhpFailFastForStackOverflow", [this]() {
        return FunctionType::get(Type::getVoidTy(m_context->Context), /* isVarArg */ false);
    });
    if (!failFastLlvmFunc->doesNotReturn())
    {
        failFastLlvmFunc->setDoesNotReturn();
        failFastLlvmFunc->setDoesNotThrow();
        failFastLlvmFunc->addFnAttr(llvm::Attribute::Cold);
    }

    llvm::BasicBlock* overflowLlvmBlock = createInlineLlvmBlock();
    llvm::BasicBlock* continueLlvmBlock = createInlineLlvmBlock();
    llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createUnlikelyBranchWeights();
    _builder.CreateCondBr(isOverflowValue, overflowLlvmBlock, continueLlvmBlock, branchWeights);

    _builder.SetInsertPoint(overflowLlvmBlock);
    _builder.CreateCall(failFastLlvmFunc);
    _builder.CreateUnreachable();

    _builder.SetInsertPoint(continueLlvmBlock);
}

void Llvm::buildCmp(GenTreeOp* node)
{
    using Predicate = llvm::CmpInst::Predicate;

    bool isIntOrPtr = varTypeIsIntegralOrI(node->gtGetOp1());
    bool isUnsigned = node->IsUnsigned();
    bool isUnordered = (node->gtFlags & GTF_RELOP_NAN_UN) != 0;
    Predicate predicate;
    switch (node->OperGet())
    {
        case GT_EQ:
            predicate = isIntOrPtr ? Predicate::ICMP_EQ : (isUnordered ? Predicate::FCMP_UEQ : Predicate::FCMP_OEQ);
            break;
        case GT_NE:
            predicate = isIntOrPtr ? Predicate::ICMP_NE : (isUnordered ? Predicate::FCMP_UNE : Predicate::FCMP_ONE);
            break;
        case GT_LE:
            predicate = isIntOrPtr ? (isUnsigned ? Predicate::ICMP_ULE : Predicate::ICMP_SLE)
                                   : (isUnordered ? Predicate::FCMP_ULE : Predicate::FCMP_OLE);
            break;
        case GT_LT:
            predicate = isIntOrPtr ? (isUnsigned ? Predicate::ICMP_ULT : Predicate::ICMP_SLT)
                                   : (isUnordered ? Predicate::FCMP_ULT : Predicate::FCMP_OLT);
            break;
        case GT_GE:
            predicate = isIntOrPtr ? (isUnsigned ? Predicate::ICMP_UGE : Predicate::ICMP_SGE)
                                   : (isUnordered ? Predicate::FCMP_UGE : Predicate::FCMP_OGE);
            break;
        case GT_GT:
            predicate = isIntOrPtr ? (isUnsigned ? Predicate::ICMP_UGT : Predicate::ICMP_SGT)
                                   : (isUnordered ? Predicate::FCMP_UGT : Predicate::FCMP_OGT);
            break;
        default:
            unreached();
    }

    // Comparing refs and ints is valid LIR, but not LLVM so handle that case by converting the int to a ref.
    GenTree* op1 = node->gtGetOp1();
    GenTree* op2 = node->gtGetOp2();
    Type* op1RawType = getGenTreeValue(op1)->getType();
    Type* op2RawType = getGenTreeValue(op2)->getType();
    Type* cmpLlvmType =
        (op1RawType->isPointerTy() && (op1RawType == op2RawType)) ? op1RawType
                                                                  : getLlvmTypeForVarType(genActualType(op1));

    Value* op1Value = consumeValue(op1, cmpLlvmType);
    Value* op2Value = consumeValue(op2, cmpLlvmType);
    Value* cmpValue = _builder.CreateCmp(predicate, op1Value, op2Value);

    mapGenTreeToValue(node, cmpValue);
}

void Llvm::buildCnsDouble(GenTreeDblCon* node)
{
    mapGenTreeToValue(node, llvm::ConstantFP::get(getLlvmTypeForVarType(node->TypeGet()), node->DconValue()));
}

void Llvm::buildIntegralConst(GenTreeIntConCommon* node)
{
    var_types constType = node->TypeGet();
    Type* constLlvmType = getLlvmTypeForVarType(constType);

    Value* constValue;
    if (node->IsIconHandle())
    {
        // A reference may point into its symbol, like a relocation with an addend. Fat function pointers are tagged
        // this way, which makes calls through them take the fat pointer path.
        CORINFO_GENERIC_HANDLE symbolHandle = CORINFO_GENERIC_HANDLE(node->AsIntCon()->IconValue());
        bool isThreadLocal = node->GetIconHandleFlag() == GTF_ICON_TLS_HDL;
        llvm::GlobalValue* symbol = getOrCreateSymbol(symbolHandle, isThreadLocal);
        if (isThreadLocal && symbol->isThreadLocal())
        {
            // The address of a thread-local variable, such as the root of the inlined thread statics.
            assert(GetSymbolOffset(symbolHandle) == 0);
            mapGenTreeToValue(node, _builder.CreateThreadLocalAddress(symbol));
            return;
        }
        llvm::Constant* symbolValue = symbol;
        int symbolOffset = GetSymbolOffset(symbolHandle);
        // Resolve literals before LLVM folds their addresses into lookup tables.
        // A separate token lets the packer retain any statically referenced copy.
        if ((JitConfig.LlvmLazyLiterals() != 0) && symbolValue->getName().starts_with("__Str_"))
        {
            auto* token = getOrCreateDataSymbol(("__Rom_" + symbolValue->getName().drop_front(6)).str());
            auto* ptr = token->getType();
            auto resolve = m_context->Module.getOrInsertFunction("overlay_literal", ptr, ptr);
            Value* value = _builder.CreateCall(resolve, {token});
            mapGenTreeToValue(node, gepOrAddr(value, static_cast<target_size_t>(symbolOffset)));
            return;
        }
        if (symbolOffset != 0)
        {
            symbolValue = llvm::ConstantExpr::getGetElementPtr(Type::getInt8Ty(m_context->Context), symbolValue,
                                                               getIntPtrConst(static_cast<target_size_t>(symbolOffset)));
        }
        if (JitConfig.JitCompactObjectHeaders() != 0 && node->GetIconHandleFlag() == GTF_ICON_CLASS_HDL)
        {
            int bytes = GetCompactAllocationSize(symbolHandle);
            if (bytes > 0)
                m_context->CompactAllocationSizes[symbolValue] = static_cast<unsigned>(bytes);
        }
        constValue = symbolValue;
    }
    else
    {
        // The value of a small constant may be sign- or zero-extended; only its low bits matter.
        llvm::APInt llvmConst(genTypeSize(constType) * BITS_PER_BYTE, node->IntegralValue(), /* isSigned */ false,
                              /* implicitTrunc */ true);
        constValue = llvm::Constant::getIntegerValue(constLlvmType, llvmConst);
    }

    mapGenTreeToValue(node, constValue);
}

void Llvm::buildPhysReg(GenTreePhysReg* physReg)
{
    Value* regValue;
    Function* llvmFunc = getCurrentLlvmFunction();
    switch (physReg->gtSrcReg)
    {
        case REG_SHADOW_STACK_ARG:
            // The root function is expected to reference the shadow stack via "m_shadowStackLclNum".
            assert(getCurrentLlvmFunctionIndex() != ROOT_FUNC_IDX);
            regValue = llvmFunc->getArg(SHADOW_STACK_ARG_INDEX);
            break;

        case REG_ORIGINAL_SHADOW_STACK_ARG:
            // Only filters have the original shadow stack parameter.
            assert(isCurrentContextInFilter());
            regValue = llvmFunc->getArg(ORIGINAL_SHADOW_STACK_ARG_INDEX);
            break;

        default:
            unreached();
    }
    mapGenTreeToValue(physReg, regValue);
}

//------------------------------------------------------------------------
// IsMustTailCandidate: Can this explicit tail call become an LLVM musttail call?
//
// Arguments:
//    call - The explicit tail call being morphed
//
// Return Value:
//    Whether to keep the call and return intact until codegen can check the
//    final function types and shadow frame layout required by musttail (see
//    "canEmitMustTail"). Marks the call with GTF_CALL_M_LLVM_TAILCALL. WASM
//    keeps the existing path: musttail requires the tail call proposal.
//
bool Llvm::IsMustTailCandidate(GenTreeCall* call)
{
    if (isWasm() || ((call->gtCallType != CT_USER_FUNC) && (call->gtCallType != CT_INDIRECT)) ||
        call->IsUnmanaged() || call->IsAsync() || call->IsVirtual() || call->IsStressTailCall() ||
        _compiler->compLocallocUsed || _compiler->info.compHasNextCallRetAddr ||
        _compiler->opts.IsReversePInvoke() || _compiler->compIsAsync() || (_compiler->compHndBBtabCount != 0))
    {
        return false;
    }

    call->gtCallMoreFlags &= ~GTF_CALL_M_EXPLICIT_TAILCALL;
    call->gtCallMoreFlags |= GTF_CALL_M_LLVM_TAILCALL;
    return true;
}

bool Llvm::canEmitMustTail(GenTreeCall* call, FunctionType* calleeType)
{
    assert((call->gtCallMoreFlags & GTF_CALL_M_LLVM_TAILCALL) != 0);

    // Require identical prototypes. Check the return once the LLVM phis are available.
    // In particular, do not forward a hidden return buffer or a by-value struct copy.
    if ((calleeType != getCurrentLlvmFunction()->getFunctionType()) || call->gtArgs.HasRetBuffer() ||
        call->IsUnmanaged() || call->IsAsync() || !CurrentBlock()->KindIs(BBJ_RETURN, BBJ_ALWAYS))
    {
        return false;
    }

    for (CallArg& arg : call->gtArgs.Args())
    {
        if (arg.AbiInfo.IsPassedByReference() || arg.GetNode()->TypeIs(TYP_STRUCT))
        {
            return false;
        }
    }

    // Neither the shadow frame nor the LLVM frame will survive the call. A precise
    // unwind frame only describes this method and should disappear on an explicit tail call.
    for (unsigned lclNum = 0; lclNum < _compiler->lvaCount; lclNum++)
    {
        LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);
        if ((lclNum != m_preciseVirtualUnwindFrameLclNum) &&
            (varDsc->IsAddressExposed() || varDsc->lvHasLocalAddr || varDsc->lvPinned))
        {
            return false;
        }
    }
    return true;
}

// A managed calli can split into thin and fat pointer calls sharing a return
// through a phi. Only the matching arm can reuse the caller's shadow frame.
void Llvm::finalizeTailCalls()
{
    for (auto [call, normal] : m_tailCalls)
    {
        auto* block = call->getParent();
        auto* next = (block == normal) ? call->getNextNode() : &normal->front();
        auto* jump = llvm::dyn_cast<llvm::BranchInst>(next);
        if ((jump != nullptr) && jump->isUnconditional())
        {
            next = &*jump->getSuccessor(0)->getFirstNonPHIIt();
        }
        auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(next);
        if (ret == nullptr)
        {
            continue;
        }
        Value* result = ret->getReturnValue();
        if (auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(result))
        {
            if ((jump == nullptr) || (phi->getParent() != ret->getParent()))
            {
                continue;
            }
            result = phi->getIncomingValueForBlock(normal);
        }
        if ((result != nullptr) && (result != call))
        {
            continue;
        }

        if (jump != nullptr)
        {
            jump->getSuccessor(0)->removePredecessor(normal, true);
        }
        if (block != normal)
        {
            // emitCallOrInvoke inserted an emulated EH check. A tail call
            // returns directly to our caller, which performs the same check.
            auto* check = llvm::cast<llvm::BranchInst>(block->getTerminator());
            assert(check->isConditional() && (check->getSuccessor(1) == normal));
            check->getSuccessor(0)->removePredecessor(block);
            while (&block->back() != call)
            {
                block->back().eraseFromParent();
            }
            normal->eraseFromParent();
        }
        else
        {
            block->getTerminator()->eraseFromParent();
        }
        call->setArgOperand(SHADOW_STACK_ARG_INDEX, call->getFunction()->getArg(SHADOW_STACK_ARG_INDEX));
        call->setTailCallKind(llvm::CallInst::TCK_MustTail);
        llvm::ReturnInst::Create(call->getContext(), result, block);
    }
}

void Llvm::buildCall(GenTreeCall* call)
{
    bool vectorCall = isVectorCall(call->GetUnmanagedCallConv());
    ArrayStack<Value*> argVec(_compiler->getAllocator(CMK_Codegen));
    for (CallArg& arg : call->gtArgs.Args())
    {
        Type* argLlvmType = getLlvmAbiType(getLlvmArgTypeForCallArg(&arg), arg.GetSignatureClassHandle(), vectorCall);
        Value* argValue;
        if (call->IsUnmanaged() && arg.GetNode()->TypeIs(TYP_STRUCT))
        {
            argValue = reinterpretStructValue(getGenTreeValue(arg.GetNode()), argLlvmType);
        }
        else
        {
            argValue = consumeValue(arg.GetNode(), argLlvmType);
            if (call->IsUnmanaged() && arg.AbiInfo.IsPassedByReference())
            {
                argValue = copyNativeStructArg(argValue, arg.GetSignatureClassHandle());
            }
        }

        argVec.Push(argValue);
    }

    if (call->IsSpecialIntrinsic(_compiler, NI_System_Math_FusedMultiplyAdd))
    {
        // The first argument is the managed shadow stack, which llvm.fma does not take.
        ArrayRef<Value*> operands = AsRef(argVec).drop_front();
        assert(operands.size() == 3);
        mapGenTreeToValue(call, _builder.CreateIntrinsic(llvm::Intrinsic::fma, operands[0]->getType(), operands));
        return;
    }

    llvm::FunctionCallee llvmFuncCallee = consumeCallTarget(call);
#ifdef FEATURE_HW_INTRINSICS
    // Intrinsic markers use the managed ABI, including the shadow stack in argument zero.
    if (!call->IsUnmanaged() && (argVec.Height() != 0) && llvm::isa<Function>(llvmFuncCallee.getCallee()))
    {
        StringRef name = llvmFuncCallee.getCallee()->getName();
        if (!isWasm() && name.starts_with("__naot_llvm_"))
        {
            if (Value* result = tryBuildPlatformIntrinsic(name, AsRef(argVec).drop_front()))
            {
                getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).HasLoweredIntrinsic = true;
                // Intrinsics with dynamic immediates can expand into multiple adjacent blocks.
                LlvmBlockRange* blocks = getCurrentLlvmBlocks();
                while (blocks->LastBlock != _builder.GetInsertBlock())
                {
                    blocks->LastBlock = blocks->LastBlock->getNextNode();
                    INDEBUG(blocks->Count++);
                }
                mapGenTreeToValue(call, result);
                return;
            }
        }
    }
#endif
    if (call->IsUnmanaged())
    {
        // The variadic part of a native signature only exists at the call site. Apply
        // default C promotions after marshalling and account for all SysV registers.
        FunctionType* signature = llvmFuncCallee.getFunctionType();
        SysVArgumentRegisters registers(m_context->Module.getTargetTriple(), signature->isVarArg());
        unsigned i = 0;
        for (CallArg& callArg : call->gtArgs.Args())
        {
            Value*& arg = argVec.BottomRef(i);
            bool optional = i >= signature->getNumParams();
            if (optional && (callArg.GetSignatureType() != TYP_STRUCT))
            {
                assert(signature->isVarArg());
                if (arg->getType()->isFloatTy())
                {
                    arg = _builder.CreateFPExt(arg, _builder.getDoubleTy());
                }
                else if (arg->getType()->isIntegerTy(8) || arg->getType()->isIntegerTy(16))
                {
                    CorInfoType type = callArg.GetSignatureCorInfoType();
                    bool isSigned = (type == CORINFO_TYPE_BYTE) || (type == CORINFO_TYPE_SHORT);
                    arg = _builder.CreateIntCast(arg, _builder.getInt32Ty(), isSigned);
                }
            }
            Type* type = signature->isVarArg() ? registers.Classify(arg->getType(), callArg.AbiInfo.IsPassedByReference())
                                               : signature->getParamType(i);
            if (arg->getType()->isStructTy() && type->isPointerTy())
            {
                InsertPoint prolog = getOrCreateEarlyPrologForFunction(getCurrentLlvmFunctionIndex());
                AllocaInst* slot = allocateNativeTemp(prolog, arg->getType());
                slot->setAlignment(llvm::Align(vectorCall ? 16 : TARGET_POINTER_SIZE));
                _builder.CreateStore(arg, slot);
                arg = slot;
            }
            i++;
        }
    }
    CallSiteFacts callSiteFacts = getCallSiteFactsForCall(call);
    Value* ffr = nullptr;
    auto* callee = llvm::dyn_cast<Function>(llvmFuncCallee.getCallee());
    if (callee != nullptr && isSveFfrEntry(callee))
    {
        ffr = sveFfrLocal(_builder);
        _builder.CreateStore(_builder.CreateLoad(_builder.getInt128Ty(), ffr), sveFfrTransfer(_builder));
    }
    llvm::CallBase* callValue = emitCallOrInvoke(llvmFuncCallee, AsRef(argVec), callSiteFacts);
    if (m_context->NativeGcMaps && (CompactOptions() & 0x200) && callHasShadowStackArg(call))
        callValue->addFnAttr(llvm::Attribute::get(m_context->Context, "dotnet.managed-edge"));
    if (m_context->NativeGcMaps && !call->IsUnmanaged())
    {
        // Indirect and cross-module calls need the same byref distinction
        // even when the callee definition is not visible here.
        auto byref = llvm::Attribute::get(m_context->Context, "dotnet.byref");
        if (call->gtCorInfoType == CORINFO_TYPE_BYREF)
            callValue->addRetAttr(byref);
        unsigned index = 0;
        for (CallArg& arg : call->gtArgs.Args())
        {
            if (getLlvmArgTypeForCallArg(&arg) == CORINFO_TYPE_BYREF)
                callValue->addParamAttr(index, byref);
            index++;
        }
    }
    if (call->IsHelperCall())
    {
        annotateHelperCallSite(call->GetHelperNum(), callValue);
    }
    if (ffr != nullptr)
        _builder.CreateStore(_builder.CreateLoad(_builder.getInt128Ty(), sveFfrTransfer(_builder)), ffr);
    bool isTailCall = false;
    if (((call->gtCallMoreFlags & GTF_CALL_M_LLVM_TAILCALL) != 0) &&
        ffr == nullptr && canEmitMustTail(call, llvmFuncCallee.getFunctionType()) && llvm::isa<llvm::CallInst>(callValue))
    {
        m_tailCalls.push_back({llvm::cast<llvm::CallInst>(callValue), _builder.GetInsertBlock()});
        isTailCall = true;
    }
    if (call->IsUnmanaged())
    {
        annotateNativeSignature(callValue, call);
    }

    // A stress collection after an explicit tail call would take it out of the tail position, and recursion through
    // such calls would then overflow the stack. The safe points of the callee are stressed instead.
    if (JitConfig.JitGcStress() && !isTailCall)
    {
        // For async calls, this must come before the continuation is taken out of its slot below: the stress
        // helper protects the slot, while it can only keep alive one GC value passed to it (the return value).
        callValue = emitGcStressCall(call, callValue);
    }

    if (call->IsAsync())
    {
        // Async callees return the continuation (when they suspend) out-of-band, in a thread-local slot that is
        // not a GC root and is expected to be null on entry to any async call. So we take the value out of it
        // right here, before any (real) safe point, and hand it to the ASYNC_CONTINUATION node that follows.
        // TODO-LLVM-CQ: only clear the slot when it is not null. Suspensions are (assumed to be) rare.
        Value* continuationAddrValue = getOrCreateAsyncContinuationAddressValue();
        m_lastAsyncCallContinuationValue = _builder.CreateLoad(getLlvmTypeForVarType(TYP_REF), continuationAddrValue);
        _builder.CreateStore(llvm::Constant::getNullValue(getLlvmTypeForVarType(TYP_REF)), continuationAddrValue);
    }

    Value* result = callValue;
    if (call->IsUnmanaged() && call->TypeIs(TYP_STRUCT) && !callValue->getType()->isVoidTy())
    {
        result = reinterpretStructValue(callValue, getLlvmTypeForStruct(call->gtRetClsHnd));
    }
    mapGenTreeToValue(call, result);
}

void Llvm::buildInd(GenTreeIndir* indNode)
{
    if (m_context->ImplicitChecks && tryEmitFaultingLoad(indNode))
        return;

    Type* loadLlvmType = getLlvmTypeForVarType(indNode->TypeGet());
    Value* addrValue = consumeAddressAndEmitNullCheck(indNode);
    Value* loadValue = emitIndirAccess(indNode, loadLlvmType, addrValue);

    mapGenTreeToValue(indNode, loadValue);
}

void Llvm::buildBlk(GenTreeBlk* blkNode)
{
    Type* blkLlvmType = getLlvmTypeForStruct(blkNode->GetLayout());
    Value* addrValue = consumeAddressAndEmitNullCheck(blkNode);
    llvm::LoadInst* blkValue = _builder.CreateAlignedLoad(blkLlvmType, addrValue, getAddressAlignment(blkNode->Addr()));
    if (blkNode->IsVolatile())
    {
        blkValue->setVolatile(true);
        emitVolatileBlockFence(/* isLoad */ true);
    }

    mapGenTreeToValue(blkNode, blkValue);
}

void Llvm::buildStoreInd(GenTreeStoreInd* storeIndOp)
{
    GCInfo::WriteBarrierForm wbf = getGCInfo()->gcIsWriteBarrierCandidate(storeIndOp);

    Type* storeLlvmType = getLlvmTypeForVarType(storeIndOp->TypeGet());
    Value* addrValue = consumeAddressAndEmitNullCheck(storeIndOp);
    Value* dataValue = consumeValue(storeIndOp->Data(), storeLlvmType);

    // A write barrier helper performs the store on our behalf. Order preceding writes before the call.
    if ((wbf != GCInfo::WBF_NoBarrier) && storeIndOp->IsVolatile() && orderedVolatileAccesses())
    {
        _builder.CreateFence(llvm::AtomicOrdering::Release);
    }

    switch (wbf)
    {
        case GCInfo::WBF_BarrierUnchecked:
            emitHelperCall(CORINFO_HELP_ASSIGN_REF, {addrValue, dataValue});
            break;

        case GCInfo::WBF_BarrierChecked:
        case GCInfo::WBF_BarrierUnknown:
            emitHelperCall(CORINFO_HELP_CHECKED_ASSIGN_REF, {addrValue, dataValue});
            break;

        case GCInfo::WBF_NoBarrier:
            emitIndirAccess(storeIndOp, storeLlvmType, addrValue, dataValue);
            break;

        default:
            unreached();
    }
}

//------------------------------------------------------------------------
// emitIndirAccess: Emit the load or store of a scalar indirection, applying
// its "unaligned" and "volatile" flags.
//
// Arguments:
//    indir     - The "GT_IND" or "GT_STOREIND" node
//    llvmType  - The type of the loaded or stored value
//    addrValue - The address
//    dataValue - The value to store, "nullptr" for a load
//
// Return Value:
//    The loaded value for a load, "nullptr" for a store.
//
// Notes:
//    Volatile accesses are marked "volatile", which keeps LLVM from removing
//    or duplicating them, e. g. hoisting a volatile read out of a loop, and
//    from reordering them with other volatile accesses. Where other threads
//    can observe the order of memory accesses ("orderedVolatileAccesses"),
//    .NET volatile accesses also have acquire/release semantics, so aligned
//    scalar ones become atomic acquire loads and release stores.
//
//    WASM atomic accesses trap on misaligned addresses, so a misaligned
//    volatile access stays plain, ordered by a fence instead. Where the
//    alignment of the address is not known at compile time, e. g. a byref
//    into an array of "Pack=1" structs, the address is checked at run time.
//
Value* Llvm::emitIndirAccess(GenTreeIndir* indir, Type* llvmType, Value* addrValue, Value* dataValue)
{
    bool isLoad = dataValue == nullptr;
    bool isUnaligned = indir->IsUnaligned();
    bool isOrdered = indir->IsVolatile() && orderedVolatileAccesses() &&
                     (varTypeIsIntegralOrI(indir) || varTypeIsFloating(indir) || varTypeIsGC(indir)) &&
                     (genTypeSize(indir) <= TARGET_POINTER_SIZE * 2) && !isGcPollTrapLoad(indir);

    if (!isOrdered || (!isUnaligned && isIndirAddressAligned(indir)))
    {
        Instruction* access = emitIndirLoadOrStore(indir, llvmType, addrValue, dataValue, isUnaligned, isOrdered);
        return isLoad ? access : nullptr;
    }

    // The fence orders the plain access like an acquire load or a release store.
    auto emitFencedAccess = [&]() -> Value* {
        if (!isLoad)
        {
            _builder.CreateFence(llvm::AtomicOrdering::Release);
        }
        Instruction* access = emitIndirLoadOrStore(indir, llvmType, addrValue, dataValue, /* isUnaligned */ true,
                                                   /* isAtomic */ false);
        if (isLoad)
        {
            _builder.CreateFence(llvm::AtomicOrdering::Acquire);
        }
        return access;
    };

    if (isUnaligned)
    {
        Value* access = emitFencedAccess();
        return isLoad ? access : nullptr;
    }

    unsigned alignMask = genTypeSize(indir) - 1;
    Value* addrBitsValue = _builder.CreatePtrToInt(addrValue, getIntPtrLlvmType());
    Value* misalignmentValue = _builder.CreateAnd(addrBitsValue, alignMask);
    Value* isAlignedValue = _builder.CreateICmpEQ(misalignmentValue, llvm::ConstantInt::get(getIntPtrLlvmType(), 0));

    llvm::BasicBlock* atomicLlvmBlock = createInlineLlvmBlock();
    llvm::BasicBlock* fencedLlvmBlock = createInlineLlvmBlock();
    llvm::BasicBlock* joinLlvmBlock = createInlineLlvmBlock();
    llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createLikelyBranchWeights();
    _builder.CreateCondBr(isAlignedValue, atomicLlvmBlock, fencedLlvmBlock, branchWeights);

    _builder.SetInsertPoint(atomicLlvmBlock);
    Value* atomicValue = emitIndirLoadOrStore(indir, llvmType, addrValue, dataValue, /* isUnaligned */ false,
                                              /* isAtomic */ true);
    _builder.CreateBr(joinLlvmBlock);

    _builder.SetInsertPoint(fencedLlvmBlock);
    Value* fencedValue = emitFencedAccess();
    _builder.CreateBr(joinLlvmBlock);

    _builder.SetInsertPoint(joinLlvmBlock);
    if (!isLoad)
    {
        return nullptr;
    }

    llvm::PHINode* loadValue = _builder.CreatePHI(llvmType, 2);
    loadValue->addIncoming(atomicValue, atomicLlvmBlock);
    loadValue->addIncoming(fencedValue, fencedLlvmBlock);
    return loadValue;
}

//------------------------------------------------------------------------
// emitIndirLoadOrStore: Emit one load or store for an indirection.
//
// Arguments:
//    indir       - The "GT_IND" or "GT_STOREIND" node
//    llvmType    - The type of the loaded or stored value
//    addrValue   - The address
//    dataValue   - The value to store, "nullptr" for a load
//    isUnaligned - Whether to assume a misaligned address
//    isAtomic    - Whether to make it an atomic acquire load or release store
//
// Return Value:
//    The load or store instruction.
//
Instruction* Llvm::emitIndirLoadOrStore(
    GenTreeIndir* indir, Type* llvmType, Value* addrValue, Value* dataValue, bool isUnaligned, bool isAtomic)
{
    bool isVolatile = indir->IsVolatile();
    if (dataValue == nullptr)
    {
        llvm::LoadInst* load = _builder.CreateLoad(llvmType, addrValue);
        setSimdAccessAlignment(load);
        if (isUnaligned)
        {
            load->setAlignment(llvm::Align(1));
        }
        load->setVolatile(isVolatile);
        if (isAtomic)
        {
            load->setAtomic(llvm::AtomicOrdering::Acquire);
        }
        else if (!isVolatile)
        {
            annotateIndirLoad(indir, load);
        }
        setIndirRegion(indir, load);
        return load;
    }

    llvm::StoreInst* store = _builder.CreateStore(dataValue, addrValue);
    setSimdAccessAlignment(store);
    if (isUnaligned)
    {
        store->setAlignment(llvm::Align(1));
    }
    store->setVolatile(isVolatile);
    if (isAtomic)
    {
        store->setAtomic(llvm::AtomicOrdering::Release);
    }
    setIndirRegion(indir, store);
    return store;
}

//------------------------------------------------------------------------
// setIndirRegion: Tell LLVM which region of memory an indirection accesses.
//
// Arguments:
//    indir  - The "GT_IND" or "GT_STOREIND" node
//    access - The load or store emitted for it
//
// Notes:
//    Lowering tagged the indirections that managed code wrote in terms of pointers. The trap flag read by the
//    inline GC poll is runtime state instead. Constant addresses of other runtime globals are left untagged.
//
void Llvm::setIndirRegion(GenTreeIndir* indir, Instruction* access)
{
    LlvmMemoryRegion region;
    if (!m_indirRegions.Lookup(indir, &region))
    {
        return;
    }

    if (isGcPollTrapLoad(indir))
    {
        region = LlvmMemoryRegion::RuntimeData;
    }
    else if (indir->Addr()->IsIconHandle(GTF_ICON_GLOBAL_PTR))
    {
        return;
    }

    setRegion(access, region);
}

void Llvm::setRegion(Instruction* access, LlvmMemoryRegion region)
{
    access->setMetadata(llvm::LLVMContext::MD_tbaa, GetMemoryRegionTag(m_context->Context, region));
}

//------------------------------------------------------------------------
// isImmutableMemory: Does an indirection read memory that never changes?
//
// Arguments:
//    indir - The "GT_IND" node, marked "GTF_IND_INVARIANT"
//
// Return Value:
//    Whether the address is the method table slot of an object (offset zero
//    of a reference) or an invariant handle (read-only or frozen data). Array
//    and string lengths are recorded by lowering instead.
//
static bool isImmutableMemory(GenTreeIndir* indir)
{
    GenTree* addr = indir->Addr();
    if (addr->IsIconHandle())
    {
        return GenTree::HandleKindDataIsInvariant(addr->GetIconHandleFlag());
    }

    return addr->TypeIs(TYP_REF);
}

//------------------------------------------------------------------------
// annotateIndirLoad: Describe what the JIT knows about the loaded value.
//
// Arguments:
//    indir - The "GT_IND" node
//    load  - The (non-volatile) load emitted for it, or the faulting
//            instruction that stands in for it
//
// Notes:
//    "!invariant.load" lets LLVM keep a load across calls and stores, so it is
//    only valid for memory that never changes while it can be read. The JIT's
//    "GTF_IND_INVARIANT" is weaker: it also marks memory that a helper fills
//    in lazily (thread static roots, static bases, dictionary slots, dispatch
//    cells), where reusing an earlier, still empty load repeats the helper
//    call. The annotation is therefore added by the address: the method table
//    of an object, read-only data and lengths (see "isImmutableMemory").
//    "GTF_IND_NONNULL" becomes "!nonnull" (only valid for a pointer-typed
//    load). Array and string lengths are never negative: "!range".
//
void Llvm::annotateIndirLoad(GenTreeIndir* indir, Instruction* load)
{
    if (!indir->OperIs(GT_IND))
    {
        return;
    }

    llvm::LLVMContext& context = m_context->Context;
    bool isLoadInst = llvm::isa<llvm::LoadInst>(load);
    bool isArrayLength   = false;
    bool isArrayMetadata = m_arrayLengthLoads.Lookup(indir, &isArrayLength);
    if (isLoadInst && ((indir->IsInvariantLoad() && isImmutableMemory(indir)) || isArrayMetadata))
    {
        load->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(context, {}));
    }
    if (isLoadInst && ((indir->gtFlags & GTF_IND_NONNULL) != 0) && load->getType()->isPointerTy())
    {
        load->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(context, {}));
    }
    if (load->getType()->isIntegerTy(32) && isArrayLength)
    {
        llvm::APInt zero(32, 0);
        llvm::APInt limit = llvm::APInt::getSignedMinValue(32);
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(load))
        {
            // "callbr" cannot carry range metadata.
            call->addRetAttr(llvm::Attribute::get(context, llvm::Attribute::Range, llvm::ConstantRange(zero, limit)));
        }
        else
        {
            load->setMetadata(llvm::LLVMContext::MD_range, llvm::MDBuilder(context).createRange(zero, limit));
        }
    }
}

//------------------------------------------------------------------------
// isIndirAddressAligned: Is the address of an indirection known to be
//    aligned to the size of the access?
//
// Arguments:
//    indir - The indirection, not marked unaligned
//
// Return Value:
//    Whether the base of the address is known to be aligned. Lowering has
//    already marked an indirection at a misaligned constant offset from its
//    base as unaligned (see "lowerIndirAlignment").
//
// Notes:
//    Objects and locals are aligned to the pointer size, and so are the
//    constant addresses of statics. A byref can point anywhere, e. g. into a
//    "Pack=1" struct. Locals and objects that need a larger alignment are
//    not assumed to have it.
//
bool Llvm::isIndirAddressAligned(GenTreeIndir* indir)
{
    if (genTypeSize(indir) > TARGET_POINTER_SIZE)
    {
        return false;
    }

    GenTree* base = indir->Addr();
    if (base->OperIs(GT_LEA))
    {
        if (base->AsAddrMode()->HasIndex())
        {
            return false;
        }
        base = base->AsAddrMode()->Base();
    }

    target_ssize_t offset;
    _compiler->gtPeelOffsets(&base, &offset);

    return base->TypeIs(TYP_REF) || base->OperIs(GT_LCL_ADDR) || base->IsCnsIntOrI();
}

//------------------------------------------------------------------------
// isGcPollTrapLoad: Is this the load of the trap flag in an inline GC poll?
//
// Notes:
//    "fgCreateGCPoll" makes the load volatile so that LLVM cannot hoist it
//    out of a loop. Like the poll in the runtime's "RhpGcPoll" and those of
//    the native JITs, it needs no acquire semantics: a thread that misses the
//    flag stays in cooperative mode, which the suspending thread waits out,
//    and one that sees it synchronizes with the GC in "RhpGcPoll2". The
//    suspending thread's process-wide barriers order the thread's other
//    accesses.
//
bool Llvm::isGcPollTrapLoad(GenTreeIndir* indir)
{
    GenTree* addr = indir->Addr();
    void* indirection;
    return indir->OperIs(GT_IND) && addr->IsIconHandle(GTF_ICON_GLOBAL_PTR) &&
           (addr->AsIntCon()->IconValue() ==
            reinterpret_cast<ssize_t>(m_info->compCompHnd->getAddrOfCaptureThreadGlobal(&indirection)));
}

//------------------------------------------------------------------------
// emitVolatileBlockFence: Order a volatile block access.
//
// Arguments:
//    isLoad - Whether the access is a load (the fence follows it) or a
//             store (the fence precedes it)
//
// Notes:
//    A block access cannot be atomic. Where other threads can observe the
//    order of memory accesses, a fence gives a volatile block load acquire
//    and a volatile block store release semantics.
//
void Llvm::emitVolatileBlockFence(bool isLoad)
{
    if (orderedVolatileAccesses())
    {
        _builder.CreateFence(isLoad ? llvm::AtomicOrdering::Acquire : llvm::AtomicOrdering::Release);
    }
}

static unsigned getConstantAlignment(target_size_t value)
{
    return (value == 0) ? TARGET_POINTER_SIZE
                        : static_cast<unsigned>(min<target_size_t>(TARGET_POINTER_SIZE, value & (0 - value)));
}

// The largest power of two, up to the pointer size, known to divide the value of an address or offset.
static unsigned getKnownAlignment(GenTree* node)
{
    if (node->TypeIs(TYP_REF))
    {
        // All heap objects are aligned to at least the pointer size.
        return TARGET_POINTER_SIZE;
    }

    switch (node->OperGet())
    {
        case GT_CNS_INT:
            // Handles are symbol addresses the linker places.
            return node->IsIconHandle()
                       ? 1
                       : getConstantAlignment(static_cast<target_size_t>(node->AsIntCon()->IconValue()));

        case GT_ADD:
        case GT_SUB:
            return min(getKnownAlignment(node->gtGetOp1()), getKnownAlignment(node->gtGetOp2()));

        case GT_MUL:
            return min<unsigned>(TARGET_POINTER_SIZE,
                                 getKnownAlignment(node->gtGetOp1()) * getKnownAlignment(node->gtGetOp2()));

        case GT_LSH:
        {
            // A shift by the width or more is not a multiplication.
            GenTree* shiftNode = node->gtGetOp2();
            if (!shiftNode->IsCnsIntOrI() ||
                (static_cast<size_t>(shiftNode->AsIntCon()->IconValue()) >= genTypeSize(node) * BITS_PER_BYTE))
            {
                return 1;
            }
            unsigned shift = static_cast<unsigned>(shiftNode->AsIntCon()->IconValue());
            return (shift >= BITS_PER_BYTE)
                       ? TARGET_POINTER_SIZE
                       : min<unsigned>(TARGET_POINTER_SIZE, getKnownAlignment(node->gtGetOp1()) << shift);
        }

        case GT_CAST:
            // Integer casts keep the low bits, e. g. of a widened array index.
            return (varTypeIsIntegral(node) && varTypeIsIntegral(node->AsCast()->CastOp()))
                       ? getKnownAlignment(node->AsCast()->CastOp())
                       : 1;

        case GT_LEA:
            // Lowering forms address modes without an index.
            assert(!node->AsAddrMode()->HasIndex());
            return min(getKnownAlignment(node->AsAddrMode()->Base()),
                       getConstantAlignment(node->AsAddrMode()->Offset()));

        default:
            return 1;
    }
}

//------------------------------------------------------------------------
// getAddressAlignment: The alignment an address is known to have.
//
// Arguments:
//    addr - The address
//
// Return Value:
//    The alignment, up to the pointer size, that follows from the address
//    computation: an object reference plus offsets is aligned like the
//    offsets, e. g. a field of a "Pack=1" struct like its field offset and
//    an array element like the data offset and the scaled index. A byref
//    or native pointer can point anywhere, so it is aligned to one byte.
//
// Notes:
//    The alignment of the accessed type does not hold for a block: the
//    struct can be a field of a "Pack=1" struct.
//    TODO-LLVM-CQ: support static fields (using field sequences). Likewise with larger than pointer size fields.
//
llvm::Align Llvm::getAddressAlignment(GenTree* addr)
{
    if (_compiler->opts.OptimizationDisabled())
    {
        // Don't try to be smart in MinOpts.
        return llvm::Align(1);
    }

    return llvm::Align(getKnownAlignment(addr));
}

//------------------------------------------------------------------------
// orderedVolatileAccesses: Do volatile accesses need acquire/release
// ordering, and memory barriers a full fence?
//
// Return Value:
//    Whether other threads can observe the order of this thread's memory
//    accesses (native targets and threaded WASM).
//
bool Llvm::orderedVolatileAccesses() const
{
    return JitConfig.JitOrderedVolatile() != 0;
}

void Llvm::buildStoreBlk(GenTreeBlk* blockOp)
{
    ClassLayout* layout = blockOp->GetLayout();
    GenTree* addrNode = blockOp->Addr();
    GenTree* dataNode = blockOp->Data();
    // NAOT-LLVM: Only the destination address and null check may come between
    // a source load and its store. Capture the previous instruction before
    // the null check splits the block.
    llvm::BasicBlock* block = _builder.GetInsertBlock();
    llvm::Instruction* previous = block->empty() || _builder.GetInsertPoint() != block->end() ? nullptr : &block->back();
    Value* addrValue = consumeAddressAndEmitNullCheck(blockOp);

    bool isVolatile = blockOp->IsVolatile();
    llvm::Align alignment = getAddressAlignment(addrNode);

    // Check for the "initblk" operation ("dataNode" is either INIT_VAL or constant zero).
    if (blockOp->OperIsInitBlkOp())
    {
        if (isVolatile)
        {
            emitVolatileBlockFence(/* isLoad */ false);
        }
        consumeInitValAndEmitInitBlk(dataNode, addrValue, layout, alignment, isVolatile);
        return;
    }

    Value* dataValue = consumeValue(dataNode, getLlvmTypeForStruct(layout));
    // NAOT-LLVM: Strict alignment can turn a packed bitmap into thousands
    // of byte accesses. Preserve overlap semantics and leave GC barriers,
    // small scalarizable copies and volatile access ordering alone.
    unsigned memmoveMinSize = JitConfig.JitMemmoveCopyMinSize();
    if (GetConsoleCpu(m_context->Module.getTargetTriple()) != ConsoleCpu::None)
    {
        memmoveMinSize = (memmoveMinSize == 0) ? 64 : memmoveMinSize;
    }
    // The address computation may sit between the load and the store, but nothing that touches memory.
    while ((previous != nullptr) && (previous != dataValue) && !previous->mayReadOrWriteMemory() &&
           !previous->isTerminator())
    {
        previous = previous->getPrevNode();
    }
    if (!isVolatile && (memmoveMinSize != 0) && layout->GetSize() >= memmoveMinSize && !layout->HasGCPtr() &&
        dataValue == previous)
    {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(dataValue);
        if (load != nullptr && load->isSimple() && load->use_empty() &&
            m_context->Module.getDataLayout().getTypeStoreSize(load->getType()) == layout->GetSize())
        {
            _builder.CreateMemMove(addrValue, alignment, load->getPointerOperand(), load->getAlign(),
                                   layout->GetSize());
            return;
        }
    }

    if (isVolatile)
    {
        emitVolatileBlockFence(/* isLoad */ false);
    }
    if (layout->HasGCPtr() && ((blockOp->gtFlags & GTF_IND_TGT_NOT_HEAP) == 0) && !addrNode->OperIs(GT_LCL_ADDR))
    {
        storeObjAtAddress(addrValue, dataValue, layout, alignment, isVolatile);
    }
    else
    {
        _builder.CreateAlignedStore(dataValue, addrValue, alignment, isVolatile);
    }
}

void Llvm::buildUnaryOperation(GenTree* node)
{
    GenTree* op1 = node->gtGetOp1();
    Type* op1Type = getLlvmTypeForVarType(genActualType(op1));
    Value* op1Value = consumeValue(op1, op1Type);

    Value* nodeValue;
    switch (node->OperGet())
    {
        case GT_NEG:
            if (varTypeIsFloating(node))
            {
                nodeValue = _builder.CreateFNeg(op1Value);
            }
            else
            {
                nodeValue = _builder.CreateNeg(op1Value);
            }
            break;
        case GT_NOT:
            nodeValue = _builder.CreateNot(op1Value);
            break;
        case GT_BSWAP:
            nodeValue = _builder.CreateIntrinsic(llvm::Intrinsic::bswap, op1Type, op1Value);
            break;
        case GT_BSWAP16:
        {
            // The importer's enclosing cast handles signed vs. unsigned results.
            Type* shortType = _builder.getInt16Ty();
            Value* lowBits = _builder.CreateTrunc(op1Value, shortType);
            Value* swapped = _builder.CreateIntrinsic(llvm::Intrinsic::bswap, shortType, lowBits);
            nodeValue = _builder.CreateZExt(swapped, op1Type);
            break;
        }
        case GT_BITCAST:
            nodeValue = _builder.CreateBitCast(op1Value, getLlvmTypeForVarType(node->TypeGet()));
            break;
        default:
            unreached();
    }

    mapGenTreeToValue(node, nodeValue);
}

void Llvm::buildBinaryOperation(GenTree* node)
{
    Value* result;
    Type*  targetType = getLlvmTypeForVarType(node->TypeGet());
    Value* op1Value = consumeValue(node->gtGetOp1(), targetType);
    Value* op2Value = consumeValue(node->gtGetOp2(), targetType);

    switch (node->OperGet())
    {
        case GT_MUL:
            if (varTypeIsFloating(node))
            {
                result = _builder.CreateFMul(op1Value, op2Value);
            }
            else if (node->gtOverflow())
            {
                llvm::Intrinsic::ID intrinsicId =
                    node->IsUnsigned() ? llvm::Intrinsic::umul_with_overflow : llvm::Intrinsic::smul_with_overflow;
                result = emitCheckedArithmeticOperation(intrinsicId, op1Value, op2Value DEBUGARG(node));
            }
            else
            {
                result = _builder.CreateMul(op1Value, op2Value);
            }
            break;
        case GT_AND:
            result = _builder.CreateAnd(op1Value, op2Value);
            break;
        case GT_OR:
            result = _builder.CreateOr(op1Value, op2Value);
            break;
        case GT_XOR:
            result = _builder.CreateXor(op1Value, op2Value);
            break;
        default:
            unreached();
    }

    mapGenTreeToValue(node, result);
}

void Llvm::buildShift(GenTreeOp* node)
{
    Type*  llvmTargetType = getLlvmTypeForVarType(node->TypeGet());
    Value* numBitsToShift = consumeValue(node->gtOp2, getLlvmTypeForVarType(node->gtOp2->TypeGet()));

    // LLVM requires the operands be the same type as the shift itself.
    // Shift counts are assumed to never be negative, so we zero extend.
    if (numBitsToShift->getType()->getPrimitiveSizeInBits() < llvmTargetType->getPrimitiveSizeInBits())
    {
        numBitsToShift = _builder.CreateZExt(numBitsToShift, llvmTargetType);
    }

    Value* op1Value = consumeValue(node->gtOp1, llvmTargetType);
    Value* result;

    switch (node->OperGet())
    {
        case GT_LSH:
            result = _builder.CreateShl(op1Value, numBitsToShift);
            break;
        case GT_RSH:
            result = _builder.CreateAShr(op1Value, numBitsToShift);
            break;
        case GT_RSZ:
            result = _builder.CreateLShr(op1Value, numBitsToShift);
            break;
        default:
            unreached();
    }

    mapGenTreeToValue(node, result);
}

//------------------------------------------------------------------------
// KeepIntrinsicCall: Keep an intrinsic call (instead of inlining it) for codegen.
//
// Arguments:
//    call - The inline candidate
//
// Return Value:
//    Whether the call is Math.FusedMultiplyAdd on a native target, which
//    codegen lowers to llvm.fma. The call is marked as a special intrinsic.
//
bool Llvm::KeepIntrinsicCall(GenTreeCall* call)
{
    if (isWasm() || (call->gtCallType != CT_USER_FUNC) ||
        ((_compiler->info.compCompHnd->getMethodAttribs(call->gtCallMethHnd) & CORINFO_FLG_INTRINSIC) == 0) ||
        (_compiler->lookupNamedIntrinsic(call->gtCallMethHnd) != NI_System_Math_FusedMultiplyAdd))
    {
        return false;
    }

    call->gtCallMoreFlags |= GTF_CALL_M_SPECIAL_INTRINSIC;
    return true;
}

//------------------------------------------------------------------------
// IsUnsupportedPInvokeCallConv: Can a P/Invoke with this convention not be inlined?
//
// Arguments:
//    callConv - The unmanaged calling convention
//
// Return Value:
//    Whether the importer must leave the call to an IL stub. Native targets
//    lower fastcall (and its register arguments) directly; WASM does not.
//
bool Llvm::IsUnsupportedPInvokeCallConv(CorInfoCallConvExtension callConv) const
{
    if (callConv == CorInfoCallConvExtension::Managed)
    {
        return true;
    }

    bool isFastcall = (callConv == CorInfoCallConvExtension::Fastcall) ||
                      (callConv == CorInfoCallConvExtension::FastcallMemberFunction);
    return isFastcall && isWasm();
}

GenTree* Llvm::TryImportLog2(GenTree* operand, var_types type, var_types retType)
{
    // Keep signed overloads in managed code for their negative input exception.
    if (!varTypeIsUnsigned(type) || isWasm())
    {
        return nullptr;
    }

    // Setting bit zero gives Log2(0) == 0 without changing the highest set bit of any other input.
    type = genActualType(type);
    GenTree* nonzero = _compiler->gtNewOperNode(GT_OR, type, operand, _compiler->gtNewOneConNode(type));
    GenTree* count = new (_compiler, GT_INTRINSIC)
        GenTreeIntrinsic(type, nonzero, NI_PRIMITIVE_LeadingZeroCount, nullptr R2RARG(CORINFO_CONST_LOOKUP{IAT_VALUE}));
    GenTree* mask = varTypeIsLong(type) ? _compiler->gtNewLconNode(63) : _compiler->gtNewIconNode(31);
    GenTree* result = _compiler->gtNewOperNode(GT_XOR, type, count, mask);

    // As in the importer, Log2(ulong) returns an int.
    if (genActualType(retType) != type)
    {
        result = _compiler->gtFoldExpr(_compiler->gtNewCastNode(retType, result, /* unsigned */ true, retType));
    }
    return result;
}

void Llvm::buildIntrinsic(GenTreeIntrinsic* intrinsicNode)
{
    llvm::Intrinsic::ID intrinsicId = getLlvmIntrinsic(intrinsicNode->gtIntrinsicName);
    noway_assert(intrinsicId != llvm::Intrinsic::not_intrinsic);

    GenTree* op1 = intrinsicNode->gtGetOp1();
    if (varTypeIsIntegral(intrinsicNode))
    {
        // LeadingZeroCount, TrailingZeroCount and PopCount: the operand type can differ from the result type.
        Type* opLlvmType = getLlvmTypeForVarType(genActualType(op1));
        Value* op1Value = consumeValue(op1, opLlvmType);
        Value* intrinsicValue = (intrinsicId == llvm::Intrinsic::ctpop)
                                    ? _builder.CreateIntrinsic(intrinsicId, opLlvmType, op1Value)
                                    : _builder.CreateIntrinsic(intrinsicId, opLlvmType, {op1Value, _builder.getFalse()});
        intrinsicValue = _builder.CreateZExtOrTrunc(intrinsicValue, getLlvmTypeForVarType(intrinsicNode->TypeGet()));
        mapGenTreeToValue(intrinsicNode, intrinsicValue);
        return;
    }

    assert(varTypeIsFloating(intrinsicNode));
    Type* opLlvmType = getLlvmTypeForVarType(intrinsicNode->TypeGet());
    GenTree* op2 = intrinsicNode->gtGetOp2();
    Value* op1Value = consumeValue(op1, opLlvmType);
    Value* op2Value = (op2 != nullptr) ? consumeValue(op2, opLlvmType) : nullptr;

    Value* intrinsicValue;
    if (op2 == nullptr)
    {
        intrinsicValue = _builder.CreateIntrinsic(intrinsicId, opLlvmType, op1Value);
    }
    else
    {
        intrinsicValue = _builder.CreateIntrinsic(intrinsicId, opLlvmType, {op1Value, op2Value});
    }

    mapGenTreeToValue(intrinsicNode, intrinsicValue);
}

void Llvm::buildAtomicOp(GenTreeIndir* atomicOpNode)
{
    assert(atomicOpNode->OperIsAtomicOp());
    var_types opType = atomicOpNode->TypeGet();
    Value* addrValue = consumeAddressAndEmitNullCheck(atomicOpNode);
    Value* valueValue = consumeValue(atomicOpNode->Data(), getLlvmTypeForVarType(opType));

    llvm::AtomicRMWInst::BinOp binOpInst;
    switch (atomicOpNode->OperGet())
    {
        case GT_XAND:
            binOpInst = llvm::AtomicRMWInst::And;
            break;
        case GT_XORR:
            binOpInst = llvm::AtomicRMWInst::Or;
            break;
        case GT_XADD:
            binOpInst = llvm::AtomicRMWInst::Add;
            break;
        case GT_XCHG:
            binOpInst = llvm::AtomicRMWInst::Xchg;
            break;
        default:
            unreached();
    }

    auto emitAtomic = [&](llvm::Align alignment) -> Value* {
        return _builder.CreateAtomicRMW(binOpInst, addrValue, valueValue, alignment,
                                        llvm::AtomicOrdering::SequentiallyConsistent);
    };
    Value* oldValue = emitAtomicForAddress(atomicOpNode->Addr(), addrValue, genTypeSize(opType),
                                           emitAtomic DEBUGARG(atomicOpNode));

    mapGenTreeToValue(atomicOpNode, oldValue);
}

void Llvm::buildCmpXchg(GenTreeCmpXchg* cmpXchgNode)
{
    var_types opType = cmpXchgNode->TypeGet();
    Type* opLlvmType = getLlvmTypeForVarType(opType);
    Value* addrValue = consumeAddressAndEmitNullCheck(cmpXchgNode);
    Value* newValue = consumeValue(cmpXchgNode->Data(), opLlvmType);
    Value* cmpValue = consumeValue(cmpXchgNode->Comparand(), opLlvmType);

    // CmpXchg returns a tuple of { <type> previous value, i1 success }. We only need the former.
    auto emitAtomic = [&](llvm::Align alignment) -> Value* {
        llvm::AtomicOrdering order = llvm::AtomicOrdering::SequentiallyConsistent;
        Value* cmpXchgValue = _builder.CreateAtomicCmpXchg(addrValue, cmpValue, newValue, alignment, order, order);
        return _builder.CreateExtractValue(cmpXchgValue, 0);
    };
    Value* oldValue = emitAtomicForAddress(cmpXchgNode->Addr(), addrValue, genTypeSize(opType),
                                           emitAtomic DEBUGARG(cmpXchgNode));

    mapGenTreeToValue(cmpXchgNode, oldValue);
}

void Llvm::buildMemoryBarrier(GenTree* node)
{
    assert(node->OperIs(GT_MEMORYBARRIER));
    // "Interlocked.MemoryBarrier" is a full barrier. It only matters where other threads can observe the
    // order of memory accesses; on single-threaded WASM, no fence instruction is emitted either way.
    llvm::AtomicOrdering order = orderedVolatileAccesses() ? llvm::AtomicOrdering::SequentiallyConsistent
                                                           : llvm::AtomicOrdering::AcquireRelease;
    _builder.CreateFence(order);
}

void Llvm::buildCatchArg(GenTree* catchArg)
{
    BasicBlock* block = CurrentBlock();
    assert(catchArg->OperIs(GT_CATCH_ARG) && handlerGetsXcptnObj(block->GetCatchType()));
    assert(catchArg == FirstNonPhiNode(LIR::AsRange(block)));

    Value* catchArgValue;
    if (isBlockInFilter(block))
    {
        catchArgValue = getCurrentLlvmFunction()->getArg(2);
    }
    else
    {
        catchArgValue = getEHRegionInfo(block->getHndIndex()).CatchArgValue;
    }
    mapGenTreeToValue(catchArg, catchArgValue);
}

// NAOT-LLVM: Match RyuJIT for Win64 reverse P/Invokes. Unity consumes some byte flags
// in EAX. Win64 does not guarantee extension of AL, even with an LLVM zeroext attribute.
// Keep native calls and managed methods on the normal target ABI.
static unsigned win64CallbackResultBits(const llvm::Triple& triple, CorInfoType type)
{
    if (triple.isOSWindows() && triple.getArch() == llvm::Triple::x86_64)
    {
        switch (type)
        {
            case CORINFO_TYPE_BOOL:
            case CORINFO_TYPE_BYTE:
            case CORINFO_TYPE_UBYTE:
                return 8;
            case CORINFO_TYPE_CHAR:
            case CORINFO_TYPE_SHORT:
            case CORINFO_TYPE_USHORT:
                return 16;
            default:
                break;
        }
    }
    return 0;
}

void Llvm::buildReturn(GenTree* node)
{
    assert(node->OperIs(GT_RETURN, GT_RETFILT));
    assert(m_anyReturnsViaLowering || !node->OperIs(GT_RETURN));

    if (node->OperIs(GT_RETFILT) && _compiler->ehGetBlockHndDsc(CurrentBlock())->HasFaultHandler())
    {
        emitUnwindToOuterHandlerFromFault();
        return;
    }

    if (node->TypeIs(TYP_VOID))
    {
        _builder.CreateRetVoid();
        return;
    }

    GenTree* retValNode = node->gtGetOp1();
    Type* retLlvmType = getCurrentLlvmFunction()->getFunctionType()->getReturnType();

    Value* retValValue;
    // Special-case returning zero-initialized structs.
    if (node->TypeIs(TYP_STRUCT) && retValNode->IsIntegralConst(0))
    {
        retValValue = llvm::Constant::getNullValue(retLlvmType);
    }
    else if (_compiler->opts.IsReversePInvoke() && retValNode->TypeIs(TYP_STRUCT))
    {
        retValValue = reinterpretStructValue(getGenTreeValue(retValNode), retLlvmType);
    }
    else
    {
        retValValue = consumeValue(retValNode, retLlvmType);
    }

    if (node->OperIs(GT_RETURN) && _compiler->opts.IsReversePInvoke())
    {
        CorInfoType type = m_info->compMethodInfo->args.retType;
        unsigned bits = win64CallbackResultBits(m_context->Module.getTargetTriple(), type);
        if (bits != 0)
        {
            Value* narrow = _builder.CreateTrunc(retValValue, _builder.getIntNTy(bits));
            retValValue = _builder.CreateIntCast(narrow, retLlvmType,
                                                 type == CORINFO_TYPE_BYTE || type == CORINFO_TYPE_SHORT);
        }
    }
    _builder.CreateRet(retValValue);
}

//------------------------------------------------------------------------
// buildReturnSuspend: Generate code for a GT_RETURN_SUSPEND node.
//
// Publishes the continuation for our caller to pick up and returns a zero
// in place of the normal return value (which the caller will ignore).
//
// Arguments:
//    node - The GT_RETURN_SUSPEND node
//
void Llvm::buildReturnSuspend(GenTreeUnOp* node)
{
    assert(m_anyReturnsViaLowering && (getCurrentLlvmFunctionIndex() == ROOT_FUNC_IDX));

    Value* continuationValue = consumeValue(node->gtGetOp1(), getLlvmTypeForVarType(TYP_REF));
    _builder.CreateStore(continuationValue, getOrCreateAsyncContinuationAddressValue());

    Type* retLlvmType = getCurrentLlvmFunction()->getReturnType();
    if (retLlvmType->isVoidTy())
    {
        _builder.CreateRetVoid();
    }
    else
    {
        _builder.CreateRet(llvm::Constant::getNullValue(retLlvmType));
    }
}

//------------------------------------------------------------------------
// buildAsyncContinuation: Generate code for a GT_ASYNC_CONTINUATION node.
//
// The node represents the continuation returned by the preceding async
// call in the block. That value has already been obtained by "buildCall".
//
// Arguments:
//    node - The GT_ASYNC_CONTINUATION node
//
void Llvm::buildAsyncContinuation(GenTree* node)
{
    noway_assert(m_lastAsyncCallContinuationValue != nullptr);
    mapGenTreeToValue(node, m_lastAsyncCallContinuationValue);
    m_lastAsyncCallContinuationValue = nullptr;
}

//------------------------------------------------------------------------
// buildAsyncResumeInfo: Generate code for a GT_ASYNC_RESUME_INFO node.
//
// Produces the address of the "CORINFO_AsyncResumeInfo" of the resumption
// point, which the suspension code stores into the continuation.
//
// Arguments:
//    node - The GT_ASYNC_RESUME_INFO node
//
void Llvm::buildAsyncResumeInfo(GenTreeVal* node)
{
    unsigned stateNum = static_cast<unsigned>(node->gtVal1);
    unsigned stateCount = static_cast<unsigned>(_compiler->compSuspensionPoints->size());
    assert(stateNum < stateCount);

    if (m_asyncResumeInfoValues == nullptr)
    {
        m_asyncResumeInfoValues = new (_compiler->getAllocator(CMK_Codegen)) Value*[stateCount]();
    }

    if (m_asyncResumeInfoValues[stateNum] == nullptr)
    {
        void* resumeStubEntryPoint = nullptr;
        m_info->compCompHnd->getAsyncResumptionStub(&resumeStubEntryPoint);
        assert(resumeStubEntryPoint != nullptr);

        // The "DiagnosticIP" (used for async stack traces) is the stack trace IP the frame would have while suspended
        // at this point. We only have such IPs in the precise virtual unwinding model, where they are the addresses
        // of the call site table entries for methods with line numbers, and of the unwind info for other methods.
        llvm::Constant* diagnosticIp = llvm::Constant::getNullValue(getPtrLlvmType());
        if (m_preciseVirtualUnwindFrameLclNum != BAD_VAR_NUM)
        {
            unsigned callSiteIndex =
                (m_asyncResumeCallSiteIndices != nullptr) ? m_asyncResumeCallSiteIndices[stateNum] : 0;
            unsigned offset = 0;
            CORINFO_GENERIC_HANDLE ipSymbol = GetStackTraceIpForCallSite(callSiteIndex, &offset);
            if (ipSymbol != nullptr)
            {
                diagnosticIp = llvm::ConstantExpr::getGetElementPtr(Type::getInt8Ty(m_context->Context),
                                                                    getOrCreateSymbol(ipSymbol),
                                                                    getIntPtrConst(offset));
            }
        }

        static_assert(sizeof(CORINFO_AsyncResumeInfo) == 2 * TARGET_POINTER_SIZE);
        llvm::Constant* fields[] = {getOrCreateSymbol(CORINFO_GENERIC_HANDLE(resumeStubEntryPoint)), diagnosticIp};
        llvm::Constant* resumeInfoValue = llvm::ConstantArray::get(llvm::ArrayType::get(getPtrLlvmType(), 2), fields);

        m_asyncResumeInfoValues[stateNum] =
            new llvm::GlobalVariable(m_context->Module, resumeInfoValue->getType(), /* isConstant */ true,
                                     llvm::GlobalValue::InternalLinkage, resumeInfoValue, "AsyncResumeInfo");
    }

    mapGenTreeToValue(node, m_asyncResumeInfoValues[stateNum]);
}

void Llvm::buildJTrue(GenTree* node)
{
    Value* condValue = getGenTreeValue(node->gtGetOp1());
    assert(condValue->getType() == Type::getInt1Ty(m_context->Context)); // Only relops expected.

    BasicBlock* srcBlock = CurrentBlock();
    llvm::BasicBlock* trueLlvmBlock = getFirstLlvmBlockForBlock(srcBlock->GetTrueTarget());
    llvm::BasicBlock* falseLlvmBlock = getFirstLlvmBlockForBlock(srcBlock->GetFalseTarget());

    // Handle the degenerate case specially. PHI code depends on us not generating duplicate outgoing edges here.
    if (trueLlvmBlock == falseLlvmBlock)
    {
        _builder.CreateBr(falseLlvmBlock);
    }
    else
    {
        _builder.CreateCondBr(condValue, trueLlvmBlock, falseLlvmBlock, getCondBranchWeights(srcBlock));
    }
}

//------------------------------------------------------------------------
// isUnlikelyBlock: Is this block (almost) never executed?
//
// Arguments:
//    block - The block
//
// Return Value:
//    True if the block throws or RyuJit considers it to be run rarely, e. g. a slow path of a GC poll.
//
static bool isUnlikelyBlock(BasicBlock* block)
{
    return block->KindIs(BBJ_THROW) || block->isRunRarely();
}

//------------------------------------------------------------------------
// getCondBranchWeights: Get the branch weights of a conditional block.
//
// Arguments:
//    block - The block ending in a "JTRUE"
//
// Return Value:
//    The weights, or null if RyuJit has no information beyond "50/50". LLVM then makes up its own: weights
//    that merely restate a default would replace the better loop and call heuristics it has.
//
llvm::MDNode* Llvm::getCondBranchWeights(BasicBlock* block)
{
    assert(block->KindIs(BBJ_COND));

    bool isTrueUnlikely = isUnlikelyBlock(block->GetTrueTarget());
    bool isFalseUnlikely = isUnlikelyBlock(block->GetFalseTarget());
    llvm::MDBuilder builder(m_context->Context);
    if (isTrueUnlikely != isFalseUnlikely)
    {
        return isTrueUnlikely ? builder.createUnlikelyBranchWeights() : builder.createLikelyBranchWeights();
    }

    weight_t trueLikelihood = block->GetTrueEdge()->getLikelihood();
    if (fabs(trueLikelihood - 0.5) < 0.05)
    {
        return nullptr;
    }

    const uint32_t scale = 1u << 12;
    uint32_t trueWeight = static_cast<uint32_t>(trueLikelihood * scale + 0.5);
    return builder.createBranchWeights(max(trueWeight, 1u), max(scale - min(trueWeight, scale), 1u));
}

//------------------------------------------------------------------------
// getSwitchWeights: Get the branch weights of a switch.
//
// Arguments:
//    switchDesc - The switch targets, with the default case last
//
// Return Value:
//    The weights (default case first, as LLVM wants them), or null if all the cases are as likely or unlikely
//    as each other.
//
llvm::MDNode* Llvm::getSwitchWeights(BBswtDesc* switchDesc)
{
    unsigned caseCount = switchDesc->GetCaseCount();
    unsigned unlikelyCount = 0;
    for (unsigned i = 0; i < caseCount; i++)
    {
        unlikelyCount += isUnlikelyBlock(switchDesc->GetCase(i)->getDestinationBlock()) ? 1 : 0;
    }
    if ((unlikelyCount == 0) || (unlikelyCount == caseCount))
    {
        return nullptr;
    }

    auto weightOf = [switchDesc](unsigned i) -> uint32_t {
        return isUnlikelyBlock(switchDesc->GetCase(i)->getDestinationBlock()) ? 1 : (1u << 12);
    };
    llvm::SmallVector<uint32_t, 8> weights;
    weights.push_back(weightOf(caseCount - 1));
    for (unsigned i = 0; i < caseCount - 1; i++)
    {
        weights.push_back(weightOf(i));
    }
    return llvm::MDBuilder(m_context->Context).createBranchWeights(weights);
}

void Llvm::buildSwitch(GenTreeUnOp* switchNode)
{
    // While in IL "switch" can only take INTs, RyuJit has historically allowed native ints as well.
    // We follow suit and allow any value LLVM would.
    GenTree* destOp = switchNode->gtGetOp1();
    llvm::IntegerType* switchLlvmType = llvm::cast<llvm::IntegerType>(getLlvmTypeForVarType(genActualType(destOp)));
    Value* destValue = consumeValue(destOp, switchLlvmType);

    BasicBlock* srcBlock = CurrentBlock();
    assert(srcBlock->GetKind() == BBJ_SWITCH);

    BBswtDesc* switchDesc = srcBlock->GetSwitchTargets();
    unsigned casesCount = switchDesc->GetCaseCount() - 1;
    noway_assert(switchDesc->HasDefaultCase());

    BasicBlock* defaultDestBlock = switchDesc->GetDefaultCase()->getDestinationBlock();
    llvm::BasicBlock* defaultDestLlvmBlock = getFirstLlvmBlockForBlock(defaultDestBlock);
    llvm::SwitchInst* switchInst =
        _builder.CreateSwitch(destValue, defaultDestLlvmBlock, casesCount, getSwitchWeights(switchDesc));

    for (unsigned destIndex = 0; destIndex < casesCount; destIndex++)
    {
        llvm::ConstantInt* destIndexValue = llvm::ConstantInt::get(switchLlvmType, destIndex);
        llvm::BasicBlock* destLlvmBlock = getFirstLlvmBlockForBlock(switchDesc->GetCase(destIndex)->getDestinationBlock());

        switchInst->addCase(destIndexValue, destLlvmBlock);
    }
}

void Llvm::buildNullCheck(GenTreeIndir* nullCheckNode)
{
    if (m_context->ImplicitChecks && tryEmitFaultingLoad(nullCheckNode))
        return;

    consumeAddressAndEmitNullCheck(nullCheckNode);
}

void Llvm::buildBoundsCheck(GenTreeBoundsChk* boundsCheckNode)
{
    Type* checkLlvmType = getLlvmTypeForVarType(genActualType(boundsCheckNode->GetIndex()));
    Value* indexValue = consumeValue(boundsCheckNode->GetIndex(), checkLlvmType);
    Value* lengthValue = consumeValue(boundsCheckNode->GetArrayLength(), checkLlvmType);

    Value* indexOutOfRangeValue = _builder.CreateCmp(llvm::CmpInst::ICMP_UGE, indexValue, lengthValue);
    CorInfoHelpFunc helperFunc = static_cast<CorInfoHelpFunc>(_compiler->acdHelper(boundsCheckNode->gtThrowKind));
    emitJumpToThrowHelper(indexOutOfRangeValue, helperFunc DEBUGARG(boundsCheckNode));
}

void Llvm::buildCkFinite(GenTreeUnOp* ckNode)
{
    assert(varTypeIsFloating(ckNode));
    Type* fpLlvmType = getLlvmTypeForVarType(ckNode->TypeGet());
    Value* opValue = consumeValue(ckNode->gtGetOp1(), fpLlvmType);

    // Taken from IR Clang generates for "isfinite".
    Value* absOpValue = _builder.CreateIntrinsic(llvm::Intrinsic::fabs, fpLlvmType, opValue);
    Value* isNotFiniteValue = _builder.CreateFCmpUEQ(absOpValue, llvm::ConstantFP::get(fpLlvmType, INFINITY));
    emitJumpToThrowHelper(isNotFiniteValue, CORINFO_HELP_OVERFLOW DEBUGARG(ckNode));;

    mapGenTreeToValue(ckNode, opValue);
}

void Llvm::buildKeepAlive(GenTreeUnOp* keepAliveNode)
{
    // KEEPALIVE is used to represent implicit uses of GC-visible values, e. g.:
    //
    //  ObjWithFinalizer obj = new ObjWithFinalizer();
    //  NativeResource handle = obj.NativeResource;
    //  <-- Here the compiler could think liveness of "obj" ends and permit its finalization. -->
    //  NativeCall(handle);
    //  <-- We insert KeepAlive s.t. we don't finalize away "handle" while it is still in use by the native call. -->
    //  GC.KeepAlive(obj)
    //
    // Shadow lowering alone cannot preserve a last use once the v4
    // backend promotes write-only homes. Keep the AS1 value live at
    // this exact point through optimization and statepoint rewriting.
    GenTree* operand = keepAliveNode->gtGetOp1();
    if (m_context->NativeGcMaps && (CompactOptions() & 0x200) && varTypeIsGC(operand))
    {
        Value* value = consumeValue(operand, getLlvmTypeForVarType(operand->TypeGet()));
        auto* type = llvm::FunctionType::get(_builder.getVoidTy(), {value->getType()}, false);
        auto* use = llvm::InlineAsm::get(type, "", "r", /*hasSideEffects*/ true);
        auto* call = _builder.CreateCall(type, use, {value});
        call->addFnAttr(llvm::Attribute::get(call->getContext(), "gc-leaf-function"));
        call->setDoesNotThrow();
    }
}

void Llvm::buildILOffset(GenTreeILOffset* ilOffsetNode)
{
    if (m_diFunction == nullptr)
    {
        return;
    }

    llvm::DILocation* diLocation = getDebugLocation(ilOffsetNode->gtStmtDI);
    if (diLocation == nullptr)
    {
        // Leave the current DI location unchanged.
        return;
    }

    _builder.SetCurrentDebugLocation(diLocation);
}

void Llvm::buildCatchRet(BasicBlock* block)
{
    assert(block->GetKind() == BBJ_EHCATCHRET);

    llvm::BasicBlock* destLlvmBlock = getFirstLlvmBlockForBlock(block->GetTarget());
    switch (m_ehModel)
    {
        case CORINFO_LLVM_EH_NATIVE:
        case CORINFO_LLVM_EH_CPP:
        case CORINFO_LLVM_EH_EMULATED:
            _builder.CreateBr(destLlvmBlock);
            break;
        case CORINFO_LLVM_EH_WASM:
            _builder.CreateCatchRet(getCatchPadForHandler(block->getHndIndex()), destLlvmBlock);
            break;
        default:
            unreached();
    }
}

void Llvm::buildCallFinally(BasicBlock* block)
{
    assert(block->GetKind() == BBJ_CALLFINALLY);

    // Callfinally blocks always come in pairs, where the first block (BBJ_CALLFINALLY itself)
    // calls the finally (its "bbJumpDest") while the second block (BBJ_ALWAYS) provides in its
    // "bbJumpDest" the target to which the finally call (if not "retless") should return.
    // Other backends will simply skip generating the second block, while we will branch to it.
    //
    Function* finallyLlvmFunc = getLlvmFunctionForIndex(getLlvmFunctionIndexForBlock(block->GetTarget()));
    emitCallOrInvoke(finallyLlvmFunc, getShadowStack(), CSF_FUNCLET);

    // Some tricky EH flow configurations can make the ALWAYS part of the pair unreachable without
    // marking "block" "BBF_RETLESS_CALL". Detect this case by checking if the next block is reachable
    // at all.
    if (block->HasFlag(BBF_RETLESS_CALL) || !isReachable(block->Next()))
    {
        _builder.CreateUnreachable();
    }
    else
    {
        assert(block->isBBCallFinallyPair());
        _builder.CreateBr(getFirstLlvmBlockForBlock(block->Next()));
    }
}

Value* Llvm::consumeAddressAndEmitNullCheck(GenTreeIndir* indir)
{
    GenTree* addr = indir->Addr();
    target_size_t offset = 0;
    if (addr->isContained())
    {
        assert(addr->OperIs(GT_LEA) && addr->AsAddrMode()->HasBase() && !addr->AsAddrMode()->HasIndex());
        offset = addr->AsAddrMode()->Offset();
        addr = addr->AsAddrMode()->Base();
    }

    Value* addrValue = consumeAddress(addr);

    if ((indir->gtFlags & GTF_IND_NONFAULTING) == 0)
    {
        // Note how we emit the check **before** the inbounds GEP so as to avoid the latter producing poison.
        GenTree* checkAddr = getNullCheckBase(addr);
        Value*   checkValue = (checkAddr == addr) ? addrValue : consumeAddress(checkAddr);
        emitNullCheckForAddress(checkAddr, checkValue DEBUGARG(indir));
    }

    addrValue = gepOrAddrInBounds(addrValue, offset);
    return addrValue;
}

void Llvm::emitNullCheckForAddress(GenTree* addr, Value* addrValue DEBUGARG(GenTree* indir))
{
    // NAOT-LLVM: The address of a symbol, or of an offset into one, is never null, but LLVM cannot tell, as the
    // address of a symbol is only known at link time. Each such check would stay in the code.
    if (!isWasm())
    {
        Value* base = addrValue;
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
        {
            base = gep->getPointerOperand();
        }
        if (llvm::isa<llvm::GlobalValue>(base))
        {
            return;
        }
    }

    // The frontend's contract with the backend is that it will not insert null checks for accesses which
    // are inside the "[0..compMaxUncheckedOffsetForNullObject]" range. Thus, we usually need to check not
    // just for "null", but "null + small offset". However, for certain addresses, we know it will either
    // be a valid address, or null.
    Value* isNullValue;
    if (isAddressNullOrValid(addr))
    {
        // LLVM's FastISel, used for unoptimized code, is not able to generate sensible WASM unless we do
        // a comparison using an integer zero here. This workaround saves 5+% on debug code size.
        // TODO-LLVM: remove once https://github.com/llvm/llvm-project/issues/80053 is fixed. See issue #404.
        if (_compiler->opts.OptimizationDisabled())
        {
            Value* addrValueAsIntPtr = _builder.CreatePtrToInt(addrValue, getIntPtrLlvmType());
            isNullValue = _builder.CreateICmpEQ(addrValueAsIntPtr, getIntPtrConst(0));
        }
        else
        {
            isNullValue = _builder.CreateIsNull(addrValue);
        }
    }
    else
    {
        target_size_t checkOffset = static_cast<target_size_t>(_compiler->compMaxUncheckedOffsetForNullObject + 1);
        Value* checkValue = getIntPtrConst(checkOffset, addrValue->getType());
        isNullValue = _builder.CreateICmpULT(addrValue, checkValue);
    }

    FunctionInfo& root = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX);
    if (!root.FirstNullCheck)
        root.FirstNullCheck = isNullValue;
    emitJumpToThrowHelper(isNullValue, CORINFO_HELP_THROWNULLREF DEBUGARG(indir));
}

//------------------------------------------------------------------------
// getNullCheckBase: The part of an address that its null check tests.
//
// Arguments:
//    addr - The address of an indirection
//
// Return Value:
//    The object or byref an index or offset is added to, or "addr" itself.
//
// Notes:
//    An access through "base + offset" faults in the null page only when
//    "base" is null or in it: a valid object or byref plus an offset never
//    lands there, and an offset never turns a null base into valid memory.
//    Testing the base keeps the check invariant in a loop over an array or
//    span, where LLVM can hoist it out, instead of testing every element's
//    address. A constant base, as in "Unsafe.Add(ref Unsafe.NullRef<T>(), n)",
//    is left alone: code can use it to form a byref to an absolute address.
//
GenTree* Llvm::getNullCheckBase(GenTree* addr)
{
    while (addr->OperIs(GT_ADD) && addr->TypeIs(TYP_BYREF) && !addr->gtOverflow())
    {
        GenTree* base = addr->gtGetOp1();
        if (!base->TypeIs(TYP_REF, TYP_BYREF))
        {
            base = addr->gtGetOp2();
        }
        if (!base->TypeIs(TYP_REF, TYP_BYREF) || base->isContained() || base->IsIntegralConst())
        {
            break;
        }
        addr = base;
    }

    return addr;
}

bool Llvm::isAddressNullOrValid(GenTree* addr)
{
    if (addr->TypeIs(TYP_REF))
    {
        return true;
    }

    // Weed out transient byrefs that could've been created by "fgMorphField". This is not as easy as it may look
    // as we must accomodate for the possibility of the frontend transforming these in arbitrary ways. We do this
    // by taking advantage of the managed ABI which prohibits passing such byrefs across call boundaries.
    if (addr->OperIs(GT_LCL_VAR) && (addr->AsLclVar()->GetSsaNum() == SsaConfig::FIRST_SSA_NUM) &&
        _compiler->lvaGetDesc(addr->AsLclVar())->lvIsParam)
    {
        return true;
    }

    if (addr->IsCall())
    {
        return true;
    }

    return false;
}

void Llvm::emitAlignmentCheckForAddress(GenTree* addr, Value* addrValue, unsigned alignment DEBUGARG(GenTree* indir))
{
    if (isAddressAligned(addr, alignment))
    {
        // Nothing to do. This is quite common as atomics are usually used with class/static fields.
        return;
    }

    Value* addrValueAsIntValue = _builder.CreatePtrToInt(addrValue, getIntPtrLlvmType());
    Value* addrAlignBitsValue = _builder.CreateAnd(addrValueAsIntValue, alignment - 1);
    Value* addrIsNotAlignedValue = _builder.CreateICmpNE(addrAlignBitsValue, getIntPtrConst(0));
    emitJumpToThrowHelper(addrIsNotAlignedValue, CORINFO_HELP_THROWMISALIGN DEBUGARG(indir));
}

//------------------------------------------------------------------------
// emitAtomicForAddress: Emit an atomic operation on a naturally aligned address.
//
// Arguments:
//    addr       - The address node
//    addrValue  - The address
//    size       - The size of the accessed value
//    emitAtomic - Emits the atomic operation with the given alignment
//    node       - The atomic node (for diagnostics)
//
// Return Value:
//    The value produced by the atomic operation.
//
// Notes:
//    A misaligned address throws "DataMisalignedException", like on targets whose atomic instructions
//    fault. Where they accept any address, it uses LLVM's generic atomic library functions instead.
//
Value* Llvm::emitAtomicForAddress(GenTree*                             addr,
                                  Value*                               addrValue,
                                  unsigned                             size,
                                  llvm::function_ref<Value*(llvm::Align)> emitAtomic DEBUGARG(GenTree* node))
{
    if (!atomicsAcceptMisalignedAddresses() || isAddressAligned(addr, size))
    {
        emitAlignmentCheckForAddress(addr, addrValue, size DEBUGARG(node));
        return emitAtomic(llvm::Align(size));
    }

    Value* addrBitsValue = _builder.CreatePtrToInt(addrValue, getIntPtrLlvmType());
    Value* misalignmentValue = _builder.CreateAnd(addrBitsValue, size - 1);
    Value* isAlignedValue = _builder.CreateICmpEQ(misalignmentValue, getIntPtrConst(0));

    llvm::BasicBlock* alignedLlvmBlock = createInlineLlvmBlock();
    llvm::BasicBlock* misalignedLlvmBlock = createInlineLlvmBlock();
    llvm::BasicBlock* joinLlvmBlock = createInlineLlvmBlock();
    llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createLikelyBranchWeights();
    _builder.CreateCondBr(isAlignedValue, alignedLlvmBlock, misalignedLlvmBlock, branchWeights);

    _builder.SetInsertPoint(alignedLlvmBlock);
    Value* alignedValue = emitAtomic(llvm::Align(size));
    _builder.CreateBr(joinLlvmBlock);

    // LLVM lowers an underaligned atomic to a call to "__atomic_compare_exchange" or "__atomic_exchange".
    _builder.SetInsertPoint(misalignedLlvmBlock);
    Value* misalignedValue = emitAtomic(llvm::Align(1));
    _builder.CreateBr(joinLlvmBlock);

    _builder.SetInsertPoint(joinLlvmBlock);
    llvm::PHINode* resultValue = _builder.CreatePHI(alignedValue->getType(), 2);
    resultValue->addIncoming(alignedValue, alignedLlvmBlock);
    resultValue->addIncoming(misalignedValue, misalignedLlvmBlock);
    return resultValue;
}

//------------------------------------------------------------------------
// atomicsAcceptMisalignedAddresses: Whether atomic operations on misaligned addresses must work.
//
// Notes:
//    The heap of 32-bit x86 aligns objects, and so their 8-byte fields, only to 4 bytes, and its locked
//    instructions accept any address. Other targets align these fields, or fault like WebAssembly.
//    TODO-LLVM: x64 accepts misaligned atomics too, but only "Unsafe" code produces them there.
//
bool Llvm::atomicsAcceptMisalignedAddresses() const
{
    return m_context->Module.getTargetTriple().getArch() == llvm::Triple::x86;
}

bool Llvm::isAddressAligned(GenTree* addr, unsigned alignment)
{
    assert(isPow2(alignment));
    return getAddressAlignment(addr) >= llvm::Align(alignment);
}

Value* Llvm::consumeInitVal(GenTree* initVal, uint8_t* pValue)
{
    assert(initVal->isContained());
    if (initVal->IsIntegralConst())
    {
        assert(initVal->IsIntegralConst(0));
        *pValue = 0;
        return nullptr;
    }

    assert(initVal->OperIsInitVal());
    return consumeValue(initVal->gtGetOp1(), Type::getInt8Ty(m_context->Context));
}

void Llvm::consumeInitValAndEmitInitBlk(
    GenTree* initVal, Value* addrValue, ClassLayout* layout, llvm::Align alignment, bool isVolatile)
{
    uint8_t constInitValue;
    Value* initValue = consumeInitVal(initVal, &constInitValue);
    if (initValue != nullptr)
    {
        _builder.CreateMemSet(addrValue, initValue, layout->GetSize(), alignment, isVolatile);
        return;
    }

    emitMemSet(addrValue, constInitValue, layout->GetSize(), alignment, isVolatile);
}

void Llvm::storeObjAtAddress(
    Value* baseAddress, Value* data, ClassLayout* layout, llvm::Align alignment, bool isVolatile)
{
    StructDesc* structDesc = getStructDesc(layout->GetClassHandle());
    size_t fieldCount = structDesc->getFieldCount();
    // The first LLVM field that has not been stored yet.
    unsigned nextLlvmFieldIndex = 0;

    // The GC slots stored with a write barrier, here or by the recursive calls for struct fields.
    unsigned slotCount = layout->GetSlotCount();
    jitstd::vector<bool> slotsStored(slotCount, false, _compiler->getAllocator(CMK_Codegen));

    const llvm::StructLayout* dataLayout = nullptr;
    if (data->getType()->isStructTy())
    {
        dataLayout = m_context->Module.getDataLayout().getStructLayout(static_cast<llvm::StructType*>(data->getType()));
    }
    auto copyPaddingFields = [=, &nextLlvmFieldIndex](unsigned endLlvmFieldIndex) {
        for (unsigned llvmFieldIndex = nextLlvmFieldIndex; llvmFieldIndex < endLlvmFieldIndex; llvmFieldIndex++)
        {
            if (dataLayout != nullptr)
            {
                unsigned offset = static_cast<unsigned>(dataLayout->getElementOffset(llvmFieldIndex).getFixedValue());
                Value* fieldValue = _builder.CreateExtractValue(data, llvmFieldIndex);
                Value* address = gepOrAddr(baseAddress, offset);
                _builder.CreateAlignedStore(fieldValue, address, llvm::commonAlignment(alignment, offset), isVolatile);
            }
        }
        // The field at "endLlvmFieldIndex" is stored by the caller.
        nextLlvmFieldIndex = endLlvmFieldIndex + 1;
    };

    for (unsigned i = 0; i < fieldCount; i++)
    {
        FieldDesc fieldDesc = structDesc->getFieldDesc(i);
        unsigned fieldOffset = fieldDesc.getFieldOffset();

        Value* fieldData = nullptr;
        if (dataLayout != nullptr)
        {
            unsigned llvmFieldIndex = dataLayout->getElementContainingOffset(fieldOffset);
            if (llvmFieldIndex < nextLlvmFieldIndex)
            {
                // Stored as part of a larger LLVM field, see below.
                continue;
            }
            copyPaddingFields(llvmFieldIndex);

            fieldData = _builder.CreateExtractValue(data, llvmFieldIndex);

            // One LLVM field can hold several fields, e. g. both halves of a "Vector256<T>" are one LLVM vector.
            // Store it as a whole, once; the loop at the end stores any references in it with a write barrier.
            unsigned llvmFieldOffset =
                static_cast<unsigned>(dataLayout->getElementOffset(llvmFieldIndex).getFixedValue());
            uint64_t llvmFieldEnd =
                llvmFieldOffset + m_context->Module.getDataLayout().getTypeStoreSize(fieldData->getType());
            if ((llvmFieldOffset != fieldOffset) ||
                ((i + 1 < fieldCount) && (structDesc->getFieldDesc(i + 1).getFieldOffset() < llvmFieldEnd)))
            {
                Value* llvmFieldAddress = gepOrAddr(baseAddress, llvmFieldOffset);
                _builder.CreateAlignedStore(fieldData, llvmFieldAddress,
                                            llvm::commonAlignment(alignment, llvmFieldOffset), isVolatile);
                continue;
            }
        }
        else if (i != 0)
        {
            // The value that is not an LLVM struct was stored as a whole with the first field.
            continue;
        }
        else
        {
            // single field IL structs are not LLVM structs
            fieldData = data;
        }

        Value* address = gepOrAddr(baseAddress, fieldOffset);
        if (fieldData->getType()->isStructTy())
        {
            assert(fieldDesc.getClassHandle() != NO_CLASS_HANDLE);

            // recurse into struct, which stores the GC slots in it with a write barrier
            ClassLayout* fieldLayout = _compiler->typGetObjLayout(fieldDesc.getClassHandle());
            storeObjAtAddress(address, fieldData, fieldLayout, llvm::commonAlignment(alignment, fieldOffset),
                              isVolatile);

            unsigned fieldEndSlot = min(slotCount, (fieldOffset + fieldLayout->GetSize()) / TARGET_POINTER_SIZE);
            for (unsigned slot = fieldOffset / TARGET_POINTER_SIZE; slot < fieldEndSlot; slot++)
            {
                slotsStored[slot] = true;
            }
        }
        else
        {
            if (layout->IsGCRef(fieldOffset / TARGET_POINTER_SIZE))
            {
                // We can't be sure the address is on the heap, it could be the result of pointer arithmetic on a local var.
                emitHelperCall(CORINFO_HELP_CHECKED_ASSIGN_REF, {address, fieldData});
                slotsStored[fieldOffset / TARGET_POINTER_SIZE] = true;
            }
            else
            {
                _builder.CreateAlignedStore(fieldData, address, llvm::commonAlignment(alignment, fieldOffset),
                                            isVolatile);
            }
        }
    }

    if (dataLayout != nullptr)
    {
        copyPaddingFields(static_cast<unsigned>(dataLayout->getMemberOffsets().size()));
    }

    // With an explicit layout, a reference that overlaps a larger field is not a field of the LLVM struct (see
    // "getStructDesc"): its bytes were stored above as part of that field or as padding, without a write barrier.
    // Store each such reference again, with one.
    for (unsigned slot = 0; slot < slotCount; slot++)
    {
        if (layout->IsGCRef(slot) && !slotsStored[slot])
        {
            Value* address = gepOrAddr(baseAddress, slot * TARGET_POINTER_SIZE);
            Value* refValue = _builder.CreateAlignedLoad(getLlvmTypeForVarType(TYP_REF), address,
                                                         llvm::Align(TARGET_POINTER_SIZE), isVolatile);
            emitHelperCall(CORINFO_HELP_CHECKED_ASSIGN_REF, {address, refValue});
        }
    }
}

void Llvm::emitMemSet(Value* addr, uint8_t value, unsigned size, llvm::Align alignment, bool isVolatile)
{
    _builder.CreateMemSet(addr, _builder.getInt8(value), size, alignment, isVolatile);
}

void Llvm::emitJumpToThrowHelper(Value* jumpCondValue, CorInfoHelpFunc helperFunc DEBUGARG(GenTree* nodeThrowing))
{
    bool shadowTailCalledThrowHelper = false;
    if (_compiler->fgUseThrowHelperBlocks())
    {
        assert(CurrentBlock() != nullptr);

        // For code with throw helper blocks, create and use the shared helper block for raising the exception.
        ThrowHelperCode throwCode;
        Compiler::AcdKeyDesignator dsg = Compiler::AcdKeyDesignator::KD_NONE;
        ThrowHelperKey throwBlockKey{_compiler->bbThrowIndex(CurrentBlock(), &dsg), helperFunc};
        if (!m_throwHelperBlocksMap.Lookup(throwBlockKey, &throwCode))
        {
            LlvmBlockRange* currentLlvmBlocks = getCurrentLlvmBlocks();

            throwCode.LlvmBlock = llvm::BasicBlock::Create(m_context->Context, "BBTH", getCurrentLlvmFunction());
            LlvmBlockRange throwLlvmBlocks(throwCode.LlvmBlock);

            setCurrentEmitContextBlocks(&throwLlvmBlocks);
            emitHelperCall(helperFunc, {} DEBUGARG(&throwCode.ShadowTailCalledThrowHelper));
            _builder.CreateUnreachable();
            m_throwHelperBlocksMap.Set(throwBlockKey, throwCode);

            setCurrentEmitContextBlocks(currentLlvmBlocks);
        }
        INDEBUG(shadowTailCalledThrowHelper = throwCode.ShadowTailCalledThrowHelper);

        // Jump to the exception-throwing block on error.
        llvm::BasicBlock* nextLlvmBlock = createInlineLlvmBlock();
        llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createUnlikelyBranchWeights();
        _builder.CreateCondBr(jumpCondValue, throwCode.LlvmBlock, nextLlvmBlock, branchWeights);
        _builder.SetInsertPoint(nextLlvmBlock);
    }
    else
    {
        // The code to throw the exception will be generated inline; we will jump around it in the no exception case.
        llvm::BasicBlock* jumpCondLlvmBlock = _builder.GetInsertBlock();

        llvm::BasicBlock* throwLlvmBlock = createInlineLlvmBlock();
        _builder.SetInsertPoint(throwLlvmBlock);
        emitHelperCall(helperFunc, {} DEBUGARG(&shadowTailCalledThrowHelper));
        _builder.CreateUnreachable();

        llvm::BasicBlock* nextLlvmBlock = createInlineLlvmBlock();
        _builder.SetInsertPoint(jumpCondLlvmBlock);
        llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createUnlikelyBranchWeights();
        _builder.CreateCondBr(jumpCondValue, throwLlvmBlock, nextLlvmBlock, branchWeights);

        _builder.SetInsertPoint(nextLlvmBlock);
    }

#ifdef DEBUG
    if (shadowTailCalledThrowHelper)
    {
        SatisfyOptimizationRequirement(nodeThrowing, NOR_SHADOW_TAILCALL);
    }
#endif // DEBUG
}

Value* Llvm::emitCheckedArithmeticOperation(
    llvm::Intrinsic::ID intrinsicId, Value* op1Value, Value* op2Value DEBUGARG(GenTree* opNode))
{
    assert(op1Value->getType()->isIntegerTy() && op2Value->getType()->isIntegerTy());

    Value* checkedValue = _builder.CreateIntrinsic(intrinsicId, op1Value->getType(), {op1Value, op2Value});
    Value* isOverflowValue = _builder.CreateExtractValue(checkedValue, 1);
    emitJumpToThrowHelper(isOverflowValue, CORINFO_HELP_OVERFLOW DEBUGARG(opNode));

    return _builder.CreateExtractValue(checkedValue, 0);
}

llvm::CallBase* Llvm::emitGcStressCall(GenTreeCall* call, llvm::CallBase* callValue)
{
    assert(JitConfig.JitGcStress());
    if (callValue->getType()->isAggregateType())
    {
        // The helper can only keep alive one GC value.
        return callValue;
    }

    if (!isPotentialGcSafePoint(call))
    {
        // Not a safe point...
        return callValue;
    }

    Value* objValue;
    if (varTypeIsGC(call) || (call->TypeIs(TYP_STRUCT) && call->GetLayout(_compiler)->HasGCPtr()))
    {
        assert(callValue->getType()->isPointerTy());
        objValue = callValue;
    }
    else
    {
        objValue = llvm::Constant::getNullValue(getPtrLlvmType());
    }

    // The 'flag' will be unique to each callsite.
    Type* llvmType = Type::getInt8Ty(m_context->Context);
    llvm::GlobalValue::LinkageTypes linkage = llvm::GlobalValue::InternalLinkage;
    llvm::Constant* initValue = _builder.getInt8(0);
    Value* flagValue =
        new llvm::GlobalVariable(m_context->Module, llvmType, false, linkage, initValue, "RhpGcStressOnceFlag");

    llvm::CallBase* helperCallValue = emitHelperCall(CORINFO_HELP_LLVM_STRESS_GC, {objValue, flagValue});

    // The callee of a shadow tail call reuses this method's shadow frame and overwrites its header, so the frame is
    // gone once the call returns. Collect with the shadow stack ending at the frame's start: a walk from the frame's
    // end would read the callee's leftovers as this frame's unwind info and skip the frames of the callers.
    if ((callValue->arg_size() > 0) && (callValue->getArgOperand(0) == getShadowStack()))
    {
        helperCallValue->setArgOperand(0, getShadowStackForCallee(/* isTailCall */ true));
    }

    if (objValue == callValue)
    {
        callValue = helperCallValue;
    }

    return callValue;
}

llvm::CallBase* Llvm::emitHelperCall(
    CorInfoHelpFunc helperFunc, ArrayRef<Value*> sigArgs DEBUGARG(bool* pIsShadowTailCall))
{
    CORINFO_GENERIC_HANDLE handle = getSymbolHandleForHelperFunc(helperFunc);
    const char* symbolName = GetMangledSymbolName(handle);
    AddCodeReloc(handle);

    Function* helperLlvmFunc = getOrCreateKnownLlvmFunction(symbolName, [this, helperFunc]() {
        return createFunctionTypeForHelper(helperFunc);
    }, [this, helperFunc](Function* llvmFunc) {
        annotateHelperFunction(helperFunc, llvmFunc);
    });

    llvm::CallBase* call;
    CallSiteFacts callSiteFacts = getCallSiteFactsForHelper(helperFunc);
    if (helperCallHasShadowStackArg(helperFunc))
    {
        bool isShadowTailCall = canEmitHelperCallAsShadowTailCall(helperFunc);
        DBEXEC(pIsShadowTailCall != nullptr, *pIsShadowTailCall = isShadowTailCall);
        Value* shadowStackArg = getShadowStackForCallee(isShadowTailCall);
        ArrayStack<Value*> args(_compiler->getAllocator(CMK_Codegen), static_cast<int>(sigArgs.size() + 1));
        args.Push(shadowStackArg);
        for (Value* sigArg : sigArgs)
        {
            args.Push(sigArg);
        }

        call = emitCallOrInvoke(helperLlvmFunc, AsRef(args), callSiteFacts);
        if (m_context->NativeGcMaps && (CompactOptions() & 0x200))
            call->addFnAttr(llvm::Attribute::get(m_context->Context, "dotnet.managed-edge"));
    }
    else
    {
        call = emitCallOrInvoke(helperLlvmFunc, sigArgs, callSiteFacts);
    }

    return call;
}

//------------------------------------------------------------------------
// helperCallAlwaysThrows: Does this helper always throw?
//
// Notes:
//    Like "HelperCallProperties::AlwaysThrow", which leaves out the helper that
//    throws "DataMisalignedException" because other Jits never call it.
//
static bool helperCallAlwaysThrows(CorInfoHelpFunc helperFunc)
{
    return Compiler::s_helperCallProperties.AlwaysThrow(helperFunc) || (helperFunc == CORINFO_HELP_THROWMISALIGN);
}

bool Llvm::canEmitHelperCallAsShadowTailCall(CorInfoHelpFunc helperFunc)
{
    assert(helperCallHasShadowStackArg(helperFunc));

    // Right now the check on whether the call is in a "tail" position is simply that it won't return.
    if (helperCallAlwaysThrows(helperFunc) &&
        canEmitCallAsShadowTailCall(getCurrentProtectedRegionIndex() != EHblkDsc::NO_ENCLOSING_INDEX,
                                    isCurrentContextInFilter(), /* call */ nullptr))
    {
        return true;
    }

    return false;
}

llvm::CallBase* Llvm::emitCallOrInvoke(llvm::FunctionCallee callee, ArrayRef<Value*> args, CallSiteFacts callSiteFacts)
{
    INDEBUG(verifyFactsCollectedAboutCalls(callSiteFacts));
    llvm::BasicBlock* catchLlvmBlock = getUnwindLlvmBlockForCurrentInvoke();

    llvm::SmallVector<llvm::OperandBundleDef, 1> bundles{};
    if (m_ehModel == CORINFO_LLVM_EH_WASM)
    {
        llvm::CatchPadInst* catchPadInst = getCatchPadForHandler(getCurrentHandlerIndex());
        if ((catchPadInst != nullptr) && (catchPadInst->getFunction() == getCurrentLlvmFunction()))
        {
            bundles.push_back(llvm::OperandBundleDef("funclet", catchPadInst));
        }
    }

    // Runtime helpers also take raw addresses (e.g. the destination of a write
    // barrier). Keep GEPs typed up to that boundary.
    llvm::SmallVector<Value*, 8> convertedArgs;
    if (m_context->NativeGcMaps)
    {
        auto* type = callee.getFunctionType();
        for (unsigned i = 0; i < type->getNumParams(); i++)
        {
            Type* to = type->getParamType(i);
            if (args[i]->getType() != to && args[i]->getType()->isPointerTy() && to->isPointerTy())
            {
                if (convertedArgs.empty())
                    convertedArgs.append(args.begin(), args.end());
                convertedArgs[i] = _builder.CreateAddrSpaceCast(args[i], to);
            }
        }
        if (!convertedArgs.empty())
            args = convertedArgs;
    }

    llvm::CallBase* callInst;
    bool isThrowingCall = (callSiteFacts & CSF_NO_THROW) == 0;
    if (isThrowingCall && (catchLlvmBlock != nullptr) && (m_ehModel != CORINFO_LLVM_EH_EMULATED))
    {
        llvm::BasicBlock* nextLlvmBlock = createInlineLlvmBlock();
        callInst = _builder.CreateInvoke(callee, nextLlvmBlock, catchLlvmBlock, args, bundles);
        _builder.SetInsertPoint(nextLlvmBlock);
    }
    else
    {
        callInst = _builder.CreateCall(callee, args, bundles);

        if (!isThrowingCall)
        {
            callInst->setDoesNotThrow();
        }
    }

    if (isThrowingCall && (m_ehModel == CORINFO_LLVM_EH_EMULATED))
    {
        // In the emulated EH model, top-level calls also need to return early if they throw.
        if (catchLlvmBlock == nullptr)
        {
            catchLlvmBlock = getOrCreateExceptionThrownReturnBlock();
        }

        llvm::BasicBlock* nextLlvmBlock = createInlineLlvmBlock();
        Value* doUnwindValueAddr = getOrCreateExceptionThrownAddressValue();
        llvm::LoadInst* doUnwindValue = _builder.CreateLoad(Type::getInt32Ty(m_context->Context), doUnwindValueAddr);
        setRegion(doUnwindValue, LlvmMemoryRegion::RuntimeData);
        Value* doUnwindValueRelop = _builder.CreateICmpNE(doUnwindValue, _builder.getInt32(0));
        llvm::MDNode* branchWeights = llvm::MDBuilder(m_context->Context).createUnlikelyBranchWeights();
        _builder.CreateCondBr(doUnwindValueRelop, catchLlvmBlock, nextLlvmBlock, branchWeights);
        _builder.SetInsertPoint(nextLlvmBlock);
    }

    return callInst;
}

FunctionType* Llvm::createFunctionType()
{
    bool vectorCall = isVectorCall(m_info->compCallConv);
    SysVArgumentRegisters registers(m_context->Module.getTargetTriple(), _compiler->opts.IsReversePInvoke());
    jitstd::vector<Type*> argVec(_llvmArgCount, nullptr, _compiler->getAllocator(CMK_Codegen));
    for (unsigned i = 0; i < _compiler->lvaCount; i++)
    {
        LclVarDsc* varDsc = _compiler->lvaGetDesc(i);
        if (varDsc->lvIsParam)
        {
            assert(varDsc->lvLlvmArgNum != BAD_LLVM_ARG_NUM);
            Type* type = getLlvmTypeForLclVar(varDsc);
            if (_compiler->opts.IsReversePInvoke() && varDsc->TypeIs(TYP_STRUCT))
            {
                CORINFO_CLASS_HANDLE cls = varDsc->GetLayout()->GetClassHandle();
                CorInfoType abi = GetStructAbiType(cls, vectorCall ? CORINFO_LLVM_VECTORCALL_ARG : CORINFO_LLVM_NATIVE_ARG);
                type = getLlvmAbiType(abi, cls, vectorCall);
            }
            assert(!_compiler->opts.IsReversePInvoke() || (varDsc->lvLlvmArgNum == i));
            const auto& triple = m_context->Module.getTargetTriple();
            if (_compiler->opts.IsReversePInvoke() && _compiler->compHasSecretStubArgument() &&
                i == _compiler->lvaGetSecretStubArgumentVar() && triple.isOSWindows() &&
                triple.getArch() == llvm::Triple::x86_64)
            {
                type = _builder.getPtrTy();
            }
            argVec[varDsc->lvLlvmArgNum] = registers.Classify(type, _compiler->lvaIsImplicitByRefLocal(i));
        }
    }

    CORINFO_SIG_INFO* sig = &m_info->compMethodInfo->args;
    CorInfoType retType = getLlvmReturnType(sig->retType, sig->retTypeClass, nullptr, m_info->compCallConv);
    Type* retLlvmType = getLlvmAbiType(retType, sig->retTypeClass, vectorCall, /* isReturn */ true);
    if (_compiler->opts.IsReversePInvoke() &&
        win64CallbackResultBits(m_context->Module.getTargetTriple(), sig->retType) != 0)
    {
        retLlvmType = _builder.getInt32Ty();
    }

    if (vectorCall)
    {
        return vectorCallFunctionType(retLlvmType, AsRef(argVec), TARGET_POINTER_SIZE == 4);
    }
    return FunctionType::get(retLlvmType, AsRef(argVec), /* isVarArg */ false);
}

llvm::FunctionCallee Llvm::consumeCallTarget(GenTreeCall* call)
{
    NativeCallInfo native = getNativeCallInfo(call);
    Value* calleeValue;
    if (call->gtControlExpr != nullptr)
    {
        GenTree* calleeNode = call->gtControlExpr;
        calleeValue = consumeValue(calleeNode, getPtrLlvmType());
    }
    else
    {
        CORINFO_CONST_LOOKUP lookup = call->gtEntryPoint;
        CorInfoHelpFunc helperFunc = call->GetHelperNum();
        if (lookup.handle == nullptr)
        {
            lookup.accessType = IAT_VALUE;
            lookup.handle = getSymbolHandleForHelperFunc(helperFunc);
        }

        StringRef symbolName = GetMangledSymbolName(lookup.handle);
        AddCodeReloc(lookup.handle); // Replacement for _info.compCompHnd->recordRelocation.

        if (lookup.accessType == IAT_VALUE)
        {
            FunctionType* nativeType = call->IsUnmanaged() ? createFunctionTypeForCall(call, native.fixedCount) : nullptr;
            Function* llvmFunc = getOrCreateKnownLlvmFunction(symbolName, [this, call, nativeType]() -> FunctionType* {
                return nativeType != nullptr ? nativeType : createFunctionTypeForCall(call);
            }, [this, helperFunc, call, native](Function* llvmFunc) {
                if (call->IsUnmanaged())
                {
                    annotateNativeSignature(llvmFunc, call);
                    if (native.isDllImport)
                    {
                        llvmFunc->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
                    }
                }
                else if (helperFunc != CORINFO_HELP_UNDEF)
                {
                    annotateHelperFunction(helperFunc, llvmFunc);
                }
            }, /* isNativeSymbol */ call->IsUnmanaged());
            if (helperFunc == CORINFO_HELP_POLL_GC)
                getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).GcPoll = llvmFunc;

            // Multiple P/Invokes can use the same symbol with distinct signatures. Opaque
            // pointers let each call retain its own signature independently of the declaration.
            if (call->IsUnmanaged())
            {
                return {nativeType, llvmFunc};
            }
            if (m_context->NativeGcMaps)
                return {createFunctionTypeForCall(call), llvmFunc};
            return llvmFunc;
        }

        assert(lookup.accessType == IAT_PVALUE);
        calleeValue = getOrCreateSymbol(lookup.handle);
        calleeValue = _builder.CreateLoad(getPtrLlvmType(), calleeValue);

        if (m_hostImportCalls.Lookup(call))
        {
            // The cell of an import that cannot be resolved (e. g. because the signatures of its uses differ) is null.
            // We are past the "PINVOKE_BEGIN" helper call here and need to undo it before throwing.
            Value* isNullValue = _builder.CreateIsNull(calleeValue);
            llvm::BasicBlock* checkLlvmBlock = _builder.GetInsertBlock();

            llvm::BasicBlock* throwLlvmBlock = createInlineLlvmBlock();
            _builder.SetInsertPoint(throwLlvmBlock);
            if (!call->IsSuppressGCTransition())
            {
                emitHelperCall(CORINFO_HELP_JIT_PINVOKE_END, {} DEBUGARG(nullptr));
            }
            emitHelperCall(CORINFO_HELP_THROW_ENTRYPOINT_NOT_FOUND_EXCEPTION, {} DEBUGARG(nullptr));
            _builder.CreateUnreachable();

            llvm::BasicBlock* nextLlvmBlock = createInlineLlvmBlock();
            _builder.SetInsertPoint(checkLlvmBlock);
            _builder.CreateCondBr(isNullValue, throwLlvmBlock, nextLlvmBlock);
            _builder.SetInsertPoint(nextLlvmBlock);
        }
    }

    FunctionType* calleeFuncType = createFunctionTypeForCall(call, native.fixedCount);
    return {calleeFuncType, calleeValue};
}

FunctionType* Llvm::createFunctionTypeForSignature(CORINFO_SIG_INFO* pSig, CorInfoCallConvExtension convention)
{
    // Managed varargs are distinct from native variadic call sites.
    assert(!pSig->isVarArg());
    bool isManagedCallConv = pSig->getCallConv() == CORINFO_CALLCONV_DEFAULT;
    bool vectorCall = isVectorCall(convention);

    bool isReturnByRef;
    CorInfoType retType = getLlvmReturnType(pSig->retType, pSig->retTypeClass, &isReturnByRef, convention);
    Type* retLlvmType = getLlvmAbiType(retType, pSig->retTypeClass, vectorCall, /* isReturn */ true);

    ArrayStack<Type*> llvmParamTypes(_compiler->getAllocator(CMK_Codegen));
    if (isManagedCallConv)
    {
        llvmParamTypes.Push(getPtrLlvmType()); // The shadow stack.
    }

    // An explicit 'this' is the first argument of the signature, but it is passed as 'this'.
    if (pSig->hasThis())
    {
        llvmParamTypes.Push(isManagedCallConv ? getLlvmTypeForVarType(TYP_REF) : getPtrLlvmType());
    }

    if (isReturnByRef)
    {
        llvmParamTypes.Push(getPtrLlvmType());
    }

    if (pSig->hasTypeArg())
    {
        llvmParamTypes.Push(getPtrLlvmType());
    }

    if (pSig->isAsyncCall())
    {
        llvmParamTypes.Push(getLlvmTypeForVarType(TYP_REF)); // The continuation.
    }

    SysVArgumentRegisters registers(m_context->Module.getTargetTriple(), !isManagedCallConv, llvmParamTypes.Height());
    CORINFO_ARG_LIST_HANDLE sigArgs = pSig->args;
    unsigned firstArg = 0;
    if (pSig->hasExplicitThis())
    {
        sigArgs = m_info->compCompHnd->getArgNext(sigArgs);
        firstArg = 1;
    }
    for (unsigned i = firstArg; i < pSig->numArgs; i++, sigArgs = m_info->compCompHnd->getArgNext(sigArgs))
    {
        CORINFO_CLASS_HANDLE argSigClass;
        CorInfoType argSigType = strip(m_info->compCompHnd->getArgType(pSig, sigArgs, &argSigClass));
        bool byRef;
        CorInfoType argType = getLlvmArgTypeForArg(argSigType, argSigClass, &byRef, convention);

        llvmParamTypes.Push(registers.Classify(getLlvmAbiType(argType, argSigClass, vectorCall), byRef));
    }

    if (vectorCall)
    {
        return vectorCallFunctionType(retLlvmType, AsRef(llvmParamTypes), TARGET_POINTER_SIZE == 4);
    }
    return FunctionType::get(retLlvmType, AsRef(llvmParamTypes), /* isVarArg */ false);
}

FunctionType* Llvm::createFunctionTypeForCall(GenTreeCall* call, int fixedCount)
{
    bool vectorCall = isVectorCall(call->GetUnmanagedCallConv());
    llvm::Type* retLlvmType = getLlvmAbiType(call->gtCorInfoType, call->gtRetClsHnd, vectorCall, /* isReturn */ true);

    SysVArgumentRegisters registers(m_context->Module.getTargetTriple(), call->IsUnmanaged());
    ArrayStack<Type*> argVec(_compiler->getAllocator(CMK_Codegen));
    for (CallArg& arg : call->gtArgs.Args())
    {
        Type* type = getLlvmAbiType(getLlvmArgTypeForCallArg(&arg), arg.GetSignatureClassHandle(), vectorCall);
        argVec.Push(registers.Classify(type, arg.AbiInfo.IsPassedByReference()));
    }

    if (vectorCall)
    {
        return vectorCallFunctionType(retLlvmType, AsRef(argVec), TARGET_POINTER_SIZE == 4);
    }

    if (fixedCount >= 0)
    {
        unsigned fixed = static_cast<unsigned>(fixedCount) + (call->gtArgs.HasRetBuffer() ? 1 : 0);
        noway_assert(fixed <= static_cast<unsigned>(argVec.Height()));
        return FunctionType::get(retLlvmType, AsRef(argVec).take_front(fixed), /* isVarArg */ true);
    }

    return FunctionType::get(retLlvmType, AsRef(argVec), /* isVarArg */ false);
}

FunctionType* Llvm::createFunctionTypeForHelper(CorInfoHelpFunc helperFunc)
{
    const HelperFuncInfo& helperInfo = getHelperFuncInfo(helperFunc);

    ArrayStack<Type*> argVec(_compiler->getAllocator(CMK_Codegen));
    if (helperCallHasShadowStackArg(helperFunc))
    {
        argVec.Push(getPtrLlvmType());
    }

    size_t sigArgCount = helperInfo.GetSigArgCount();
    for (size_t i = 0; i < sigArgCount; i++)
    {
        CorInfoType argSigType = helperInfo.GetSigArgType(i);
        CORINFO_CLASS_HANDLE argSigClass = helperInfo.GetSigArgClass(_compiler, i);

        bool isArgPassedByRef;
        CorInfoType argType = getLlvmArgTypeForArg(argSigType, argSigClass, &isArgPassedByRef);
        assert(!isArgPassedByRef);

        argVec.Push(getLlvmTypeForCorInfoType(argType, argSigClass));
    }

    bool isReturnByRef;
    CORINFO_CLASS_HANDLE sigRetClass = helperInfo.GetSigReturnClass(_compiler);
    CorInfoType retType = getLlvmReturnType(helperInfo.GetSigReturnType(), sigRetClass, &isReturnByRef);
    assert(!isReturnByRef);

    Type* retLlvmType = getLlvmTypeForCorInfoType(retType, sigRetClass);
    FunctionType* llvmFuncType = FunctionType::get(retLlvmType, AsRef(argVec), /* isVarArg */ false);

    return llvmFuncType;
}

CallSiteFacts Llvm::getCallSiteFactsForCall(GenTreeCall* call)
{
    CallSiteFacts facts = CSF_NONE;
    if (!mayPhysicallyThrow(call))
    {
        facts |= CSF_NO_THROW;

#ifdef DEBUG
        // This fact is currently only used for validation, hence only set in DEBUG.
        if (!mayVirtuallyUnwind(call))
        {
            facts |= CSF_NO_VIRTUAL_UNWIND;
        }
#endif // DEBUG
    }
    return facts;
}

CallSiteFacts Llvm::getCallSiteFactsForHelper(CorInfoHelpFunc helperFunc)
{
    CallSiteFacts facts = CSF_NONE;
    if (!helperCallMayPhysicallyThrow(helperFunc))
    {
        facts |= CSF_NO_THROW;

#ifdef DEBUG
        // This fact is currently only used for validation, hence only set in DEBUG.
        if (!helperCallMayVirtuallyUnwind(helperFunc))
        {
            facts |= CSF_NO_VIRTUAL_UNWIND;
        }
#endif // DEBUG
    }
    return facts;
}

void Llvm::annotateHelperFunction(CorInfoHelpFunc helperFunc, Function* llvmFunc)
{
    if (!llvmFunc->getReturnType()->isVoidTy())
    {
        // Assume helpers won't return uninitialized memory or the like.
        llvmFunc->addRetAttr(llvm::Attribute::NoUndef);
    }

    HelperCallProperties& properties = Compiler::s_helperCallProperties;
    const bool isEmulatedEH = m_ehModel == CORINFO_LLVM_EH_EMULATED;
    const bool mayThrow = helperCallMayPhysicallyThrow(helperFunc);

    if (!mayThrow)
    {
        llvmFunc->setDoesNotThrow();
    }
    if (helperCallAlwaysThrows(helperFunc) && !isEmulatedEH)
    {
        llvmFunc->setDoesNotReturn();
    }
    if (helperCallAlwaysThrows(helperFunc))
    {
        // The code that raises an exception is the unlikely path of a method, which also tells LLVM to place it
        // out of line.
        llvmFunc->addFnAttr(llvm::Attribute::Cold);
    }
    if (properties.NonNullReturn(helperFunc) && llvmFunc->getReturnType()->isPointerTy())
    {
        // In the emulated EH model, "exceptional" returns may return zero.
        if (!isEmulatedEH || !mayThrow)
        {
            llvmFunc->addRetAttr(llvm::Attribute::NonNull);
        }
    }

    if (properties.IsAllocator(helperFunc))
    {
        switch (helperFunc)
        {
            // TODO-LLVM-Upstream: figure out how to avoid hardcoding the knowledge of which helpers can run finalizers.
            // E. g.: remove "has side effects" from "getNewHelper" and simply have this be part of the Jit/EE contract.
            // Or have it be part of some new "get helper properties" API.
            // TODO-LLVM: a JIT-EE helper properties query would replace this list. See issue #33.
            case CORINFO_HELP_NEWFAST:
            case CORINFO_HELP_NEWSFAST_FINALIZE:
            case CORINFO_HELP_NEWSFAST_ALIGN8_FINALIZE:
                break;

            default:
                llvmFunc->addRetAttr(llvm::Attribute::NoAlias);
                break;
        }
    }
}

//------------------------------------------------------------------------
// annotateHelperCallSite: Tell LLVM which helpers only read memory.
//
// Arguments:
//    helperFunc - The helper function
//    callValue  - The call of the helper
//
// Notes:
//    The attributes are claims about the runtime implementation of the helper, so each case below says
//    which code it is. They go on the call, not the declaration: the managed helper may be compiled into the
//    same module, where it keeps stores to its own shadow frame that "memory(read)" would allow LLVM to delete.
//    A helper that can throw is left out: with emulated exception handling it writes the exception state.
//    One that can run managed code or allocate can move objects.
//
void Llvm::annotateHelperCallSite(CorInfoHelpFunc helperFunc, llvm::CallBase* callValue)
{
    switch (helperFunc)
    {
        // "TypeCast.IsInstanceOfClass" (Runtime.Base\src\System\Runtime\TypeCast.cs) walks the base types of the
        // object and the target type. It does not write, allocate, throw or take locks.
        case CORINFO_HELP_ISINSTANCEOFCLASS:
            callValue->setOnlyReadsMemory();
            callValue->addFnAttr(llvm::Attribute::WillReturn);
            callValue->addFnAttr(llvm::Attribute::NoSync);
            callValue->addFnAttr(llvm::Attribute::NoFree);
            break;

        default:
            break;
    }
}

Function* Llvm::getOrCreateKnownLlvmFunction(StringRef                      name,
                                              std::function<FunctionType*()> createFunctionType,
                                              std::function<void(Function*)> annotateFunction,
                                              bool                           isNativeSymbol)
{
    llvm::Constant* llvmFuncOrAlias = m_context->Module.getNamedValue(name);
    if (llvmFuncOrAlias != nullptr)
    {
        if (llvm::isa<llvm::GlobalAlias>(llvmFuncOrAlias))
        {
            // This must be the alias created by "generateAuxiliaryArtifacts".
            llvmFuncOrAlias = llvm::cast<llvm::GlobalAlias>(llvmFuncOrAlias)->getAliasee();
        }

        Function* llvmFunc = llvm::cast<Function>(llvmFuncOrAlias);

        // NAOT-LLVM: an earlier method of this module may have declared or defined this function through another
        // path, e. g. a direct call to the managed method that also implements a helper. Annotate it here as well,
        // or the helper attributes are lost. Native symbols are the exception: calls to one symbol may use different
        // native signatures, so their declaration keeps the type and attributes of its first use.
        if (!isNativeSymbol)
        {
#ifdef DEBUG
            FunctionType* oldType = llvmFunc->getFunctionType();
            FunctionType* newType = createFunctionType();
            if (oldType != newType)
            {
                // A raw helper declaration and the managed definition may differ
                // only in pointer address spaces, never in the physical ABI.
                auto compatible = [](Type* a, Type* b) {
                    return a == b || (a->isPointerTy() && b->isPointerTy());
                };
                assert(m_context->NativeGcMaps && oldType->isVarArg() == newType->isVarArg());
                assert(oldType->getNumParams() == newType->getNumParams());
                assert(compatible(oldType->getReturnType(), newType->getReturnType()));
                for (unsigned i = 0; i < oldType->getNumParams(); i++)
                    assert(compatible(oldType->getParamType(i), newType->getParamType(i)));
            }
#endif
            annotateFunction(llvmFunc);
        }

        return llvmFunc;
    }

    Function* llvmFunc = Function::Create(createFunctionType(), Function::ExternalLinkage, name, m_context->Module);
    annotateFunction(llvmFunc);
    return llvmFunc;
}

EHRegionInfo& Llvm::getEHRegionInfo(unsigned ehIndex)
{
    assert(ehIndex < _compiler->compHndBBtabCount);
    return m_EHRegionsInfo[ehIndex];
}

llvm::BasicBlock* Llvm::getUnwindLlvmBlockForCurrentInvoke()
{
    llvm::BasicBlock* catchLlvmBlock = nullptr;
    unsigned tryIndex = getCurrentProtectedRegionIndex();
    if (tryIndex != EHblkDsc::NO_ENCLOSING_INDEX)
    {
        // Due to unreachable code, we may not have unwind blocks for the innermost region.
        do
        {
            catchLlvmBlock = getEHRegionInfo(tryIndex).UnwindBlock;
            tryIndex = _compiler->ehGetEnclosingTryIndex(tryIndex);
        }
        while ((catchLlvmBlock == nullptr) && (tryIndex != EHblkDsc::NO_ENCLOSING_INDEX));

        // Protected region index that is set in the emit context refers to the "logical" enclosing
        // protected region, i. e. the one before funclet creation. But we do not need to (in fact,
        // cannot) emit an invoke targeting block inside a different LLVM function.
        if ((catchLlvmBlock != nullptr) && (catchLlvmBlock->getParent() != getCurrentLlvmFunction()))
        {
            catchLlvmBlock = nullptr;
        }
    }

    return catchLlvmBlock;
}

void Llvm::emitUnwindToOuterHandler()
{
    if (m_ehModel == CORINFO_LLVM_EH_WASM)
    {
        Function* wasmRethrowLlvmFunc =
            llvm::Intrinsic::getOrInsertDeclaration(&m_context->Module, llvm::Intrinsic::wasm_rethrow);
        emitCallOrInvoke(wasmRethrowLlvmFunc, {}, CSF_NONE);
        _builder.CreateUnreachable();
    }
    else
    {
        llvm::BasicBlock* outerUnwindLlvmBlock = getUnwindLlvmBlockForCurrentInvoke();
        if (outerUnwindLlvmBlock != nullptr)
        {
            // We have the "native" handler entry; use its immediate successor for "local" unwind.
            outerUnwindLlvmBlock = outerUnwindLlvmBlock->getNextNode();
            assert(outerUnwindLlvmBlock != nullptr);
            _builder.CreateBr(outerUnwindLlvmBlock);
        }
        else
        {
            llvm::BasicBlock* resumeLlvmBlock =
                getLlvmFunctionInfoForIndex(getCurrentLlvmFunctionIndex()).ResumeLlvmBlock;
            assert(resumeLlvmBlock != nullptr);
            _builder.CreateBr(resumeLlvmBlock);
        }
    }
}

void Llvm::emitUnwindToOuterHandlerFromFault()
{
    unsigned ehIndex = getCurrentHandlerIndex();
    EHblkDsc* ehDsc = _compiler->ehGetDsc(ehIndex);
    assert(ehDsc->HasFinallyOrFaultHandler());

    // Pop the sparse virtual unwind frame if this is the outermost fault that uses the unwind index.
    if ((m_sparseVirtualUnwindFrameLclNum != BAD_VAR_NUM) &&
        (m_unwindIndexMap->Bottom(ehIndex) == UNWIND_INDEX_NOT_IN_TRY_CATCH))
    {
        if ((ehDsc->ebdEnclosingTryIndex == EHblkDsc::NO_ENCLOSING_INDEX) ||
            (m_unwindIndexMap->Bottom(ehDsc->ebdEnclosingTryIndex) != UNWIND_INDEX_NOT_IN_TRY_CATCH))
        {
            assert((ehDsc->ebdEnclosingTryIndex == EHblkDsc::NO_ENCLOSING_INDEX) ||
                   (m_unwindIndexMap->Bottom(ehDsc->ebdEnclosingTryIndex) == UNWIND_INDEX_NOT_IN_TRY));
            emitHelperCall(CORINFO_HELP_LLVM_EH_POP_UNWOUND_VIRTUAL_FRAMES);
        }
    }
    emitUnwindToOuterHandler();
}

Function* Llvm::getOrCreatePersonalityLlvmFunction(CorInfoLlvmEHModel ehModel)
{
    switch (ehModel)
    {
        case CORINFO_LLVM_EH_NATIVE:
            return getOrCreateKnownLlvmFunction(m_context->Module.getTargetTriple().isOSWindows()
                                                    ? "__C_specific_handler" : "__gxx_personality_v0",
                [this]() { return FunctionType::get(_builder.getInt32Ty(), true); });
        case CORINFO_LLVM_EH_CPP:
            return getOrCreateKnownLlvmFunction("__gxx_personality_v0", [this]() {
                Type* ptrLlvmType = getPtrLlvmType();
                Type* int32LlvmType = Type::getInt32Ty(m_context->Context);
                Type* cppExcTupleLlvmType = llvm::StructType::get(ptrLlvmType, int32LlvmType);
                return FunctionType::get(cppExcTupleLlvmType, {int32LlvmType, ptrLlvmType, ptrLlvmType}, /* isVarArg */ true);
            });
            break;
        case CORINFO_LLVM_EH_WASM:
            return getOrCreateKnownLlvmFunction("__gxx_wasm_personality_v0", [this]() {
                return FunctionType::get(Type::getInt32Ty(m_context->Context), /* isVarArg */ true);
            });
        case CORINFO_LLVM_EH_EMULATED:
            return nullptr;
        default:
            unreached();
    }
}

llvm::CatchPadInst* Llvm::getCatchPadForHandler(unsigned hndIndex)
{
    assert(m_ehModel == CORINFO_LLVM_EH_WASM);
    if (hndIndex == EHblkDsc::NO_ENCLOSING_INDEX)
    {
        return nullptr;
    }

    // We need the second block since the first contains the catchswitch.
    llvm::BasicBlock* catchSwitchLlvmBlock = getEHRegionInfo(hndIndex).UnwindBlock;
    if (catchSwitchLlvmBlock == nullptr)
    {
        assert(!isReachable(_compiler->ehGetDsc(hndIndex)->ExFlowBlock()));
        return nullptr;
    }

    llvm::BasicBlock* catchPadLlvmBlock = catchSwitchLlvmBlock->getNextNode();
    llvm::CatchPadInst* catchPadInst = llvm::cast<llvm::CatchPadInst>(catchPadLlvmBlock->getFirstNonPHIIt());
    return catchPadInst;
}

llvm::BasicBlock* Llvm::getOrCreateExceptionThrownReturnBlock()
{
    assert(m_ehModel == CORINFO_LLVM_EH_EMULATED);

    FunctionInfo& funcInfo = getLlvmFunctionInfoForIndex(getCurrentLlvmFunctionIndex());
    if (funcInfo.ExceptionThrownReturnLlvmBlock == nullptr)
    {
        llvm::BasicBlock* block = llvm::BasicBlock::Create(m_context->Context, "BBRE", funcInfo.LlvmFunction);
        Type* llvmRetType = funcInfo.LlvmFunction->getReturnType();
        if (!llvmRetType->isVoidTy())
        {
            Value* zeroValue = llvm::Constant::getNullValue(llvmRetType);
            llvm::ReturnInst::Create(m_context->Context, zeroValue, block);
        }
        else
        {
            llvm::ReturnInst::Create(m_context->Context, block);
        }
        funcInfo.ExceptionThrownReturnLlvmBlock = block;
    }

    return funcInfo.ExceptionThrownReturnLlvmBlock;
}

Value* Llvm::getOrCreateExceptionThrownAddressValue()
{
    assert(m_ehModel == CORINFO_LLVM_EH_EMULATED);
    if (m_exceptionThrownAddressValue == nullptr)
    {
        m_exceptionThrownAddressValue = getOrCreateSymbol(GetExceptionThrownVariable(), /* isThreadLocal */ true);
    }

    // Compute the address once per function, as a backend otherwise computes it again for each check, which is
    // a call on targets with emulated TLS. Only the address is invariant: the flag itself needs a fresh load.
    FunctionInfo& funcInfo = getLlvmFunctionInfoForIndex(getCurrentLlvmFunctionIndex());
    if (_builder.GetInsertBlock()->getParent() == funcInfo.LlvmFunction)
    {
        if (!funcInfo.ExceptionFlagAddress)
            funcInfo.ExceptionFlagAddress = callbackTlsAddress(funcInfo.LlvmFunction, m_exceptionThrownAddressValue);
        return funcInfo.ExceptionFlagAddress;
    }
    return m_exceptionThrownAddressValue;
}

Value* Llvm::getOrCreateAsyncContinuationAddressValue()
{
    if (m_asyncContinuationAddressValue == nullptr)
    {
        // Defined by the runtime in "Runtime\Llvm\AsyncHelpers.cpp".
        m_asyncContinuationAddressValue = getOrCreateDataSymbol("RhpAsyncContinuation", /* isThreadLocal */ true);
    }

    return m_asyncContinuationAddressValue;
}

llvm::GlobalVariable* Llvm::getOrCreateDataSymbol(StringRef symbolName, bool isThreadLocal)
{
    llvm::GlobalVariable* symbol = m_context->Module.getGlobalVariable(symbolName);
    if (symbol == nullptr)
    {
        assert(m_context->Module.getNamedValue(symbolName) == nullptr); // No duplicate symbols!
        Type* symbolLlvmType = getPtrLlvmType();
        symbol = new llvm::GlobalVariable(m_context->Module, symbolLlvmType, false, llvm::GlobalValue::ExternalLinkage,
                                          nullptr, symbolName);
        symbol->setThreadLocal(isThreadLocal);
    }
    return symbol;
}

llvm::GlobalValue* Llvm::getOrCreateSymbol(CORINFO_GENERIC_HANDLE symbolHandle, bool isThreadLocal)
{
    StringRef symbolName = GetMangledSymbolName(symbolHandle);
    AddCodeReloc(symbolHandle);

    CORINFO_SIG_INFO sig;
    llvm::GlobalValue* symbol;
    CorInfoCallConvExtension convention;
    if (GetSignatureForMethodSymbol(symbolHandle, &sig, &convention)) // Is this a data symbol or a function symbol?
    {
        symbol = getOrCreateKnownLlvmFunction(symbolName, [this, &sig, convention]() {
            return createFunctionTypeForSignature(&sig, convention);
        }, [this, &sig, convention](Function* function) {
            if (convention != CorInfoCallConvExtension::Managed)
            {
                annotateNativeSignature(function, nullptr, &sig, convention);
            }
        }, /* isNativeSymbol */ convention != CorInfoCallConvExtension::Managed);
    }
    else
    {
        symbol = getOrCreateDataSymbol(symbolName, isThreadLocal);
    }

    return symbol;
}

llvm::Constant* Llvm::getIntPtrConst(target_size_t value, Type* llvmType)
{
    if (llvmType == nullptr)
    {
        llvmType = getIntPtrLlvmType();
    }
    return llvm::Constant::getIntegerValue(llvmType, llvm::APInt(TARGET_POINTER_BITS, value));
}

// We assume that all the GEPs are for elements of size Int8 (byte)
Value* Llvm::gepOrAddr(Value* addr, target_size_t offset)
{
    if (offset == 0)
    {
        return addr;
    }

    return _builder.CreateGEP(Type::getInt8Ty(m_context->Context), addr, getIntPtrConst(offset));
}

Value* Llvm::gepOrAddrInBounds(Value* addr, target_size_t offset)
{
    if (offset == 0)
    {
        return addr;
    }

    return _builder.CreateInBoundsGEP(Type::getInt8Ty(m_context->Context), addr, getIntPtrConst(offset));
}

Value* Llvm::getShadowStack()
{
    if (getCurrentLlvmFunctionIndex() == ROOT_FUNC_IDX)
    {
        return _localsMap[{m_shadowStackLclNum, m_shadowStackSsaNum}];
    }

    // Note that funclets also have the shadow stack arg in the 0th position.
    return getCurrentLlvmFunction()->getArg(SHADOW_STACK_ARG_INDEX);
}

// Shadow stack moved up to avoid overwriting anything on the stack in the compiling method
Value* Llvm::getShadowStackForCallee(bool isTailCall)
{
    unsigned calleeShadowStackOffset = getCalleeShadowStackOffset(getCurrentLlvmFunctionIndex(), isTailCall);
    return gepOrAddrInBounds(getShadowStack(), calleeShadowStackOffset);
}

void Llvm::setCurrentEmitContextForBlock(BasicBlock* block)
{
    unsigned funcIdx = getLlvmFunctionIndexForBlock(block);
    unsigned tryIndex = block->hasTryIndex() ? block->getTryIndex() : EHblkDsc::NO_ENCLOSING_INDEX;
    unsigned hndIndex = block->hasHndIndex() ? block->getHndIndex() : EHblkDsc::NO_ENCLOSING_INDEX;
    LlvmBlockRange* llvmBlocks = getLlvmBlocksForBlock(block);

    setCurrentEmitContext(funcIdx, tryIndex, hndIndex, llvmBlocks);
    m_currentBlock = block;
}

void Llvm::setCurrentEmitContextBlocks(LlvmBlockRange* llvmBlocks)
{
    llvm::BasicBlock* insertLlvmBlock = llvmBlocks->LastBlock;
    if (Instruction* terminator = getTerminatorOrNull(insertLlvmBlock))
    {
        _builder.SetInsertPoint(terminator);
    }
    else
    {
        _builder.SetInsertPoint(insertLlvmBlock);
    }
    m_currentLlvmBlocks = llvmBlocks;
}

void Llvm::setCurrentEmitContext(unsigned funcIdx, unsigned tryIndex, unsigned hndIndex, LlvmBlockRange* llvmBlocks)
{
    assert(getLlvmFunctionForIndex(funcIdx) == llvmBlocks->LastBlock->getParent());

    bool isNewFunction = funcIdx != m_currentLlvmFunctionIndex;
    m_currentLlvmFunctionIndex = funcIdx;
    m_currentProtectedRegionIndex = tryIndex;
    m_currentHandlerIndex = hndIndex;
    setCurrentEmitContextBlocks(llvmBlocks);

    if (isNewFunction)
    {
        resetDebugLocationForFunction(funcIdx);
    }

    // "Raw" emission contexts do not have a current IR block.
    m_currentBlock = nullptr;
}

unsigned Llvm::getCurrentLlvmFunctionIndex() const
{
    return m_currentLlvmFunctionIndex;
}

//------------------------------------------------------------------------
// getCurrentProtectedRegionIndex: Get the current protected region's index.
//
// Return Value:
//    Index of the EH descriptor for the (innermost) protected region ("try")
//    enclosing code in the current emit context.
//
unsigned Llvm::getCurrentProtectedRegionIndex() const
{
    return m_currentProtectedRegionIndex;
}

//------------------------------------------------------------------------
// getCurrentHandlerIndex: Get the current handler index.
//
// Return Value:
//    Index of the EH descriptor for the (innermost) handler enclosing code
//    in the current emit context.
//
unsigned Llvm::getCurrentHandlerIndex() const
{
    return m_currentHandlerIndex;
}

LlvmBlockRange* Llvm::getCurrentLlvmBlocks() const
{
    assert(m_currentLlvmBlocks != nullptr);
    return m_currentLlvmBlocks;
}

bool Llvm::isCurrentContextInFilter() const
{
    return _compiler->funGetFunc(getCurrentLlvmFunctionIndex())->funKind == FUNC_FILTER;
}

Function* Llvm::getRootLlvmFunction()
{
    return getLlvmFunctionForIndex(ROOT_FUNC_IDX);
}

Function* Llvm::getCurrentLlvmFunction()
{
    return getLlvmFunctionForIndex(getCurrentLlvmFunctionIndex());
}

Function* Llvm::getLlvmFunctionForIndex(unsigned funcIdx)
{
    return getLlvmFunctionInfoForIndex(funcIdx).LlvmFunction;
}

FunctionInfo& Llvm::getLlvmFunctionInfoForIndex(unsigned funcIdx)
{
    assert(isLlvmFunctionReachable(funcIdx));
    return m_functions[funcIdx];
}

unsigned Llvm::getLlvmFunctionIndexForBlock(BasicBlock* block) const
{
    unsigned funcIdx = ROOT_FUNC_IDX;
    if (block->hasHndIndex())
    {
        EHblkDsc* ehDsc = _compiler->ehGetDsc(block->getHndIndex());
        funcIdx = isBlockInFilter(block) ? ehDsc->ebdFilterFuncIndex : ehDsc->ebdFuncIndex;
    }

    return funcIdx;
}

unsigned Llvm::getLlvmFunctionIndexForProtectedRegion(unsigned tryIndex) const
{
    unsigned funcIdx = ROOT_FUNC_IDX;
    if (tryIndex != EHblkDsc::NO_ENCLOSING_INDEX)
    {
        EHblkDsc* ehDsc = _compiler->ehGetDsc(tryIndex);
        if (ehDsc->ebdEnclosingHndIndex != EHblkDsc::NO_ENCLOSING_INDEX)
        {
            // Note here we will correctly get the "filter handler" part of filter.
            // There can be no protected regions in the "filter" parts of filters.
            funcIdx = _compiler->ehGetDsc(ehDsc->ebdEnclosingHndIndex)->ebdFuncIndex;
        }
    }

    return funcIdx;
}

bool Llvm::isLlvmFunctionReachable(unsigned funcIdx) const
{
    return m_functions[funcIdx].LlvmFunction != nullptr;
}

llvm::BasicBlock* Llvm::createInlineLlvmBlock()
{
    Function* llvmFunc = getCurrentLlvmFunction();
    LlvmBlockRange* llvmBlocks = getCurrentLlvmBlocks();
    llvm::BasicBlock* insertBefore = llvmBlocks->LastBlock->getNextNode();
    llvm::BasicBlock* inlineLlvmBlock = llvm::BasicBlock::Create(m_context->Context, "", llvmFunc, insertBefore);

#ifdef DEBUG
    StringRef blocksName = llvmBlocks->FirstBlock->getName();
    if (llvmBlocks->Count != 1)
    {
        blocksName = blocksName.take_front(blocksName.find_last_of('.'));
    }

    inlineLlvmBlock->setName(blocksName + "." + Twine(llvmBlocks->Count + 1));

    if (llvmBlocks->Count == 1)
    {
        // Modifying the name will invalidate "blocksName" so do it last.
        llvmBlocks->FirstBlock->setName(blocksName + ".1");
    }
    llvmBlocks->Count++;
#endif // DEBUG

    llvmBlocks->LastBlock = inlineLlvmBlock;
    return inlineLlvmBlock;
}

LlvmBlockRange* Llvm::getLlvmBlocksForBlock(BasicBlock* block)
{
    LlvmBlockRange* llvmBlockRange = static_cast<LlvmBlockRange*>(block->bbEmitCookie);
    assert(llvmBlockRange != nullptr);
    return llvmBlockRange;
}

llvm::BasicBlock* Llvm::getFirstLlvmBlockForBlock(BasicBlock* block)
{
    return getLlvmBlocksForBlock(block)->FirstBlock;
}

//------------------------------------------------------------------------
// getLastLlvmBlockForBlock: Get the last LLVM basic block for "block".
//
// During code generation, a given IR block can be split into multiple
// LLVM blocks, due to, e. g., inline branches. This function returns
// the last of these generated blocks.
//
// Arguments:
//    block - The IR block
//
// Return Value:
//    LLVM block containing "block"'s terminator instruction.
//
llvm::BasicBlock* Llvm::getLastLlvmBlockForBlock(BasicBlock* block)
{
    return getLlvmBlocksForBlock(block)->LastBlock;
}

InsertPoint Llvm::getOrCreateEarlyPrologForFunction(unsigned funcIdx)
{
    FunctionInfo& funcInfo = getLlvmFunctionInfoForIndex(funcIdx);
    Instruction* inst = funcInfo.LastEarlyPrologInst;
    if (funcIdx == ROOT_FUNC_IDX)
    {
        // The root prolog is always created eagerly.
        if (inst == nullptr)
        {
            llvm::BasicBlock* llvmBlock = &funcInfo.LlvmFunction->getEntryBlock();
            return {llvmBlock, llvmBlock->begin()};
        }
        return {inst->getParent(), inst->getNextNode()->getIterator()};
    }
    if (inst == nullptr)
    {
        Function* llvmFunc = funcInfo.LlvmFunction;
        llvm::BasicBlock* llvmFuncBlock = &llvmFunc->getEntryBlock();
        llvm::BasicBlock* prologLlvmBlock =
            llvm::BasicBlock::Create(m_context->Context, BBNAME("BB", 0), llvmFunc, llvmFuncBlock);

        inst = llvm::BranchInst::Create(llvmFuncBlock, prologLlvmBlock);
        funcInfo.LastEarlyPrologInst = inst;
    }
    return {inst->getParent(), inst->getIterator()};
}

//------------------------------------------------------------------------
// isReachable: Does this block have an immediate dominator?
//
// Arguments:
//    block - The block to check
//
// Return Value:
//    Whether "block" has an immediate dominator, i. e. is statically
//    reachable and not the first block. If we do not have dominators
//    built, all blocks are assumed to be reachable.
//
bool Llvm::isReachable(BasicBlock* block) const
{
    return (_compiler->m_domTree != nullptr) ? _compiler->m_dfsTree->Contains(block) : true;
}

BasicBlock* Llvm::getFirstBlockForFunction(unsigned funcIdx) const
{
    if (funcIdx == ROOT_FUNC_IDX)
    {
        return _compiler->fgFirstBB;
    }

    FuncInfoDsc* funcInfo = _compiler->funGetFunc(funcIdx);
    EHblkDsc* ehDsc = _compiler->ehGetDsc(funcInfo->funEHIndex);
    return (funcInfo->funKind == FUNC_FILTER) ? ehDsc->ebdFilter : ehDsc->ebdHndBeg;
}

Value* Llvm::getLocalAddr(unsigned lclNum)
{
    Value* addrValue;
    if (getCurrentLlvmFunctionIndex() == ROOT_FUNC_IDX)
    {
        addrValue = getLlvmFunctionInfoForIndex(ROOT_FUNC_IDX).Allocas[lclNum];
    }
    else
    {
        addrValue = getOrCreateAllocaForLocalInFunclet(lclNum);
    }

    assert(!IsUninitialized(addrValue) && (addrValue != nullptr));
    return addrValue;
}

//------------------------------------------------------------------------
// getOrCreateAllocaForLocalInFunclet: Get an address for a funclet local.
//
// For a local to be (locally) live on the LLVM frame in a funclet, it has
// to be tracked and have its address taken (but not exposed!), or be one
// of locals lowering adds after shadow frame layout. Such locals are rare,
// and it is not cheap to indentify their set precisely before the code has
// been generated. We therefore materialize them in funclet prologs lazily.
//
// Arguments:
//    lclNum - The local for which to get the allocated home
//
// Return Value:
//    Address on the LLVM frame "lclNum" has in the current funclet.
//
Value* Llvm::getOrCreateAllocaForLocalInFunclet(unsigned lclNum)
{
    LclVarDsc* varDsc = _compiler->lvaGetDesc(lclNum);
    unsigned funcIdx = getCurrentLlvmFunctionIndex();

    // Untracked locals in functions with funclets live on the shadow frame, except if they're temporaries
    // created by lowering, known to only be live inside the funclet.
    assert(varDsc->lvTracked || varDsc->lvIsTemp);
    assert(!varDsc->lvTracked ||
           !VarSetOps::IsMember(_compiler, getFirstBlockForFunction(funcIdx)->bbLiveIn, varDsc->lvVarIndex));
    assert(funcIdx != ROOT_FUNC_IDX); // The root's prolog is generated eagerly.

    FunctionInfo& funcInfo = getLlvmFunctionInfoForIndex(funcIdx);
    AllocaMap* allocaMap = funcInfo.AllocaMap;
    if (allocaMap == nullptr)
    {
        allocaMap = new (_compiler->getAllocator(CMK_Codegen)) AllocaMap(_compiler->getAllocator(CMK_Codegen));
        funcInfo.AllocaMap = allocaMap;
    }

    llvm::AllocaInst* allocaInst;
    if (!allocaMap->Lookup(lclNum, &allocaInst))
    {
        InsertPoint ambientIp = _builder.saveIP();

        _builder.restoreIP(getOrCreateEarlyPrologForFunction(funcIdx));
        allocaInst = createLocalAlloca(varDsc, getLlvmTypeForLclVar(varDsc));
        allocaMap->Set(lclNum, allocaInst);

        _builder.restoreIP(ambientIp);
    }

    return allocaInst;
}

bool Llvm::IsLlvmIntrinsic(NamedIntrinsic intrinsicName) const
{
    return getLlvmIntrinsic(intrinsicName) != llvm::Intrinsic::not_intrinsic;
}

llvm::Intrinsic::ID Llvm::getLlvmIntrinsic(NamedIntrinsic intrinsicName) const
{
    switch (intrinsicName)
    {
        case NI_System_Math_Abs:
            return llvm::Intrinsic::fabs;
        case NI_System_Math_Acos:
            return llvm::Intrinsic::acos;
        case NI_System_Math_Asin:
            return llvm::Intrinsic::asin;
        case NI_System_Math_Atan:
            return llvm::Intrinsic::atan;
        case NI_System_Math_Atan2:
            return llvm::Intrinsic::atan2;
        case NI_System_Math_Ceiling:
            return llvm::Intrinsic::ceil;
        case NI_System_Math_Cos:
            return llvm::Intrinsic::cos;
        case NI_System_Math_Cosh:
            return llvm::Intrinsic::cosh;
        case NI_System_Math_Exp:
            return llvm::Intrinsic::exp;
        case NI_System_Math_Floor:
            return llvm::Intrinsic::floor;
        case NI_System_Math_Log:
            return llvm::Intrinsic::log;
        case NI_System_Math_Log2:
            return llvm::Intrinsic::log2;
        case NI_System_Math_Log10:
            return llvm::Intrinsic::log10;
        case NI_System_Math_Max:
            return llvm::Intrinsic::maximum;
        case NI_System_Math_Min:
            return llvm::Intrinsic::minimum;
        case NI_System_Math_Pow:
            return llvm::Intrinsic::pow;
        case NI_System_Math_Round:
            return llvm::Intrinsic::roundeven;
        case NI_System_Math_Sin:
            return llvm::Intrinsic::sin;
        case NI_System_Math_Sinh:
            return llvm::Intrinsic::sinh;
        case NI_System_Math_Sqrt:
            return llvm::Intrinsic::sqrt;
        case NI_System_Math_Tan:
            return llvm::Intrinsic::tan;
        case NI_System_Math_Tanh:
            return llvm::Intrinsic::tanh;
        case NI_System_Math_Truncate:
            return llvm::Intrinsic::trunc;
        case NI_PRIMITIVE_LeadingZeroCount:
            return llvm::Intrinsic::ctlz;
        case NI_PRIMITIVE_PopCount:
            return llvm::Intrinsic::ctpop;
        case NI_PRIMITIVE_TrailingZeroCount:
            return llvm::Intrinsic::cttz;
        default:
            return llvm::Intrinsic::not_intrinsic;
    }
}

void Llvm::displayValue(Value* value)
{
    // TODO-LLVM: support JitStdOutFile here.
    value->print(llvm::outs());
    printf("\n");
}

void Llvm::displayValue(llvm::DbgRecord* record)
{
    record->print(llvm::outs());
    printf("\n");
}

#ifdef DEBUG
void Llvm::verifyFactsCollectedAboutCalls(CallSiteFacts callSiteFacts)
{
    if ((callSiteFacts & CSF_FUNCLET) != 0)
    {
        // Funclets inherit their properties from the handlers they represent, which are hard to query and not useful
        // to validate since they don't represent "new" code.
        return;
    }

    // We may introduce violations in dead EH code that we don't prune both because it's difficult to eliminate dead EH,
    // and because we simply don't compute reachability for some of these things (e. g. faults that will never unwind).
    if (getCurrentHandlerIndex() != EHblkDsc::NO_ENCLOSING_INDEX)
    {
        // TODO-LLVM: fix this in a better way... we're losing a lot of coverage here.
        return;
    }

    if ((callSiteFacts & CSF_NO_VIRTUAL_UNWIND) == 0)
    {
        assert(m_anyVirtuallyUnwindableCalleesViaLowering != BooleanFact::False);
    }
}
#endif
