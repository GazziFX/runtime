// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/BuiltinGCs.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Statepoint.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Transforms/Scalar/RewriteStatepointsForGC.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include "llvm/IR/SafepointIRVerifier.h"
#include "llvm/Support/Program.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Dominators.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Signals.h"
#include <fstream>
#include <map>
#include <set>

using namespace llvm;

static ExitOnError check("ilc-statepoints: ");

[[noreturn]] static void fail(const Twine& why)
{
    errs() << "ilc-statepoints: " << why << "\n";
    exit(1);
}

#include "WinEH.h"

#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include "PhysicalLocals.h"

static StringRef shadowReason(Function& f, const PhysicalLocals& locals, bool probe = false)
{
    if (f.hasPersonalityFn() && !WinEH::supported(f))
        return "eh";
    for (Instruction& i : instructions(f))
    {
        // A raw address or integer does not identify a relocatable base.
        if (auto* cast = dyn_cast<CastInst>(&i))
        {
            if (isa<AddrSpaceCastInst, IntToPtrInst>(cast) && cast->getType()->getPointerAddressSpace() == 1 &&
                !locals.isLocalByref(cast, probe ? PhysicalLocals::frameBase(f) : nullptr))
                return "opaque";
            if (isa<PtrToIntInst>(cast) && cast->getSrcTy()->getPointerAddressSpace() == 1)
                return "opaque";
        }
        if (auto* allocation = dyn_cast<AllocaInst>(&i))
        {
            if (!allocation->isStaticAlloca())
                return "dynamic-alloca";
            // Win64 only guarantees 16-byte stack alignment. A wider
            // request realigns RSP at run time, even for a fixed alloca.
            if (allocation->getAlign() > Align(16))
                return "realign";
        }
        if (isa<CallBrInst>(i))
            return "callbr";
        if (auto* cb = dyn_cast<CallBase>(&i))
        {
            if (cb->isMustTailCall())
                return "musttail";
            if (cb->isInlineAsm() && !PhysicalLocals::isKeepAlive(*cb))
                return "asm";
        }
    }
    return {};
}


// The data modules are written before closed-world convention selection.
// Only stack trace addresses can still name a private direct definition.
// Fail rather than redirecting a vtable, callback or ordinary call.
static bool traceAddressOnly(Value* value, GlobalVariable* trace)
{
    if (value == trace)
        return true;
    if (value->use_empty())
        return false;
    for (auto* u : value->users())
        if (!isa<Constant>(u) || (isa<GlobalValue>(u) && u != trace) || !traceAddressOnly(u, trace))
            return false;
    return true;
}

static constexpr StringLiteral DirectPrefix = "__naot_direct_v3_";

static void prepareLeafAbi(Module& m, StringRef files, bool direct)
{
    auto& ctx = m.getContext();
    auto* tag = MDString::get(ctx, direct ? "/FAILIFMISMATCH:NativeAotLeafABI=v3" :
                                  files.empty() ? "/FAILIFMISMATCH:NativeAotLeafABI=shadow" :
                                                   "/FAILIFMISMATCH:NativeAotLeafABI=v1");
    m.getOrInsertNamedMetadata("llvm.linker.options")->addOperand(MDNode::get(ctx, {tag}));
    auto* trace = m.getGlobalVariable("_stacktrace_methodRVA_to_token_mapping", true);
    if (files.empty() || !trace)
        return;

    auto list = check(errorOrToExpected(MemoryBuffer::getFile(files)));
    StringRef lines = list->getBuffer();
    lines.consume_front("\xef\xbb\xbf");
    while (!lines.empty())
    {
        auto [path, rest] = lines.split('\n');
        lines = rest;
        path = path.trim();
        if (path.empty())
            continue;
        LLVMContext other;
        auto buffer = check(errorOrToExpected(MemoryBuffer::getFile(path)));
        auto code = check(getLazyBitcodeModule(buffer->getMemBufferRef(), other));
        for (auto& f : *code)
        {
            bool managed = direct && f.hasFnAttribute("dotnet.direct-abi");
            if (f.isDeclaration() || (!managed && !f.hasFnAttribute("dotnet.native-leaf")))
                continue;
            StringRef original = f.getName();
            if (!managed && !original.consume_front("__naot_leaf_v1_"))
                fail("unversioned native leaf");
            std::string symbol = managed ? (DirectPrefix + original).str() : f.getName().str();
            auto* old = m.getFunction(original);
            if (!old || old->use_empty())
                continue;
            if (!old->isDeclaration() || old->arg_size() != f.arg_size() + !managed ||
                !old->getArg(0)->getType()->isPointerTy() || !traceAddressOnly(old, trace) ||
                m.getNamedValue(symbol))
                fail("unexpected address of a direct target: " + original);
            auto* type = FunctionType::get(old->getReturnType(), old->getFunctionType()->params().drop_front(), false);
            auto* native = Function::Create(type, GlobalValue::ExternalLinkage, symbol, m);
            old->replaceAllUsesWith(native);
            old->eraseFromParent();
        }
    }
}

#include "DirectAbi.h"
#include "RegisterRoots.h"
#include "NativeFrames.h"
#include "CompactDispatch.h"
#include "DedupHomes.h"
#include "BulkBarriers.h"

// The importer can type a non-GC static base as a byref for stress.
// The helper's result is dead here and the base denotes image data.
// Keep the stress call and its unique flag, without fabricating a GC root.
static void normalizeStaticStress(Function& f)
{
    for (auto& i : instructions(f))
    {
        auto* call = dyn_cast<CallInst>(&i);
        if (!call || !call->use_empty() || call->arg_size() != 3 || !call->getCalledFunction() ||
            call->getCalledFunction()->getName() != "RhpGcStressOnce")
            continue;
        auto* cast = dyn_cast<AddrSpaceCastInst>(call->getArgOperand(1));
        if (!cast || !cast->hasOneUse() || cast->getSrcAddressSpace() || cast->getDestAddressSpace() != 1)
            continue;
        auto* base = dyn_cast<CallInst>(cast->getOperand(0));
        if (!base || !base->getCalledFunction() ||
            !base->getCalledFunction()->getName().starts_with("__GetNonGCStaticBase_"))
            continue;
        call->setArgOperand(1, Constant::getNullValue(cast->getType()));
        cast->eraseFromParent();
    }
}

static void lowerNativeAbi(StringRef input, StringRef output, unsigned copies = 0, unsigned bulk = 0,
                           bool transitive = false, bool compact = false)
{
    LLVMContext ctx;
    auto buffer = check(errorOrToExpected(MemoryBuffer::getFile(input)));
    auto module = check(parseBitcodeFile(buffer->getMemBufferRef(), ctx));
    const auto& triple = module->getTargetTriple();
    if (!triple.isOSWindows() || triple.getArch() != Triple::x86_64 || verifyModule(*module, &errs()))
        fail("expected verified Windows x64 bitcode");
    if (bulk || copies)
    {
        if (copies) compactNativeCopies(*module, copies);
        if (bulk) BulkBarriers::run(*module, bulk);
    }
    else
    {
        nativeAbi(*module, transitive);
        // Keep large plain copies intact before O2 can split them into field accesses.
        if (compact) compactNativeCopies(*module, 128);
    }
    if (verifyModule(*module, &errs()))
        fail("invalid early native ABI");
    std::error_code ec;
    raw_fd_ostream os(output, ec, sys::fs::OF_None);
    if (ec) fail(ec.message());
    WriteBitcodeToFile(*module, os);
}

// RS4GC can relocate a managed value and a freeze of the same value.
// The x64 backend drops the freeze and emits only one physical pair.
// Materialize the frozen value from the relocated base on the same path.
static void foldFrozenRelocates(Module& m)
{
    unsigned folded = 0;
    for (auto& f : m)
    {
        if (f.isDeclaration() || f.hasPersonalityFn()) continue;
        for (auto& bb : f)
        {
            for (auto& i : make_early_inc_range(bb))
            {
                auto* r = dyn_cast<GCRelocateInst>(&i);
                if (!r) continue;
                auto* frozen = dyn_cast<FreezeInst>(r->getDerivedPtr());
                if (!frozen || r->getBasePtr() != frozen->getOperand(0)) continue;
                auto* site = dyn_cast<GCStatepointInst>(r->getArgOperand(0));
                if (!site || site->getParent() != &bb) continue;
                GCRelocateInst* base = nullptr;
                for (auto* u : site->users())
                    if (auto* other = dyn_cast<GCRelocateInst>(u))
                        if (other->getParent() == &bb && other->getType() == r->getType() &&
                            other->getBasePtr() == r->getBasePtr() && other->getDerivedPtr() == r->getBasePtr())
                        {
                            base = other;
                            break;
                        }
                if (!base) continue;
                if (r->comesBefore(base)) base->moveBefore(r->getIterator());
                auto* value = new FreezeInst(base, "relocated.freeze", r->getIterator());
                r->replaceAllUsesWith(value);
                r->eraseFromParent();
                ++folded;
            }
        }
    }
    if (folded) errs() << "frozen-relocates=" << folded << "\n";
}

// RS4GC includes managed call operands even when the caller never uses
// the relocated value. The callee owns those arguments at its safepoints.
// Preserve every statepoint and its operands. Only drop unused scalar
// projections, never pinned transitions, EH, vector roots or derived pairs.
static void trimDeadArguments(Module& m)
{
    unsigned count = 0;
    for (auto& f : m)
    {
        if (f.isDeclaration() || !f.hasGC() || f.hasPersonalityFn() ||
            !f.hasFnAttribute("dotnet.win64-v4") || f.hasFnAttribute("dotnet.reverse-entry"))
            continue;
        for (auto& i : make_early_inc_range(instructions(f)))
        {
            auto* r = dyn_cast<GCRelocateInst>(&i);
            if (!r || !r->use_empty() || !r->getType()->isPointerTy() ||
                r->getBasePtrIndex() != r->getDerivedPtrIndex())
                continue;
            auto* site = dyn_cast<GCStatepointInst>(r->getArgOperand(0));
            if (!site || !isa<CallInst>(site) || site->getCallingConv() != CallingConv::Fast ||
                !site->getActualCalledFunction() || RegisterRoots::transition(site->getActualCalledFunction()->getName()) ||
                !llvm::is_contained(site->actual_args(), r->getDerivedPtr()))
                continue;
            bool shared = false;
            for (auto* u : site->users())
                if (auto* other = dyn_cast<GCRelocateInst>(u); other && other != r &&
                    (other->getBasePtrIndex() == r->getDerivedPtrIndex() ||
                     other->getDerivedPtrIndex() == r->getDerivedPtrIndex()))
                    shared = true;
            if (shared) continue;
            r->eraseFromParent();
            ++count;
        }
    }
    errs() << "dead-argument-roots=" << count << "\n";
}

static void rewrite(StringRef input, StringRef output, StringRef manifest = {}, bool automatic = false,
                    StringRef leafModules = {}, bool direct = false, bool native = false, bool finalModule = false,
                    bool coldNull = false, unsigned shared = 0, bool joinHomes = false, bool dedup = false,
                    bool reuse = false, bool shortZero = false, StringRef leafList = {},
                    bool entryToken = false, bool noGC = false, bool compact = false, bool registers = false,
                    bool deferTokens = false, bool trimArguments = false, bool compactDispatch = false)
{
    LLVMContext ctx;
    auto buffer = check(errorOrToExpected(MemoryBuffer::getFile(input)));
    auto module = check(parseBitcodeFile(buffer->getMemBufferRef(), ctx));
    Module& m = *module;
    const auto& triple = m.getTargetTriple();
    if (!triple.isOSWindows() || triple.getArch() != Triple::x86_64 || verifyModule(m, &errs()))
        fail("expected verified Windows x64 bitcode");

    if (finalModule)
    {
        // Only a v4 module before root selection can enter the final pass.
        // In particular, do not process an old statepoint module twice.
        if (m.getNamedValue("RhpLlvmNativeFramesV4") || m.getNamedValue("RhpShadowStackLimit"))
            fail("expected v4 bitcode before GC rewriting");
        for (auto& f : m)
            if (!f.isDeclaration() && f.hasGC() && f.getGC() == "coreclr" &&
                !f.hasFnAttribute("dotnet.win64-v4") && !f.hasFnAttribute("dotnet.reverse-entry") &&
                !f.hasFnAttribute("dotnet.parent-context"))
                fail("missing v4 lowering in " + f.getName());
    }
    if (compactDispatch) CompactDispatch::run(m);
    if (native) restoreFrameBases(m);
    if (native)
        m.getOrInsertNamedMetadata("llvm.linker.options")->addOperand(
            MDNode::get(ctx, {MDString::get(ctx, "/FAILIFMISMATCH:NativeAotLeafABI=v4")}));
    else if (automatic)
        prepareLeafAbi(m, leafModules, direct);
    linkAllBuiltinGCs();
    LoopAnalysisManager loops;
    FunctionAnalysisManager functions;
    CGSCCAnalysisManager scc;
    ModuleAnalysisManager modules;
    PassInstrumentationCallbacks callbacks;
    bool tracePass = sys::Process::GetEnv("ILC_TRACE_GC_PASSES").has_value();
    if (tracePass)
        callbacks.registerBeforeAnalysisCallback([](StringRef name, Any unit) {
            if (auto* f = any_cast<const Function*>(&unit))
                errs() << name << " " << (*f)->getName() << "\n";
        });
    PassBuilder builder(nullptr, PipelineTuningOptions(), std::nullopt, &callbacks);
    builder.registerLoopAnalyses(loops);
    builder.registerFunctionAnalyses(functions);
    builder.registerCGSCCAnalyses(scc);
    builder.registerModuleAnalyses(modules);
    builder.crossRegisterProxies(loops, functions, scc, modules);

    std::map<uint64_t, std::string> required;
    std::map<std::string, unsigned> skipped;
    unsigned included = 0;
    PhysicalLocals locals(manifest, automatic);
    if (finalModule && registers)
        errs() << "isolated-tls-byrefs=" << locals.isolateTlsByrefs(m) << "\n";
    if (native)
        for (auto& f : m)
            if (!f.isDeclaration())
                materializeNativeAddresses(f);
    WinEH seh;
    uint64_t id = 1;
    for (Function& f : m)
    {
        if (f.isDeclaration() || !f.hasGC() || f.getGC() != "coreclr")
            continue;
        auto& tli = functions.getResult<TargetLibraryAnalysis>(f);
        if (direct || native)
            normalizeStaticStress(f);
        if (automatic)
        {
            unsigned count;
            if (locals.candidate(&f, count) && shadowReason(f, locals, true).empty())
            {
                for (auto& i : instructions(f))
                {
                    auto* call = dyn_cast<CallBase>(&i);
                    if (call && !callsGCLeafFunction(call, tli))
                    {
                        locals.prepare(f);
                        break;
                    }
                }
            }
        }
        else
            locals.prepare(f);
        if ((direct || native) && m.getFunction("GC_Collect"))
            locals.protectCollectionByrefs(f);
        StringRef why = shadowReason(f, locals);
        if ((direct || native) && why == "opaque")
            PhysicalLocals::mapPinnedCalls(f, native);
        if (!why.empty())
        {
            if (locals.requested.count(f.getName().str()) || locals.homes.count(&f))
                fail("unsupported physical frame " + f.getName() + ": " + why);
            ++skipped[why.str()];
            f.addFnAttr("dotnet.shadow-only", why);
            f.clearGC();
            continue;
        }
        ++included;
    }
    // Prove local homes while the store is still a single non-escaping
    // use. The expanded code only compares addresses and updates GC tables.
    // No collecting call is allowed in this fragment.
    if (native) expandNativeBarriers(m, shared);
    locals.protectByrefs();
    // Never let an unprotected stack-to-managed cast reach RS4GC.
    for (auto& f : m)
        if (f.hasGC() && f.getGC() == "coreclr")
            for (auto& i : instructions(f))
                if (auto* cast = dyn_cast<AddrSpaceCastInst>(&i))
                    if (cast->getDestAddressSpace() == 1)
                        fail("unprotected address space cast in " + f.getName());
    Function* coldInit = nullptr;
    if (direct || native)
    {
        functions.clear();
        if (native)
            coldInit = nativeFrames(m, locals, coldNull, joinHomes, shortZero, entryToken, noGC, compact, registers, deferTokens);
        else
            lowerDirectAbi(m, locals);
    }
    for (Function& f : m)
    {
        if (f.isDeclaration() || !f.hasGC() || f.getGC() != "coreclr")
            continue;
        auto& tli = functions.getResult<TargetLibraryAnalysis>(f);
        if (f.hasPersonalityFn())
            seh.prepare(f);
        for (Instruction& i : instructions(f))
        {
            auto* call = dyn_cast<CallBase>(&i);
            if (!call || callsGCLeafFunction(call, tli))
                continue;
            call->addFnAttr(Attribute::get(ctx, "statepoint-id", std::to_string(id)));
            required.emplace(id++, f.getName().str());
        }
    }
    if (tracePass) errs() << "Verifying input\n";
    if (verifyModule(m, &errs()))
        fail("invalid WinEH analysis graph");
    ModulePassManager passes;
    passes.addPass(RewriteStatepointsForGC());
    passes.addPass(createModuleToFunctionPassAdaptor(SafepointIRVerifierPass()));
    if (tracePass)
    {
        functions.clear();
        errs() << "Rewriting statepoints\n";
    }
    passes.run(m, modules);
    if (compact)
    {
        if (trimArguments) trimDeadArguments(m);
        foldFrozenRelocates(m);
        ModulePassManager verify;
        verify.addPass(createModuleToFunctionPassAdaptor(SafepointIRVerifierPass()));
        verify.run(m, modules);
    }
    if (direct)
        trimAdapterRoots(m);
    if (tracePass) errs() << "Describing physical locals\n";
    if (dedup || reuse)
        TypedHomes{dedup, reuse}.run(m, locals);
    locals.describe();
    if (native) restoreNativeAllocations(m);
    if (verifyModule(m, &errs()))
        fail("invalid rewritten IR");
    if (!seh.edges.empty())
    {
        if (sys::Process::GetEnv("ILC_DUMP_EH_STATEPOINTS"))
        {
            std::error_code ec;
            raw_fd_ostream os((output + ".eh").str(), ec, sys::fs::OF_None);
            if (ec)
                fail(ec.message());
            WriteBitcodeToFile(m, os);
            os.close();
            if (os.has_error())
                fail("cannot write WinEH statepoints");
        }
        if (tracePass) errs() << "Restoring WinEH\n";
        seh.restore();
        // WinEHPrepare deletes unused projections, including those on ordinary
        // calls within a protected function. Keep the IR and COFF census equal.
        for (auto& f : m)
        {
            if (!f.hasPersonalityFn())
                continue;
            SmallVector<WeakTrackingVH, 16> unused;
            for (auto& i : instructions(f))
                if (i.use_empty() && isa<GCRelocateInst, GetElementPtrInst, PHINode, SelectInst, CastInst>(i)
                    && isInstructionTriviallyDead(&i))
                    unused.emplace_back(&i);
            RecursivelyDeleteTriviallyDeadInstructions(unused);
        }
        if (verifyModule(m, &errs()))
            fail("invalid restored WinEH graph");
        ModulePassManager verify;
        verify.addPass(createModuleToFunctionPassAdaptor(SafepointIRVerifierPass()));
        verify.run(m, modules);
    }
    unsigned relocates = 0;
    unsigned sites = 0;
    for (Function& f : m)
    {
        for (Instruction& i : instructions(f))
        {
            if (auto* sp = dyn_cast<GCStatepointInst>(&i))
            {
                auto where = required.find(sp->getID());
                if (where == required.end() || where->second != f.getName())
                    fail("unexpected statepoint in " + f.getName());
                required.erase(where);
                ++sites;
            }
            if (isa<GCRelocateInst>(i))
                ++relocates;
        }
    }
    if (!required.empty())
        fail("missing rewrite in " + required.begin()->second);
    if (coldNull)
    {
        unsigned count = 0;
        if (coldInit)
            for (auto* user : coldInit->users())
            {
                auto* call = cast<CallInst>(user);
                auto* site = dyn_cast_or_null<GCStatepointInst>(call->getNextNode());
                if (!site || !site->getActualCalledFunction() || !call->getFunction()->hasFnAttribute("dotnet.cold-null-frame") ||
                    site->getActualCalledFunction()->getName() != "S_P_CoreLib_Internal_Runtime_CompilerHelpers_ThrowHelpers__ThrowNullReferenceException")
                    fail("missing cold null statepoint in " + call->getFunction()->getName());
                ++count;
            }
        errs() << "cold-null-frames=" << count << "\n";
    }
    if (direct)
        emitNativeBoundaries(m);
    if (native)
    {
        for (auto& f : m)
            if (!f.isDeclaration()) verifyNativeAddresses(f);
        if (!leafList.empty()) trimLeafFrames(m, leafList);
        emitNativeRootLayouts(m);
        // Tune instruction selection and alignment only. Changing the earlier IR
        // pipeline can move integer representations of managed addresses across GC.
        if (compact)
            for (auto& f : m)
                if (!f.isDeclaration() && f.hasFnAttribute("dotnet.win64-v4") &&
                    !f.hasFnAttribute(Attribute::OptimizeNone) && !f.hasFnAttribute(Attribute::Hot))
                    f.addFnAttr(Attribute::OptimizeForSize);
    }
    if (registers)
    {
        if (deferTokens)
            m.getOrInsertNamedMetadata("llvm.linker.options")->addOperand(
                MDNode::get(ctx, {MDString::get(ctx, "/include:RhpLlvmDeferredTokensV1")}));
        RegisterRoots::protectTransitions(m);
        if (verifyModule(m, &errs())) fail("invalid Win64 register transition");
        m.getOrInsertNamedMetadata("dotnet.register.roots")->addOperand(MDNode::get(ctx, {}));
        m.getOrInsertNamedMetadata("llvm.linker.options")->addOperand(
            MDNode::get(ctx, {MDString::get(ctx, "/include:RhpLlvmRegisterRootsV2")}));
    }
    errs() << input << " eligible=" << included << " sites=" << sites << " relocates=" << relocates;
    if (automatic)
        errs() << " auto-frames=" << locals.selected;
    if (joinHomes)
        errs() << " joined-frames=" << locals.joined << " joined-words=" << locals.joinedWords;
    errs() << " invoke=" << seh.edges.size() << " eh-relocated=" << seh.spills;
    for (auto& it : skipped)
        errs() << " shadow-" << it.first << "=" << it.second;
    errs() << "\n";
    std::error_code ec;
    raw_fd_ostream os(output, ec, sys::fs::OF_None);
    if (ec)
        fail(ec.message());
    WriteBitcodeToFile(m, os);
    os.close();
    if (os.has_error())
        fail("cannot write rewritten module");
}

#include "ValidateStackMaps.h"
#include "CompactTokens.h"

static Sites readSites(StringRef bitcode, std::set<std::string>* shared = nullptr, CompactTokens* tokens = nullptr)
{
    LLVMContext ctx;
    auto buffer = check(errorOrToExpected(MemoryBuffer::getFile(bitcode)));
    auto m = check(parseBitcodeFile(buffer->getMemBufferRef(), ctx));
    if (shared)
    {
        for (auto& f : *m)
        {
            if (tokens && (f.hasFnAttribute("dotnet.dedup-from") || f.hasFnAttribute("dotnet.shared-from")))
                tokens->request(f);
            for (auto& i : instructions(f))
            {
                auto* store = dyn_cast<StoreInst>(&i);
                auto* expr = store ? dyn_cast<ConstantExpr>(store->getValueOperand()) : nullptr;
                if (!expr || expr->getOpcode() != Instruction::PtrToInt)
                    continue;
                auto* token = dyn_cast<GlobalVariable>(expr->getOperand(0));
                if (!token)
                    continue;
                StringRef owner = token->getName();
                StringRef actual = f.getName();
                actual.consume_front(DirectPrefix);
                if (owner.consume_front("__unwind_info_") && owner != actual)
                    shared->insert(owner.str());
            }
        }
    }
    // Verify saved v4 bitcode as well, including objects from older drivers.
    if (m->getNamedValue("RhpLlvmNativeFramesV4"))
        for (auto& f : *m)
            if (!f.isDeclaration()) verifyNativeAddresses(f);
    auto sites = expectedSites(*m);
    sites.registers = m->getNamedMetadata("dotnet.register.roots") != nullptr;
    return sites;
}

// A local COFF label is an ADDR32NB relocation to the section symbol
// plus the record offset. Repoint the offsets and shorten only .llvmlt.
// Both the raw and compact GC pipelines consume the same fixed object.
static void internNativeLayouts(StringRef object)
{
    Image obj(object, false);
    if (!obj.sections.count(".llvmdx") && !obj.sections.count(".llvmlt"))
        return;
    auto layouts = obj.bytes(".llvmlt");
    auto index = obj.bytes(".llvmdx").data.str();
    auto section = obj.sections.at(".llvmlt");
    auto* lut = obj.coff->getCOFFSection(section);
    auto* table = obj.coff->getCOFFSection(obj.sections.at(".llvmdx"));
    if (lut->NumberOfRelocations || index.size() % 8)
        fail("invalid native layout sections");
    std::map<StringRef, uint32_t> ids;
    std::string packed;
    size_t cursor = 0, relocations = 0;
    for (auto r : obj.sections.at(".llvmdx").relocations())
    {
        auto sym = r.getSymbol();
        if (sym == obj.coff->symbol_end() || r.getType() != COFF::IMAGE_REL_AMD64_ADDR32NB ||
            r.getOffset() != relocations++ * 4 ||
            (r.getOffset() % 8 && (check(sym->getName()) != ".llvmlt" || check(sym->getValue()) != 0)))
            fail("unexpected native index relocation");
    }
    if (relocations * 4 != index.size())
        fail("missing native index relocation");
    for (size_t i = 4; i < index.size(); i += 8)
    {
        uint32_t pos = support::endian::read32le(index.data() + i);
        auto words = layouts.u32(pos) & 0x3fffffffu;
        if (pos != cursor || words > (1u << 21))
            fail("invalid native layout offset");
        size_t length = 16 + 4 * ((words + 15) / 16);
        layouts.need(pos, length);
        auto record = layouts.data.substr(pos, length);
        auto [it, added] = ids.emplace(record, uint32_t(packed.size()));
        if (added)
            packed.append(record.data(), record.size());
        support::endian::write32le(index.data() + i, it->second);
        cursor += length;
    }
    if (cursor != layouts.data.size())
        fail("trailing native frame layout bytes");
    std::fstream file(object.str(), std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(uint32_t(table->PointerToRawData));
    file.write(index.data(), index.size());
    file.seekp(uint32_t(lut->PointerToRawData));
    file.write(packed.data(), packed.size());
    auto writeAt = [&](const void* at, auto value) {
        file.seekp(static_cast<const char*>(at) - obj.buffer->getBufferStart());
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    auto header = *lut;
    header.SizeOfRawData = uint32_t(packed.size());
    writeAt(lut, header);
    unsigned updated = 0;
    for (auto symbol : obj.coff->symbols())
    {
        auto name = check(symbol.getName());
        if (name != ".llvmlt" && name != ".llvmdx") continue;
        auto* aux = obj.coff->getCOFFSymbol(symbol).getSectionDefinition();
        if (!aux) fail("missing native section definition");
        auto def = *aux;
        if (name == ".llvmlt") def.Length = header.SizeOfRawData;
        def.CheckSum = 0;
        writeAt(aux, def);
        ++updated;
    }
    file.close();
    if (!file || updated != 2)
        fail("cannot update native frame layouts");
    errs() << object << " native-records=" << index.size()/8 << " distinct-layouts=" << ids.size()
           << " layout-bytes=" << packed.size() << "\n";
}

static void fixObject(StringRef object, StringRef rewritten)
{
    Audit audit;
    audit.verify(object, readSites(rewritten), nullptr);
    if (!audit.fixes.empty() || !audit.indirect.empty() || !audit.scopeFixes.exclude.empty() || !audit.boundaryFixes.empty())
    {
        std::fstream file(object.str(), std::ios::in | std::ios::out | std::ios::binary);
        for (auto [offset, value] : audit.boundaryFixes)
        {
            file.seekp(offset);
            file.write(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        for (auto [offset, pc] : audit.fixes)
        {
            file.seekp(offset);
            file.write(reinterpret_cast<const char*>(&pc), sizeof(pc));
        }
        // Convert Direct alloca addresses into Indirect GC root slots.
        // Operands are already ordered base/derived and have pointer size.
        for (auto [offset, value] : audit.homeOffsets)
        {
            file.seekp(offset);
            file.write(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        for (uint64_t offset : audit.clearDeopt)
        {
            uint32_t zero = 0;
            file.seekp(offset);
            file.write(reinterpret_cast<const char*>(&zero), sizeof(zero));
        }
        for (uint64_t offset : audit.indirect)
        {
            file.seekp(offset);
            file.put(3);
        }
        if (!audit.scopeFixes.exclude.empty())
        {
            Image original(object, false);
            audit.scopeFixes.apply(original, file);
            errs() << object << " corrected-scope-tables=" << audit.scopeFixes.exclude.size() << "\n";
        }
        file.close();
        if (!file)
            fail("cannot update return PCs");
        errs() << object << " corrected-return-PCs=" << audit.fixes.size() << "\n";
    }
}

static void compile(int argc, char** argv)
{
    const StringRef input(argv[1]);
    const StringRef object(argv[3]);
    const StringRef clang(argv[5]);
    const std::string optimized = (input + ".opt").str();
    const std::string rewritten = (input + ".sp").str();
    bool automatic = argc >= 7 && StringRef(argv[6]) == "--auto-frames";
    bool direct = automatic && argc >= 9 && StringRef(argv[7]) == "--direct-abi";
    bool finalModule = automatic && argc >= 8 && StringRef(argv[7]) == "--native-final";
    bool native = finalModule || (automatic && argc >= 8 && StringRef(argv[7]) == "--native-frames");
    bool leaves = direct || (automatic && argc >= 9 && StringRef(argv[7]) == "--leaf-abi");
    bool physical = argc >= 8 && StringRef(argv[6]) == "--physical-locals";
    int firstFlag = leaves ? 9 : physical || native ? 8 : automatic ? 7 : 6;
    bool compact = native && firstFlag < argc && StringRef(argv[firstFlag]) == "--compact-native-code";
    if (compact) ++firstFlag;
    bool registers = native && firstFlag < argc && StringRef(argv[firstFlag]) == "--register-roots";
    if (registers) ++firstFlag;
    bool deferTokens = compact && registers && firstFlag < argc && StringRef(argv[firstFlag]) == "--defer-frame-tokens";
    if (deferTokens) ++firstFlag;
    bool trimArguments = registers && compact && firstFlag < argc && StringRef(argv[firstFlag]) == "--trim-dead-gc-arguments";
    if (trimArguments) ++firstFlag;
    bool compactDispatch = trimArguments && firstFlag < argc && StringRef(argv[firstFlag]) == "--compact-dispatch";
    if (compactDispatch) ++firstFlag;
    bool coldNull = finalModule && firstFlag < argc && StringRef(argv[firstFlag]) == "--cold-null-frames";
    if (coldNull) ++firstFlag;
    unsigned shared = 0;
    if (finalModule && firstFlag < argc)
    {
        StringRef flag(argv[firstFlag]);
        if (flag.consume_front("--shared-barriers="))
        {
            if (flag.getAsInteger(10, shared) || !shared)
                fail("expected positive shared barrier threshold");
            ++firstFlag;
        }
    }
    bool joinHomes = finalModule && firstFlag < argc && StringRef(argv[firstFlag]) == "--join-native-homes";
    if (joinHomes) ++firstFlag;
    bool dedup = joinHomes && firstFlag < argc && StringRef(argv[firstFlag]) == "--dedup-native-homes";
    if (dedup) ++firstFlag;
    bool reuse = joinHomes && firstFlag < argc && StringRef(argv[firstFlag]) == "--share-native-homes";
    if (reuse) ++firstFlag;
    bool shortZero = finalModule && firstFlag < argc && StringRef(argv[firstFlag]) == "--short-frame-zero";
    if (shortZero) ++firstFlag;
    bool entryToken = finalModule && firstFlag < argc && StringRef(argv[firstFlag]) == "--entry-frame-token";
    if (entryToken) ++firstFlag;
    bool noGC = finalModule && firstFlag < argc && StringRef(argv[firstFlag]) == "--nogc-reloads";
    if (noGC) ++firstFlag;
    StringRef leafList;
    if (finalModule && firstFlag < argc)
    {
        StringRef flag(argv[firstFlag]);
        if (flag.consume_front("--trim-leaves="))
        {
            if (flag.empty()) fail("expected leaf manifest");
            leafList = flag;
            ++firstFlag;
        }
    }
    auto run = [&](StringRef source, StringRef dest, ArrayRef<StringRef> flags) {
        SmallVector<StringRef, 32> args{clang, "-x", "ir", source, "-o", dest};
        for (int i = firstFlag; i < argc; i++)
            args.push_back(argv[i]);
        args.append(flags.begin(), flags.end());
        auto exe = check(errorOrToExpected(sys::findProgramByName(clang)));
        if (sys::ExecuteAndWait(exe, args) != 0)
            fail("Clang failed for " + source);
    };

    // The second invocation performs machine code generation only. In particular
    // there must be no more inlining or ordinary IR optimization after RS4GC.
    const std::string abi = (input + ".abi").str();
    // External LTO runs between --native-abi-only and --native-final.
    // Always perform frame selection and PC assignment on the final modules.
    if (!finalModule)
    {
        if (native) lowerNativeAbi(input, abi, 0, 0, false, compact);
        run(native ? StringRef(abi) : input, optimized, {"-emit-llvm"});
    }
    else
        for (int i = 8; i < argc; ++i)
            if (StringRef(argv[i]).starts_with("-flto") || StringRef(argv[i]) == "-emit-llvm")
                fail("LTO must finish before statepoint lowering");
    // Use the same guarded transforms for the integrated compiler and split
    // post-LTO path. An explicit barrier threshold still takes precedence.
    if (compact)
    {
        coldNull = true;
        entryToken = true;
        joinHomes = true;
        if (!shared) shared = 1;
    }
    rewrite(finalModule ? input : StringRef(optimized), rewritten,
            physical ? argv[7] : "", automatic, leaves ? argv[8] : "", direct, native, finalModule, coldNull, shared,
            joinHomes, dedup, reuse, shortZero, leafList, entryToken, noGC, compact, registers, deferTokens, trimArguments, compactDispatch);
    // Machine tail duplication can clone a shared resume/rethrow site
    // under the same ID. Preserve the one-to-one mapping verified below.
    SmallVector<StringRef, 12> flags{"-Xclang", "-disable-llvm-passes", "-mllvm", "-disable-early-taildup",
                                    "-mllvm", "-disable-tail-duplicate", "-mllvm", "-tail-dup-placement=false"};
    if (registers)
        flags.append({"-mllvm", "-max-registers-for-gc-values=8", "-mllvm", "-fixup-allow-gcptr-in-csr"});
    run(rewritten, object, flags);
    fixObject(object, rewritten);
    if (native)
        internNativeLayouts(object);
}

int main(int argc, char** argv)
{
    if (argc == 6 && StringRef(argv[1]) == "--bulk-write-barriers")
    {
        unsigned minimum = 0, copies = 0;
        if (StringRef(argv[2]).getAsInteger(10, minimum) || !minimum ||
            StringRef(argv[3]).getAsInteger(10, copies))
            fail("expected positive minimum reference count and minimum plain copy size (0 disables)");
        lowerNativeAbi(argv[4], argv[5], copies, minimum);
        return 0;
    }
    if (argc == 5 && StringRef(argv[1]) == "--compact-copies")
    {
        unsigned minimum = 0;
        if (StringRef(argv[2]).getAsInteger(10, minimum) || !minimum)
            fail("expected positive minimum copy size");
        lowerNativeAbi(argv[3], argv[4], minimum);
        return 0;
    }
    if (sys::Process::GetEnv("ILC_TRACE_GC_PASSES"))
        sys::PrintStackTraceOnErrorSignal(argv[0]);
    bool checkAuto = argc == 5 && StringRef(argv[4]) == "--auto-frames" &&
                     (StringRef(argv[1]) == "--verify-gc" || StringRef(argv[1]) == "--verify");
    if (checkAuto)
        --argc;
    bool checkManifest = argc == 6 && StringRef(argv[4]) == "--physical-locals" &&
                         (StringRef(argv[1]) == "--verify-gc" || StringRef(argv[1]) == "--verify");
    if (checkManifest)
        argc -= 2;
    bool pack = argc == 3 && StringRef(argv[1]) == "--pack-gc";
    bool indexed = argc == 4 && StringRef(argv[1]) == "--verify-gc";
    if (pack || indexed || (argc == 4 && StringRef(argv[1]) == "--verify"))
    {
        std::unique_ptr<Image> image;
        if (!pack)
        {
            image = std::make_unique<Image>(argv[2], true);
            if (indexed != !!image->sections.count(".llvgc"))
                fail("unexpected GC map format");
        }
        auto list = check(errorOrToExpected(MemoryBuffer::getFile(argv[argc-1])));
        Audit audit;
        std::set<std::string> shared;
        CompactTokens tokens;
        StringRef lines = list->getBuffer();
        while (!lines.empty())
        {
            auto [line, rest] = lines.split('\n');
            lines = rest;
            line = line.trim();
            if (line.empty())
                continue;
            auto [object, rewritten] = line.split('|');
            audit.verify(object, readSites(rewritten, &shared, &tokens), image.get(), pack);
            if (pack) tokens.objects.push_back(object.str());
        }
        if (!audit.sites || (image && (!image->rebased.empty() ||
            audit.cursor != image->bytes(indexed ? ".llvgc" : ".llvm_st").data.size())))
            fail("empty or incomplete linked stack map");
        for (auto& name : shared)
            if (audit.declared.count(name) || audit.declared.count((DirectPrefix + name).str()))
                fail("shared physical unwind token " + name);
        if (image)
            audit.verifyLocals(*image);
        else
            tokens.apply();
        if (checkAuto && audit.declared.empty())
            fail("no automatic frames: check the Win64 LLVM JIT and GC metadata");
        if (checkManifest && audit.declared != PhysicalLocals(argv[5]).requested)
            fail("linked physical frames differ from manifest");
        if (indexed || pack)
            outs() << (pack ? "Packed" : "Verified") << " GCInfo raw=" << audit.rawBytes
                   << " compact=" << audit.cursor << " decoded=" << audit.sites
                   << " gaps=" << 2*audit.sites << "\n";
        outs() << "Verified Win64 frames=" << audit.functions << " sites=" << audit.sites
               << " pairs=" << audit.pairs << " derived=" << audit.derived << " bytes=" << audit.cursor
               << " locals=" << audit.localPairs << " vectors=" << audit.vectors << " invoke=" << audit.invokes << " eh-pairs=" << audit.exceptional
               << " boundaries=" << audit.boundaryCursor / 32 << " pinned-sites=" << audit.allocators.sites
               << " transition-sites=" << audit.pinvoke.sites << " poll-sites=" << audit.polls.sites
               << " stress-sites=" << audit.stress.sites << " frame-stress-sites=" << audit.frameStress.sites
               << " frame-poll-sites=" << audit.framePoll.sites << " frame-native-sites=" << audit.frameNative.sites << "\n";
        return 0;
    }
    if (argc >= 6 && StringRef(argv[2]) == "-o" && StringRef(argv[4]) == "--clang")
    {
        compile(argc, argv);
        return 0;
    }
    if (argc == 4 && StringRef(argv[1]) == "--fix")
    {
        fixObject(argv[2], argv[3]);
        return 0;
    }
    if ((argc == 5 || (argc == 6 && StringRef(argv[5]) == "--transitive-leaves")) &&
        StringRef(argv[2]) == "-o" && StringRef(argv[4]) == "--native-abi-only")
    {
        lowerNativeAbi(argv[1], argv[3], 0, 0, argc == 6);
        return 0;
    }
    if (argc == 5 && StringRef(argv[2]) == "-o" && StringRef(argv[4]) == "--auto-frames")
    {
        rewrite(argv[1], argv[3], {}, true);
        return 0;
    }
    if (argc == 6 && StringRef(argv[2]) == "-o" && StringRef(argv[4]) == "--direct-abi")
    {
        rewrite(argv[1], argv[3], {}, true, argv[5], true);
        return 0;
    }
    if (argc == 6 && StringRef(argv[2]) == "-o" && StringRef(argv[4]) == "--physical-locals")
    {
        rewrite(argv[1], argv[3], argv[5]);
        return 0;
    }
    if (argc != 4 || StringRef(argv[2]) != "-o")
        fail("expected input.bc -o output.bc");
    rewrite(argv[1], argv[3]);
    return 0;
}
