// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// For x' = rot(x ^ input, k), represent x as rot(a, k) ^ b.
// Starting with (0, x), the update is (b ^ input, rot(a, 2k)).
// XOR and rotation now execute independently. LLVM can sink the
// reconstruction of x out of the loop, including for odd trip counts.
static void splitRotateXor(llvm::BasicBlock* body)
{
    using namespace llvm;
    auto* header = body->getSinglePredecessor();
    if (!header || header->getSingleSuccessor() != body)
        return;

    for (auto& inst : *body)
    {
        using namespace llvm::PatternMatch;
        auto* type = dyn_cast<FixedVectorType>(inst.getType());
        if (!type || inst.getOpcode() != Instruction::Or)
            continue;

        // InstCombine folds the immediate arguments but leaves the
        // target shifts intact until target-specific optimization.
        auto* shl = dyn_cast<IntrinsicInst>(inst.getOperand(0));
        auto* shr = dyn_cast<IntrinsicInst>(inst.getOperand(1));
        if (!shl || !shr || !shl->hasOneUse() || !shr->hasOneUse())
            continue;
        auto matchRotate = [&](Intrinsic::ID l, Intrinsic::ID r) {
            if (shr->getIntrinsicID() == l)
                std::swap(shl, shr);
            return shl->getIntrinsicID() == l && shr->getIntrinsicID() == r;
        };
        if (!matchRotate(Intrinsic::x86_avx2_pslli_d, Intrinsic::x86_avx2_psrli_d) &&
            !matchRotate(Intrinsic::x86_avx2_pslli_q, Intrinsic::x86_avx2_psrli_q) &&
            !matchRotate(Intrinsic::x86_avx2_pslli_w, Intrinsic::x86_avx2_psrli_w))
            continue;

        uint64_t k;
        uint64_t r;
        auto* mix = dyn_cast<BinaryOperator>(shl->getArgOperand(0));
        if (!mix || mix != shr->getArgOperand(0) || mix->getOpcode() != Instruction::Xor || !mix->hasNUses(2) ||
            !match(shl->getArgOperand(1), m_ConstantInt(k)) || !match(shr->getArgOperand(1), m_ConstantInt(r)) ||
            k == 0 || r == 0 || k + r != type->getScalarSizeInBits())
            continue;

        for (auto& phi : header->phis())
        {
            if (!phi.hasOneUse() || phi.getNumIncomingValues() != 2)
                continue;
            auto* store = dyn_cast<StoreInst>(*phi.user_begin());
            if (!store || !store->isSimple() || store->getParent() != header || store->getValueOperand() != &phi)
                continue;

            // The marker spills the accumulator across the indexed
            // null check. Only change a private single-reader spill.
            auto* slot = dyn_cast<AllocaInst>(store->getPointerOperand());
            if (!slot || slot->getParent() != &body->getParent()->getEntryBlock())
                continue;
            LoadInst* read = nullptr;
            for (auto* user : slot->users())
            {
                if (user == store)
                    continue;
                if (auto* init = dyn_cast<StoreInst>(user); init && init->isSimple() &&
                    init->getParent() == slot->getParent() && init->getPointerOperand() == slot)
                    continue;
                if (!read && isa<LoadInst>(user))
                {
                    read = cast<LoadInst>(user);
                    continue;
                }
                return;
            }
            if (!read || read->getParent() != body || !read->isSimple() || !read->hasOneUse() ||
                *read->user_begin() != mix || read->getType() != type)
                continue;

            for (unsigned i = 0; i < 2; i++)
            {
                Value* incoming = phi.getIncomingValue(i);
                if (incoming != &inst && !match(incoming, m_BitCast(m_Specific(&inst))))
                    continue;

                auto* a = PHINode::Create(type, 2, "", phi.getIterator());
                a->addIncoming(Constant::getNullValue(type), phi.getIncomingBlock(1 - i));
                a->addIncoming(mix, phi.getIncomingBlock(i));
                IRBuilder<> ir(&inst);
                auto* count = ConstantInt::get(type, 2 * k);
                Value* b = ir.CreateIntrinsic(Intrinsic::fshl, {type}, {a, a, count});
                phi.setIncomingValue(i, ir.CreateBitCast(b, phi.getType()));
                ir.SetInsertPoint(body, std::next(inst.getIterator()));
                Value* result = ir.CreateXor(&inst, b);
                inst.replaceUsesWithIf(result, [result](Use& use) { return use.getUser() != result; });
                return;
            }
        }
    }
}

// A cross-lane shuffle on the dependency chain of a small AVX2 loop
// serializes successive iterations. Keep the two 128-bit lanes in separate
// registers when the entire recurrence can run without crossing lanes.
// The loads, stores and any faulting instructions stay outside this rewrite.
static void splitVectorRecurrence(llvm::BasicBlock* body)
{
    using namespace llvm;
    auto* fn = body->getParent();
    auto features = fn->getFnAttribute("target-features");
    if (!features.isValid() || !features.getValueAsString().contains("+avx2"))
        return;

    // After bounded poll removal the final block has a single predecessor
    // only when indexed memory guards split the original loop body.
    // Avoid an early optimization pass for ordinary lane-local arithmetic.
    bool stream = body->getSinglePredecessor() != nullptr;
    bool extractsLane = false;
    bool hasXor = false;
    bool hasOr = false;
    for (auto& inst : *body)
    {
        if (inst.getType()->isVectorTy())
        {
            hasXor |= inst.getOpcode() == Instruction::Xor;
            hasOr |= inst.getOpcode() == Instruction::Or;
        }
        auto* intrinsic = dyn_cast<IntrinsicInst>(&inst);
        if (intrinsic && intrinsic->getIntrinsicID() == Intrinsic::vector_extract &&
            intrinsic->getType()->getPrimitiveSizeInBits() == 128)
            extractsLane = true;
    }
    if (stream ? !(hasXor && hasOr) : !extractsLane)
        return;

    // Collapse the marker argument temporaries and constant controls. This
    // pass preserves the CFG, including the loop and the fault continuation.
    legacy::FunctionPassManager passes(fn->getParent());
    passes.add(createInstructionCombiningPass());
    passes.doInitialization();
    passes.run(*fn);
    passes.doFinalization();

    if (stream)
        return splitRotateXor(body);

    // Each half of a shuffle must use at most one lane of each input.
    // The mask within the lane is unchanged apart from its base index.
    struct LaneShuffle
    {
        unsigned lane[2] = {0, 0};
        SmallVector<int, 16> mask;
    };
    DenseMap<Value*, std::array<LaneShuffle, 2>> shuffles;
    SmallVector<Instruction*, 16> ops;
    SmallVector<PHINode*, 4> phis;
    // Track which original PHI lanes can reach each result. A high-lane
    // extract followed by a high-lane insert does not cross the back edge.
    DenseMap<Value*, std::array<unsigned, 2>> origins;
    unsigned cost = 0;
    for (auto& inst : *body)
    {
        auto* type = dyn_cast<FixedVectorType>(inst.getType());
        if (!type)
            continue;
        uint64_t bits = type->getPrimitiveSizeInBits().getFixedValue();
        if ((bits != 128 && bits != 256) || !type->getElementType()->isIntegerTy() ||
            type->getScalarSizeInBits() < 8 || !isPowerOf2_32(type->getNumElements()))
            return;

        if (auto* phi = dyn_cast<PHINode>(&inst))
        {
            if (bits != 256 || phi->getNumIncomingValues() != 2)
                return;
            phis.push_back(phi);
            origins[phi] = {1, 2};
        }
        else if (auto* shuffle = dyn_cast<ShuffleVectorInst>(&inst))
        {
            auto* src = cast<FixedVectorType>(shuffle->getOperand(0)->getType());
            unsigned count = 128 / type->getScalarSizeInBits();
            unsigned width = src->getNumElements();
            if (width != count && width != 2 * count)
                return;
            auto& halves = shuffles[shuffle];
            for (unsigned h = 0; h < bits / 128; h++)
            {
                bool used[2] = {};
                for (int index : shuffle->getShuffleMask().slice(h * count, count))
                {
                    if (index < 0)
                    {
                        halves[h].mask.push_back(PoisonMaskElem);
                        continue;
                    }
                    unsigned input = index / width;
                    unsigned lane = (index % width) / count;
                    if (used[input] && halves[h].lane[input] != lane)
                        return;
                    used[input] = true;
                    halves[h].lane[input] = lane;
                    halves[h].mask.push_back(input * count + index % count);
                    origins[shuffle][h] |= origins.lookup(shuffle->getOperand(input))[lane];
                }
            }
            cost++;
        }
        else if (isa<BitCastInst>(inst))
        {
            if (bits != 256)
                return;
        }
        else
        {
            switch (inst.getOpcode())
            {
                case Instruction::Add:
                case Instruction::Sub:
                case Instruction::And:
                case Instruction::Or:
                case Instruction::Xor:
                    cost++;
                    break;
                default:
                    return;
            }
        }
        if (!isa<PHINode>(inst))
        {
            for (Value* input : inst.operands())
            {
                if (!is_contained(ops, input) && !isa<PoisonValue>(input))
                    return;
                if (!isa<ShuffleVectorInst>(inst))
                {
                    auto source = origins.lookup(input);
                    origins[&inst][0] |= source[0];
                    origins[&inst][1] |= source[1];
                }
            }
        }
        ops.push_back(&inst);
    }

    // Limit register pressure and duplicated arithmetic. In particular,
    // a streaming loop with no loop-carried vector should always stay wide.
    if (phis.empty() || phis.size() > 2 || cost > 8)
        return;

    bool crosses = false;
    for (auto* phi : phis)
    {
        for (Value* input : phi->incoming_values())
        {
            auto source = origins.lookup(input);
            crosses |= (source[0] & 2) || (source[1] & 1);
        }
    }
    if (!crosses)
        return;
    for (auto* op : ops)
    {
        for (auto* user : op->users())
        {
            if (!is_contained(ops, user) && (!isa<PHINode>(user) || cast<PHINode>(user)->getParent() == body))
                return;
        }
    }

    DenseMap<Value*, std::array<Value*, 2>> parts;
    auto get = [&](Value* value, unsigned lane) -> Value* {
        if (isa<PoisonValue>(value))
            return PoisonValue::get(FixedVectorType::get(value->getType()->getScalarType(),
                                                         128 / value->getType()->getScalarSizeInBits()));
        return parts.find(value)->second[lane];
    };

    for (auto* op : ops)
    {
        IRBuilder<> ir(op);
        auto* halfType = FixedVectorType::get(op->getType()->getScalarType(), 128 / op->getType()->getScalarSizeInBits());
        auto& pair = parts[op];
        uint64_t count = op->getType()->getPrimitiveSizeInBits().getFixedValue() / 128;
        for (unsigned h = 0; h < count; h++)
        {
            if (isa<PHINode>(op))
                pair[h] = ir.CreatePHI(halfType, 2);
            else if (isa<BitCastInst>(op))
                pair[h] = ir.CreateBitCast(get(op->getOperand(0), h), halfType);
            else if (isa<ShuffleVectorInst>(op))
            {
                auto& plan = shuffles.find(op)->second[h];
                pair[h] = ir.CreateShuffleVector(get(op->getOperand(0), plan.lane[0]),
                                                 get(op->getOperand(1), plan.lane[1]), plan.mask);
            }
            else
                pair[h] = ir.CreateBinOp(cast<BinaryOperator>(op)->getOpcode(), get(op->getOperand(0), h),
                                         get(op->getOperand(1), h));
        }
    }

    for (auto* phi : phis)
    {
        for (unsigned i = 0; i < 2; i++)
        {
            Value* value = phi->getIncomingValue(i);
            auto* pred = phi->getIncomingBlock(i);
            IRBuilder<> ir(pred->getTerminator());
            for (unsigned h = 0; h < 2; h++)
            {
                auto* part = cast<PHINode>(get(phi, h));
                auto* type = cast<FixedVectorType>(part->getType());
                Value* incoming = parts.count(value) ? get(value, h)
                    : ir.CreateExtractVector(type, value, ir.getInt64(h * type->getNumElements()));
                part->addIncoming(incoming, pred);
            }
        }
    }

    IRBuilder<> ir(body->getTerminator());
    for (auto* op : ops)
    {
        if (any_of(op->users(), [&](User* user) { return !is_contained(ops, user); }))
        {
            Value* joined = get(op, 0);
            if (op->getType() != joined->getType())
                joined = ir.CreateShuffleVector(joined, get(op, 1),
                    llvm::to_vector(llvm::seq<int>(0, cast<FixedVectorType>(op->getType())->getNumElements())));
            op->replaceUsesOutsideBlock(joined, body);
        }
        op->dropAllReferences();
    }
    for (auto* op : ops)
        op->eraseFromParent();
}
