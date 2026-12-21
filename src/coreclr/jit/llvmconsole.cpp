// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// This translation unit uses LLVM directly, without the JIT precompiled header.
#include "llvmconsole.h"

#ifdef FEATURE_LLVM_CONSOLE_OBJECTS
// LLVM headers trigger these MSVC warnings, as in llvm.h.
#pragma warning(push)
#pragma warning(disable : 4005)
#pragma warning(disable : 4146)
#pragma warning(disable : 4242)
#pragma warning(disable : 4244)
#pragma warning(disable : 4267)
#pragma warning(disable : 4459)
#pragma warning(disable : 4702)
#include "llvmppc.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/PassInfo.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#pragma warning(pop)
#include <mutex>

// TODO-LLVM: sends variable-sized moves to libc memmove; remove once the ARM SDKs implement __aeabi_memmove
// with word copies. See issue #460.
// Some ARM SDKs implement __aeabi_memmove as a byte loop. Once LLVM has
// optimized small constant copies, send variable-sized moves to libc.
static void UseLibcMemmove(llvm::Module& module)
{
    using namespace llvm;
    auto* ptr = PointerType::getUnqual(module.getContext());
    auto* size = Type::getInt32Ty(module.getContext());
    auto* move = Intrinsic::getDeclarationIfExists(&module, Intrinsic::memmove, {ptr, ptr, size});
    if (!move)
        return;

    for (auto* user : make_early_inc_range(move->users()))
    {
        auto* call = dyn_cast<MemMoveInst>(user);
        if (!call || call->isVolatile() || isa<ConstantInt>(call->getLength()))
            continue;
        auto libc = module.getOrInsertFunction("memmove", ptr, ptr, ptr, size);
        IRBuilder<> builder(call);
        auto* replacement = builder.CreateCall(libc, {call->getRawDest(), call->getRawSource(), call->getLength()});
        replacement->addFnAttr(Attribute::NoBuiltin);
        call->eraseFromParent();
    }
}

// ARM11 lowers each unaligned word load to four byte loads and three ORs.
// Keep the original path for arbitrary spans, but compare aligned words
// directly in loops. Only duplicate adjacent, single-use, simple loads.
static void SpecializeWordComparisons(llvm::Module& module, llvm::FunctionAnalysisManager& functions, bool includeMinSize)
{
    using namespace llvm;
    SmallVector<ICmpInst*> comparisons;
    for (auto& function : module)
    {
        if (function.isDeclaration() || (!includeMinSize && function.hasMinSize()) || function.hasOptNone())
            continue;
        auto& loops = functions.getResult<LoopAnalysis>(function);
        for (auto& block : function)
        {
            if (!loops.getLoopFor(&block))
                continue;
            auto* branch = dyn_cast<BranchInst>(block.getTerminator());
            if (!branch || !branch->isConditional())
                continue;
            auto* cmp = dyn_cast<ICmpInst>(branch->getCondition());
            if (!cmp || !cmp->isEquality() || cmp->getNextNode() != branch || !cmp->hasOneUse())
                continue;
            auto* a = dyn_cast<LoadInst>(cmp->getOperand(0));
            auto* b = dyn_cast<LoadInst>(cmp->getOperand(1));
            if (a && b && a->getType()->isIntegerTy(32) && a->getNextNode() == b && b->getNextNode() == cmp &&
                a->isSimple() && b->isSimple() && a->hasOneUse() && b->hasOneUse() &&
                a->getPointerAddressSpace() == 0 && b->getPointerAddressSpace() == 0 &&
                a->getAlign() < Align(4) && b->getAlign() < Align(4))
                comparisons.push_back(cmp);
        }
    }

    for (auto* cmp : comparisons)
    {
        auto* a = cast<LoadInst>(cmp->getOperand(0));
        auto* b = cast<LoadInst>(cmp->getOperand(1));
        Value* x = a->getPointerOperand();
        Value* y = b->getPointerOperand();
        IRBuilder<> builder(a);
        auto* word = builder.getInt32Ty();
        auto* bits = builder.CreateOr(builder.CreatePtrToInt(x, word), builder.CreatePtrToInt(y, word));
        auto* aligned = builder.CreateIsNull(builder.CreateAnd(bits, 3));
        auto* entry = a->getParent();
        auto* slow = entry->splitBasicBlock(a);
        auto* join = slow->splitBasicBlock(cmp);
        auto* fast = BasicBlock::Create(module.getContext(), "aligned", entry->getParent(), slow);
        entry->getTerminator()->eraseFromParent();
        builder.SetInsertPoint(entry);
        builder.CreateCondBr(aligned, fast, slow);
        builder.SetInsertPoint(fast);
        auto* left = builder.CreateAlignedLoad(word, x, Align(4));
        auto* right = builder.CreateAlignedLoad(word, y, Align(4));
        builder.CreateBr(join);
        builder.SetInsertPoint(cmp);
        auto merge = [&](LoadInst* original, LoadInst* alignedLoad) {
            auto* phi = builder.CreatePHI(word, 2);
            phi->addIncoming(original, slow);
            phi->addIncoming(alignedLoad, fast);
            return phi;
        };
        cmp->setOperand(0, merge(a, left));
        cmp->setOperand(1, merge(b, right));
    }
}

// Local-exec TLS on 3DS needs a thread-pointer call, an offset literal and
// an indexed load. Share that sequence in size-optimized methods, leaving
// every bounds check and every per-thread read at its original site.
static void OutlineShadowLimit(llvm::Module& module)
{
    using namespace llvm;
    auto* limit = module.getGlobalVariable("RhpShadowStackLimit");
    if (!limit || !limit->isThreadLocal())
        return;
    SmallVector<LoadInst*> loads;
    for (auto* u : limit->users())
    {
        auto* load = dyn_cast<LoadInst>(u);
        if (load && load->isSimple() && load->getType() == limit->getValueType() &&
            load->getFunction()->hasMinSize())
            loads.push_back(load);
    }
    if (loads.size() < 4)
        return;
    auto* helper = Function::Create(FunctionType::get(limit->getValueType(), false),
                                    GlobalValue::InternalLinkage, "read_shadow_limit", module);
    helper->addFnAttr(Attribute::NoInline);
    helper->setDoesNotThrow();
    IRBuilder<> b(BasicBlock::Create(module.getContext(), "entry", helper));
    b.CreateRet(b.CreateLoad(limit->getValueType(), limit));
    for (auto* load : loads)
    {
        load->replaceAllUsesWith(IRBuilder<>(load).CreateCall(helper));
        load->eraseFromParent();
    }
}

// Thumb-1 on ARM11 lacks the ARM DSP, exclusive and VFP instructions.
// Decide after inlining so a Thumb caller cannot acquire an ARM-only intrinsic.
// Keep aggregate arguments in ARM mode too, since they can contain FP lanes.
static bool CanUseHorizonThumb(const llvm::Function& function)
{
    if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::Hot) ||
        function.hasFnAttribute(llvm::Attribute::OptimizeNone) || function.isVarArg())
        return false;

    auto needsArm = [](llvm::Type* type) {
        return type->isFloatingPointTy() || type->isVectorTy() || type->isAggregateType();
    };
    if (needsArm(function.getReturnType()))
        return false;
    for (const auto& arg : function.args())
    {
        if (needsArm(arg.getType()))
            return false;
    }

    for (const auto& block : function)
    {
        for (const auto& inst : block)
        {
            if (inst.isAtomic() || needsArm(inst.getType()))
                return false;
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst))
            {
                auto* callee = call->getCalledFunction();
                if (call->isInlineAsm() || (callee && callee->getName().starts_with("llvm.arm.")))
                    return false;
            }
            for (const auto& operand : inst.operands())
            {
                if (needsArm(operand->getType()))
                    return false;
            }
        }
    }
    return true;
}

// TODO-LLVM: aligns Thumb calls for 3dsxtool; remove once 3dsxtool accepts relocations at halfword offsets.
// See issue #460.
// 3DSX represents relocations at word offsets, even for direct calls that
// the linker has already resolved. Give each Thumb BL a word-aligned block
// before LLVM lays out constant islands and fixes branch displacements.
class AlignThumbCalls final : public llvm::MachineFunctionPass
{
    static inline char ID;

public:
    AlignThumbCalls() : MachineFunctionPass(ID) {}
    llvm::StringRef getPassName() const override { return "Align 3DS Thumb calls"; }

    bool runOnMachineFunction(llvm::MachineFunction& function) override
    {
        if (!function.getSubtarget().checkFeatures("+thumb-mode"))
            return false;

        llvm::SmallVector<llvm::MachineInstr*> calls;
        for (auto& block : function)
        {
            for (auto& inst : block)
            {
                if (inst.isCall() && llvm::any_of(inst.operands(), [](const llvm::MachineOperand& operand) {
                        return operand.isGlobal() || operand.isSymbol();
                    }))
                    calls.push_back(&inst);
            }
        }

        if (calls.empty())
            return false;

        function.ensureAlignment(llvm::Align(4));
        for (auto* call : calls)
        {
            auto* block = call->getParent();
            auto it = call->getIterator();
            if (it != block->instr_begin())
                block = block->splitAt(*std::prev(it));
            block->setAlignment(std::max(block->getAlignment(), llvm::Align(4)), 0);
        }
        return true;
    }
};

// ARM BLX can change instruction sets, but a predicated BL cannot. Keep the
// ARM backend's if-conversion for leaf functions only in mixed ARM/Thumb
// images. As in LLVM's ARM pass pipeline, exclude Thumb-1 functions.
class ConsoleCodegenPassManager final : public llvm::legacy::PassManager
{
    bool mixedArmThumb;
    const llvm::PassInfo* islands;
    bool aligned = false;

public:
    explicit ConsoleCodegenPassManager(bool mixed)
        : mixedArmThumb(mixed), islands(mixed ? llvm::Pass::lookupPassInfo(llvm::StringRef("arm-cp-islands")) : nullptr)
    {
    }

    bool hasThumbAlignment() const { return aligned; }

    void add(llvm::Pass* pass) override
    {
        if (islands && pass->getPassID() == islands->getTypeInfo())
        {
            llvm::legacy::PassManager::add(new AlignThumbCalls());
            aligned = true;
        }
        if (mixedArmThumb && pass->getPassID() == &llvm::IfConverterID)
        {
            delete pass;
            pass = llvm::createIfConverter([](const llvm::MachineFunction& function) {
                return !function.getFrameInfo().hasCalls() && !function.getSubtarget().checkFeatures("+thumb-mode");
            });
        }
        llvm::legacy::PassManager::add(pass);
    }
};

static void InitializeConsoleTargets()
{
#ifdef FEATURE_LLVM_CONSOLE_POWERPC
    LLVMInitializePowerPCTargetInfo();
    LLVMInitializePowerPCTarget();
    LLVMInitializePowerPCTargetMC();
    LLVMInitializePowerPCAsmPrinter();
    LLVMInitializePowerPCAsmParser();
    // TODO-LLVM: turns off PowerPC branch hints because the console SDK assemblers reject the hinted bclr
    // encodings; remove once the pinned devkitPPC accepts them. See issue #460.
    if (auto* option = llvm::cl::getRegisteredOptions().lookup("ppc-use-branch-hint"))
        option->addOccurrence(0, "ppc-use-branch-hint", "false");
#endif
#ifdef FEATURE_LLVM_CONSOLE_MIPS
    LLVMInitializeMipsTargetInfo();
    LLVMInitializeMipsTarget();
    LLVMInitializeMipsTargetMC();
    LLVMInitializeMipsAsmPrinter();
    // Allegrex has no TEQ. Managed code checks the divisor before DIV/DIVU,
    // just as the PSP sysroot builds with -mno-check-zero-division.
    if (auto* option = llvm::cl::getRegisteredOptions().lookup("mno-check-zero-division"))
        option->addOccurrence(0, "mno-check-zero-division", "true");
#endif
#ifdef FEATURE_LLVM_CONSOLE_ARM
    LLVMInitializeARMTargetInfo();
    LLVMInitializeARMTarget();
    LLVMInitializeARMTargetMC();
    LLVMInitializeARMAsmPrinter();
#endif
}
#endif

std::string EmitConsoleObject(llvm::Module& module, llvm::raw_pwrite_stream& output, bool optimizeSize,
                              bool ndsThumb, bool disableCrBits, bool horizonThumb, bool mergeFunctions,
                              bool movableCode)
{
#ifndef FEATURE_LLVM_CONSOLE_OBJECTS
    return "Native console output requires an LLVM32 JIT built with the requested target backend";
#else
    static std::once_flag initialized;
    std::call_once(initialized, InitializeConsoleTargets);

    const llvm::Triple& triple = module.getTargetTriple();
    ConsoleCpu profile = GetConsoleCpu(triple);
    llvm::TargetOptions options;
    options.FunctionSections = true;
    options.DataSections = true;
    options.EmulatedTLS = profile != ConsoleCpu::Arm11 && profile != ConsoleCpu::Arm9;
    options.UseInitArray = profile != ConsoleCpu::PowerPC750;
    options.FloatABIType = llvm::FloatABI::Hard;
    const char* cpu;
    const char* features;
    switch (profile)
    {
        case ConsoleCpu::PowerPC750:
            cpu = "750";
            // TODO-LLVM: LlvmPpcDisableCrBits avoids CR bits because Cemu stalls on the condition-register
            // sequence in HasWaitersToWake; remove once Cemu runs it. See issue #460.
            features = disableCrBits ? "+hard-float,-crbits" : "+hard-float";
            break;
        case ConsoleCpu::Allegrex:
            cpu = "mips2";
            features = "+single-float,-fp64,+noabicalls";
            options.MCOptions.ABIName = "o32";
            break;
        case ConsoleCpu::Arm9:
            cpu = "arm946e-s";
            features = ndsThumb ? "+thumb-mode,+soft-float,+strict-align,-neon" : "+soft-float,+strict-align,-neon";
            options.FloatABIType = llvm::FloatABI::Soft;
            break;
        case ConsoleCpu::Arm11:
            cpu = "mpcore";
            features = "+vfp2,+strict-align,-neon";
            break;
        case ConsoleCpu::CortexA9:
            cpu = "cortex-a9";
            features = "+thumb-mode,+neon";
            break;
        default:
            return "Unsupported console triple: " + triple.str();
    }

    std::string error;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target)
        return error;

    // TargetMachine and the analyses hold mutable state. Each module is emitted
    // independently and may run concurrently with the other partitions.
    std::unique_ptr<llvm::TargetMachine> machine(
        target->createTargetMachine(triple, cpu, features, options, llvm::Reloc::Static));
    if (!machine || machine->createDataLayout() != module.getDataLayout())
        return "Incompatible console data layout for " + triple.str();

    // NAOT-LLVM: DS and 3DS link the runtime and managed objects into a
    // single static executable. Use a link-time TLS offset instead of a GOT
    // lookup. The other console targets use emulated TLS.
    if (!options.EmulatedTLS)
    {
        for (auto& global : module.globals())
        {
            if (global.isThreadLocal())
                global.setThreadLocalMode(llvm::GlobalVariable::LocalExecTLSModel);
        }
    }

    // NAOT-LLVM: fgCreateGCPoll marks the trap flag volatile to keep it in
    // the loop. Like ThreadStore::IsTrapThreadsRequested, this probe does
    // not publish data. The slow path still calls RhpGcPoll. Keep the load
    // volatile and naturally aligned. ARM9 lacks native LLVM atomics, so
    // even a monotonic load there would call __atomic_load_4.
    if (auto* trap = module.getGlobalVariable("RhpTrapThreads"))
    {
        for (auto* user : trap->users())
        {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
            if (load && load->isVolatile() && load->getOrdering() == llvm::AtomicOrdering::Acquire &&
                load->getType()->isIntegerTy(32) && load->getAlign() >= llvm::Align(4))
            {
                load->setOrdering(profile == ConsoleCpu::Arm9 ? llvm::AtomicOrdering::NotAtomic
                                                             : llvm::AtomicOrdering::Monotonic);
            }
        }
    }

    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager sccs;
    llvm::ModuleAnalysisManager modules;
    llvm::PipelineTuningOptions tuning;
    if (mergeFunctions)
        tuning.MergeFunctions = true;
    llvm::PassBuilder builder(machine.get(), tuning);
    builder.registerModuleAnalyses(modules);
    builder.registerCGSCCAnalyses(sccs);
    builder.registerFunctionAnalyses(functions);
    builder.registerLoopAnalyses(loops);
    builder.crossRegisterProxies(loops, functions, sccs, modules);
    // The pipeline controls IR transforms. The backend also consults each
    // function's size attributes for instruction selection and outlining.
    if (optimizeSize || (profile == ConsoleCpu::Arm9 && ndsThumb))
    {
        for (auto& function : module)
        {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone))
                continue;

            // A switch table can hold addresses inside its function. The code
            // overlay packer must be able to move a body between cache slots.
            if (movableCode)
                function.addFnAttr("no-jump-tables", "true");

            if (function.hasFnAttribute(llvm::Attribute::Hot))
            {
                // Thumb-1 has few registers. Allow ARM instructions in explicitly
                // hot ARM9 methods, keeping the soft-float ABI and strict alignment.
                if (profile == ConsoleCpu::Arm9 && ndsThumb)
                    function.addFnAttr("target-features", "-thumb-mode,+soft-float,+strict-align,-neon");
                continue;
            }

            if (optimizeSize)
            {
                function.addFnAttr(llvm::Attribute::OptimizeForSize);
                function.addFnAttr(llvm::Attribute::MinSize);
            }
        }
    }
    auto level = optimizeSize ? llvm::OptimizationLevel::Oz : llvm::OptimizationLevel::O2;
    auto pipeline = builder.buildPerModuleDefaultPipeline(level);
    pipeline.run(module, modules);
    if (profile == ConsoleCpu::Arm11 || profile == ConsoleCpu::Arm9 || profile == ConsoleCpu::CortexA9)
        UseLibcMemmove(module);
    if (profile == ConsoleCpu::Arm11 && (!optimizeSize || horizonThumb))
        SpecializeWordComparisons(module, functions, horizonThumb);
    if (profile == ConsoleCpu::PowerPC750 && !optimizeSize)
        LowerPairedSingles(module);
    const bool mixedArmThumb = profile == ConsoleCpu::Arm11 && horizonThumb;
    if (mixedArmThumb)
    {
        OutlineShadowLimit(module);
        for (auto& function : module)
        {
            // TODO-LLVM: disables tail calls from ARM code for 3dsxtool; remove once 3dsxtool relocates
            // interworking veneers correctly. See issue #460.
            // ARM callers can use direct BLX, but a tail branch would need an
            // interworking veneer whose literal 3dsxtool locates incorrectly.
            if (CanUseHorizonThumb(function))
                function.addFnAttr("target-features", "+thumb-mode,+vfp2,+strict-align,-neon");
            else if (!function.isDeclaration())
                function.addFnAttr("disable-tail-calls", "true");
        }
    }
    if (llvm::verifyModule(module, &llvm::errs()))
        return "Invalid optimized console module: " + module.getName().str();

    ConsoleCodegenPassManager codegen(mixedArmThumb);
    if (machine->addPassesToEmitFile(codegen, output, nullptr, llvm::CodeGenFileType::ObjectFile))
        return "LLVM cannot emit an object for " + triple.str();
    if (mixedArmThumb && !codegen.hasThumbAlignment())
        return "Cannot align 3DS Thumb calls without the ARM constant island pass";
    codegen.run(module);
    return {};
#endif
}
