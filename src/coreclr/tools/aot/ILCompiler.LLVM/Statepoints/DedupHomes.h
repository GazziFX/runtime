// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Run after RS4GC, before the deopt pairs are installed. Never infer
// redundancy from lack of LLVM loads alone: the collector reads every home.
#include "HomeLiveness.h"

struct TypedHomes
{
    bool dedup, share;
    unsigned clears = 0;
    unsigned methods = 0, words = 0, pairs = 0, complete = 0;
    unsigned sharedMethods = 0, sharedWords = 0, sharedPairs = 0;

    uint64_t duplicates(Function& f, ArrayType* array, MemSetInst* zero, unsigned n, uint64_t possible,
                        unsigned& sites, DenseMap<Instruction*, unsigned>& accesses)
    {
        uint64_t witnessed = 0;
        auto bit = [](unsigned i) { return uint64_t(1) << i; };
        for (auto& bb : f)
        {
            // Unknown on entry (including loop backedges). Only a fresh
            // store or an explicit null can establish coverage at this PC.
            Value* value[32] = {};
            for (auto& i : bb)
            {
                if (&i == zero)
                {
                    for (unsigned j = 0; j < n; ++j)
                        value[j] = Constant::getNullValue(array->getElementType());
                }
                else if (auto* st = dyn_cast<StoreInst>(&i); st && accesses.count(st))
                    value[accesses[st]] = st->getValueOperand();
                else if (auto* sp = dyn_cast<GCStatepointInst>(&i))
                {
                    ++sites;
                    SmallPtrSet<Value*, 16> self;
                    for (auto* user : sp->users())
                    {
                        auto* r = dyn_cast<GCRelocateInst>(user);
                        if (!r || r->getBasePtrIndex() != r->getDerivedPtrIndex() ||
                            isa<UndefValue>(r->getBasePtr())) continue;
                        // Do not rely solely on a projection kept alive by
                        // the very stores that may be deleted below.
                        for (auto* u : r->users())
                            if (auto* inst = dyn_cast<Instruction>(u); inst && !accesses.count(inst))
                                self.insert(r->getBasePtr());
                    }
                    for (unsigned j = 0; j < n; ++j)
                    {
                        auto* v = value[j];
                        value[j] = nullptr;
                        if (v && isa<ConstantPointerNull>(v)) continue;
                        if (v && self.contains(v)) witnessed |= bit(j);
                        else possible &= ~bit(j);
                    }
                    if (!possible) return 0;
                }
            }
        }
        return possible & witnessed;
    }

    void reduce(PhysicalLocals& locals, Function& f, GlobalVariable& desc)
    {
        auto* block = locals.homes.lookup(&f);
        if (!block || !f.hasFnAttribute("dotnet.joined-homes")) return;
        auto* array = PhysicalLocals::localArray(block);
        auto kinds = f.getFnAttribute("dotnet.native-roots").getValueAsString();
        unsigned n = array->getNumElements();
        if (!n || n > 32 || kinds.size() != n + 1 || kinds.back() != '-' ||
            kinds.take_front(n).find_first_not_of("ob") != StringRef::npos)
            return;
        auto& m = *f.getParent();
        auto& ctx = f.getContext();
        const auto& dl = m.getDataLayout();
        auto bit = [](unsigned i) { return uint64_t(1) << i; };
        uint64_t possible = 0, objects = 0;
        for (unsigned j = 0; j < n; ++j)
        {
            if (kinds[j] == 'o') objects |= bit(j);
            if (share || kinds[j] == 'o') possible |= bit(j);
        }
        if (!possible) return;

        DenseMap<Instruction*, unsigned> accesses;
        SmallVector<std::pair<GetElementPtrInst*, unsigned>, 16> addresses;
        MemSetInst* zero = nullptr;
        auto access = [&](Use& use, unsigned j) {
            if (auto* st = dyn_cast<StoreInst>(use.getUser()))
            {
                if (!st->isSimple() || use.getOperandNo() != 1 ||
                    (st->getValueOperand()->getType() != array->getElementType() &&
                     !(share && st->getValueOperand()->getType()->isIntegerTy(64) &&
                       PhysicalLocals::matchZero(st->getValueOperand())))) return false;
                accesses[st] = j;
                return true;
            }
            auto* ld = dyn_cast<LoadInst>(use.getUser());
            if (!ld || !ld->isSimple() || ld->getType() != array->getElementType()) return false;
            accesses[ld] = j;
            possible &= ~bit(j);
            return true;
        };
        // canJoin() proved that the suffix contains only the original token
        // and the three words installed by nativeFrames. Keep them together.
        for (auto& use : block->uses())
        {
            if (auto* gep = dyn_cast<GetElementPtrInst>(use.getUser()))
            {
                APInt delta(64, 0);
                if (!gep->accumulateConstantOffset(dl, delta) || delta.uge(8*(n+4)) ||
                    delta.getZExtValue() % 8) return;
                unsigned j = delta.getZExtValue() / 8;
                addresses.emplace_back(gep, j);
                if (j < n)
                    for (auto& arg : gep->uses())
                        if (!access(arg, j)) return;
            }
            else if (auto* init = dyn_cast<MemSetInst>(use.getUser()))
            {
                auto* len = dyn_cast<ConstantInt>(init->getLength());
                if (zero || !init->isVolatile() || !PhysicalLocals::matchZero(init->getValue()) ||
                    !len || len->getZExtValue() != n*8 || init->getParent() != &f.getEntryBlock()) return;
                zero = init;
            }
            else if (!access(use, 0)) return;
        }
        if (!zero || !possible) return;

        // Keep the original numbering until the one descriptor rewrite.
        // Dedup can eliminate object copies only. Recompute liveness with
        // those stores excluded, including from the possible leader set.
        unsigned sites = 0, reuseSites = 0;
        uint64_t removed = dedup && (possible & objects)
            ? duplicates(f, array, zero, n, possible & objects, sites, accesses) : 0;
        // Both reductions share the ILC bitmap length constraint. Never
        // truncate a sharing group after computing which clears to skip.
        while (llvm::popcount(removed) > n % 8) removed &= removed - 1;
        unsigned afterDedup = n - llvm::popcount(removed);
        HomeLiveness plan;
        uint64_t reused = share ? plan.assign(f, kinds, possible & ~removed, afterDedup % 8,
                                             reuseSites, accesses) : 0;
        uint64_t mask = removed | reused;
        if (!mask) return;
        unsigned kept = n - llvm::popcount(mask);
        if ((removed & reused) || kept/8 != n/8 || (removed && reused && sites != reuseSites))
            fail("inconsistent home reduction in " + f.getName());
        auto index = [&](unsigned j) {
            if (j < n && (reused & bit(j))) j = plan.leader[j];
            return j - llvm::popcount(mask & (bit(j)-1));
        };
        std::string layout;
        for (unsigned j = 0; j < n; ++j)
            if (!(mask & bit(j))) layout += kinds[j];
        layout += '-';
        IRBuilder<> b(block);
        Type* type = ArrayType::get(b.getInt8Ty(), 32);
        if (kept)
            type = StructType::get(ctx, {ArrayType::get(array->getElementType(), kept),
                                        ArrayType::get(b.getInt64Ty(), 4)});
        if (dl.getTypeAllocSize(type) != 8*(kept+4)) fail("bad compact frame size");
        auto* storage = b.CreateAlloca(type);
        storage->setAlignment(block->getAlign());
        storage->takeName(block);
        for (auto [inst, j] : accesses)
        {
            if ((removed & bit(j)) || plan.ignored.contains(inst)) inst->eraseFromParent();
            else if (index(j) != j)
            {
                if (auto* st = dyn_cast<StoreInst>(inst)) st->setAlignment(Align(8));
                else cast<LoadInst>(inst)->setAlignment(Align(8));
            }
        }
        for (auto [gep, j] : addresses)
        {
            if (j >= n || !(removed & bit(j)))
            {
                IRBuilder<> ir(gep);
                gep->replaceAllUsesWith(ir.CreateConstGEP1_64(ir.getInt8Ty(), storage, index(j)*8));
            }
            if (!gep->use_empty()) fail("live removed home in " + f.getName());
            gep->eraseFromParent();
        }
        if (kept) zero->setLength(b.getInt64(kept*8));
        else zero->eraseFromParent();
        block->replaceAllUsesWith(storage);
        block->eraseFromParent();
        auto* old = cast<ConstantStruct>(desc.getInitializer());
        desc.setInitializer(ConstantStruct::getAnon({&f, old->getOperand(1), b.getInt64(kept), old->getOperand(3)}));
        if (kept)
        {
            locals.homes[&f] = storage;
            f.addFnAttr("dotnet.physical-locals", std::to_string(kept));
        }
        else
        {
            locals.homes.erase(&f);
            f.removeFnAttr("dotnet.physical-locals");
            f.removeFnAttr("dotnet.joined-homes");
            f.addFnAttr("dotnet.forwarding-frame");
            --locals.joined;
            ++complete;
        }
        locals.joinedWords -= n - kept;
        f.addFnAttr("dotnet.gc-prefix", std::to_string(kept));
        f.addFnAttr("dotnet.native-size", std::to_string((kept+1)*8));
        f.addFnAttr("dotnet.native-roots", layout);
        // CompactTokens must see just one request from original to final.
        f.addFnAttr(reused ? "dotnet.shared-from" : "dotnet.dedup-from", std::to_string(n));
        if (removed)
        {
            ++methods;
            words += n - afterDedup;
            pairs += sites * (n - afterDedup);
            errs() << "dedup " << n << " " << afterDedup << " " << sites << " " << removed << " " << f.getName() << "\n";
        }
        if (reused)
        {
            ++sharedMethods;
            sharedWords += afterDedup - kept;
            sharedPairs += reuseSites * (afterDedup - kept);
            clears += plan.ignored.size();
            errs() << "reuse " << n << " " << kept << " " << reuseSites << " " << reused << " " << plan.ignored.size();
            for (unsigned i = 0; i < n; ++i)
                errs() << (i ? "," : " ") << ((removed & bit(i)) ? -1 : int(index(i)));
            errs() << " " << f.getName() << "\n";
        }
    }

    void run(Module& m, PhysicalLocals& locals)
    {
        for (auto& desc : m.globals())
            if (desc.getSection() == ".llvmpf" && desc.hasInitializer())
                reduce(locals, *cast<Function>(desc.getInitializer()->getOperand(0)), desc);
        if (share)
            errs() << "reuse-methods=" << sharedMethods << " reuse-words=" << sharedWords
                   << " reuse-pairs=" << sharedPairs << " reuse-clears=" << clears << "\n";
        if (dedup)
            errs() << "dedup-methods=" << methods << " dedup-words=" << words
                   << " dedup-pairs=" << pairs << " dedup-whole=" << complete << "\n";
    }
};
