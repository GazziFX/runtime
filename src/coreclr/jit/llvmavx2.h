// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVMAVX2_H
#define LLVMAVX2_H

#include "llvmavx.h"

namespace llvmavx
{
static Value* shift(IRBuilder<>& builder, const Arguments& args)
{
    using namespace Intrinsic;
    bool left = args.name.starts_with("ShiftLeft");
    bool arithmetic = args.name.starts_with("ShiftRightArithmetic");
    unsigned bits = args[0]->getType()->getScalarSizeInBits();
    bool wide = args[0]->getType()->getPrimitiveSizeInBits() == 256;
    Intrinsic::ID id;
    Value* count = args[1];
    if (args.name.ends_with("Variable"))
    {
        if (arithmetic)
            id = wide ? x86_avx2_psrav_d_256 : x86_avx2_psrav_d;
        else if (left)
            id = bits == 32 ? (wide ? x86_avx2_psllv_d_256 : x86_avx2_psllv_d)
                            : (wide ? x86_avx2_psllv_q_256 : x86_avx2_psllv_q);
        else
            id = bits == 32 ? (wide ? x86_avx2_psrlv_d_256 : x86_avx2_psrlv_d)
                            : (wide ? x86_avx2_psrlv_q_256 : x86_avx2_psrlv_q);
    }
    else if (count->getType()->isIntegerTy())
    {
        count = builder.CreateZExt(count, builder.getInt32Ty());
        if (left)
            id = bits == 16 ? x86_avx2_pslli_w : bits == 32 ? x86_avx2_pslli_d : x86_avx2_pslli_q;
        else if (arithmetic)
            id = bits == 16 ? x86_avx2_psrai_w : x86_avx2_psrai_d;
        else
            id = bits == 16 ? x86_avx2_psrli_w : bits == 32 ? x86_avx2_psrli_d : x86_avx2_psrli_q;
    }
    else
    {
        if (left)
            id = bits == 16 ? x86_avx2_psll_w : bits == 32 ? x86_avx2_psll_d : x86_avx2_psll_q;
        else if (arithmetic)
            id = bits == 16 ? x86_avx2_psra_w : x86_avx2_psra_d;
        else
            id = bits == 16 ? x86_avx2_psrl_w : bits == 32 ? x86_avx2_psrl_d : x86_avx2_psrl_q;
    }
    return builder.CreateIntrinsic(id, {}, {args[0], count});
}

static Value* alignBytes(IRBuilder<>& builder, const Arguments& args)
{
    auto* bytes = vectorType(builder.getInt8Ty(), 256);
    Value* left = builder.CreateBitCast(args[0], bytes);
    bool align = args.name == "AlignRight";
    bool shiftLeft = args.name == "ShiftLeftLogical128BitLane";
    Value* count = args[align ? 2 : 1];
    uint8_t offsets[32];
    for (unsigned index = 0; index < 32; index++)
    {
        offsets[index] = index % 16;
    }
    auto* offset = ConstantDataVector::get(builder.getContext(), ArrayRef(offsets));
    auto* zeroControl = splat(bytes, 128);
    Value* counts = builder.CreateVectorSplat(32, count);
    Value* index = shiftLeft ? builder.CreateSub(offset, counts) : builder.CreateAdd(offset, counts);
    auto selectBytes = [&](Value* source, Value* indices) {
        Value* mask = builder.CreateSelect(builder.CreateICmpULT(indices, splat(bytes, 16)), indices, zeroControl);
        return builder.CreateIntrinsic(Intrinsic::x86_avx2_pshuf_b, {}, {source, mask});
    };

    Value* result;
    if (align)
    {
        Value* right = builder.CreateBitCast(args[1], bytes);
        result = builder.CreateOr(selectBytes(right, index), selectBytes(left, builder.CreateSub(index, splat(bytes, 16))));
    }
    else
    {
        result = selectBytes(left, index);
    }
    // Addition in the byte indices can wrap for large immediate values.
    result = builder.CreateSelect(builder.CreateICmpULT(count, builder.getInt8(align ? 32 : 16)), result,
                                  Constant::getNullValue(bytes));
    return builder.CreateBitCast(result, args[0]->getType());
}

static Value* gather(IRBuilder<>& builder, const Arguments& args)
{
    using namespace Intrinsic;
    bool masked = args.name.starts_with("GatherMask");
    unsigned addressIndex = masked ? 1 : 0;
    Value* index = args[addressIndex + 1];
    Value* scale = args[masked ? 4 : 2];
    Type* element = Arguments::elementType(builder, args.elementName(addressIndex));
    unsigned width = args.name.ends_with("256") ? 256 : 128;
    auto* type = vectorType(element, width);
    bool longIndex = index->getType()->getScalarSizeInBits() == 64;
    // VPGATHERQD and VGATHERQPS produce 128 bits even with 256-bit indices.
    bool wide = width == 256 || index->getType()->getPrimitiveSizeInBits() == 256;
    const Intrinsic::ID variants[][4] = {
        {x86_avx2_gather_d_d, x86_avx2_gather_d_d_256, x86_avx2_gather_q_d, x86_avx2_gather_q_d_256},
        {x86_avx2_gather_d_q, x86_avx2_gather_d_q_256, x86_avx2_gather_q_q, x86_avx2_gather_q_q_256},
        {x86_avx2_gather_d_ps, x86_avx2_gather_d_ps_256, x86_avx2_gather_q_ps, x86_avx2_gather_q_ps_256},
        {x86_avx2_gather_d_pd, x86_avx2_gather_d_pd_256, x86_avx2_gather_q_pd, x86_avx2_gather_q_pd_256},
    };
    unsigned elementIndex = element->isFloatTy() ? 2 : element->isDoubleTy() ? 3 : element->isIntegerTy(64) ? 1 : 0;
    Intrinsic::ID id = variants[elementIndex][2 * longIndex + wide];
    Value* source = masked ? args[0] : Constant::getNullValue(type);
    Value* mask = masked ? args[3] : Constant::getAllOnesValue(type);
    // The managed entry points check the scale before reaching this operation.
    constexpr unsigned scales[] = {1, 2, 4, 8};
    return immediateSwitch(builder, type, scale, scales, [&](unsigned immediate) {
        return builder.CreateIntrinsic(id, {}, {source, args[addressIndex], index, mask, builder.getInt8(static_cast<uint8_t>(immediate))});
    });
}

static Value* multipleSumAbsoluteDifferences(IRBuilder<>& builder, const Arguments& args)
{
    using namespace Intrinsic;
    if (isa<ConstantInt>(args[2]))
    {
        return builder.CreateIntrinsic(x86_avx2_mpsadbw, {}, args.values);
    }
    // Select the source windows before issuing VMPSADBW with immediate zero.
    // Bits [2:0] control the low half and bits [5:3] control the high half.
    Value* leftMask = PoisonValue::get(args[0]->getType());
    Value* rightMask = leftMask;
    for (unsigned half = 0; half < 2; half++)
    {
        Value* leftStart = builder.CreateShl(controlField(builder, args[2], 3 * half + 2, 1), 2);
        Value* rightStart = builder.CreateShl(controlField(builder, args[2], 3 * half, 3), 2);
        for (unsigned lane = 0; lane < 16; lane++)
        {
            leftMask = builder.CreateInsertElement(leftMask, builder.CreateAdd(leftStart, builder.getInt8(static_cast<uint8_t>(lane))),
                                                   half * 16 + lane);
            rightMask = builder.CreateInsertElement(rightMask, builder.CreateAdd(rightStart, builder.getInt8(static_cast<uint8_t>(lane))),
                                                    half * 16 + lane);
        }
    }
    Value* left = builder.CreateIntrinsic(x86_avx2_pshuf_b, {}, {args[0], leftMask});
    Value* right = builder.CreateIntrinsic(x86_avx2_pshuf_b, {}, {args[1], rightMask});
    return builder.CreateIntrinsic(x86_avx2_mpsadbw, {}, {left, right, builder.getInt8(0)});
}

static Value* lowerAvx2Operation(IRBuilder<>& builder, const Arguments& args)
{
    using namespace Intrinsic;
    StringRef name = args.name;
    Value* left = args[0];
    unsigned bits = left->getType()->getScalarSizeInBits();
    bool signedElement = args.isSigned(0);
    auto call = [&](Intrinsic::ID id) { return builder.CreateIntrinsic(id, {}, args.values); };

    if (name == "Add")
        return builder.CreateAdd(left, args[1]);
    if (name == "Subtract")
        return builder.CreateSub(left, args[1]);
    if (name == "MultiplyLow")
        return builder.CreateMul(left, args[1]);
    if (name == "And" || name == "AndNot" || name == "Or" || name == "Xor")
        return bitwise(builder, name, left, args[1]);
    if (name == "Blend")
        return blend(builder, left, args[1], args[2], 8);
    if (name.starts_with("Broadcast"))
        return broadcast(builder, args);
    if (name == "ExtractVector128" || name == "InsertVector128")
        return moveHalf(builder, args);
    if (name == "Permute2x128")
        return permuteHalves(builder, left, args[1], args[2]);
    if (name == "UnpackHigh" || name == "UnpackLow")
        return unpack(builder, left, args[1], name == "UnpackHigh");
    if (name == "AlignRight" || name.ends_with("128BitLane"))
        return alignBytes(builder, args);
    if (name.starts_with("Shift"))
        return shift(builder, args);
    if (name.starts_with("Gather"))
        return gather(builder, args);
    if (name == "MultipleSumAbsoluteDifferences")
        return multipleSumAbsoluteDifferences(builder, args);

    Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
        .Case("Average", bits == 8 ? x86_avx2_pavg_b : x86_avx2_pavg_w)
        .Case("HorizontalAdd", bits == 16 ? x86_avx2_phadd_w : x86_avx2_phadd_d)
        .Case("HorizontalAddSaturate", x86_avx2_phadd_sw)
        .Case("HorizontalSubtract", bits == 16 ? x86_avx2_phsub_w : x86_avx2_phsub_d)
        .Case("HorizontalSubtractSaturate", x86_avx2_phsub_sw)
        .Case("MoveMask", x86_avx2_pmovmskb)
        .Case("MultiplyAddAdjacent", bits == 8 ? x86_avx2_pmadd_ub_sw : x86_avx2_pmadd_wd)
        .Case("MultiplyHigh", signedElement ? x86_avx2_pmulh_w : x86_avx2_pmulhu_w)
        .Case("MultiplyHighRoundScale", x86_avx2_pmul_hr_sw)
        .Case("PackSignedSaturate", bits == 16 ? x86_avx2_packsswb : x86_avx2_packssdw)
        .Case("PackUnsignedSaturate", bits == 16 ? x86_avx2_packuswb : x86_avx2_packusdw)
        .Case("PermuteVar8x32", left->getType()->isFPOrFPVectorTy() ? x86_avx2_permps : x86_avx2_permd)
        .Case("Sign", bits == 8 ? x86_avx2_psign_b : bits == 16 ? x86_avx2_psign_w : x86_avx2_psign_d)
        .Default(not_intrinsic);
    if (id != not_intrinsic)
        return call(id);

    if (name == "CompareEqual" || name == "CompareGreaterThan")
    {
        Value* predicate = name == "CompareEqual" ? builder.CreateICmpEQ(left, args[1])
                                                   : builder.CreateICmpSGT(left, args[1]);
        return builder.CreateSExt(predicate, left->getType());
    }

    if (name == "Abs")
        return builder.CreateIntrinsic(Intrinsic::abs, {left->getType()}, {left, builder.getFalse()});
    if (name == "Min" || name == "Max" || name.ends_with("Saturate"))
    {
        id = StringSwitch<Intrinsic::ID>(name)
            .Case("Min", signedElement ? smin : umin)
            .Case("Max", signedElement ? smax : umax)
            .Case("AddSaturate", signedElement ? sadd_sat : uadd_sat)
            .Case("SubtractSaturate", signedElement ? ssub_sat : usub_sat)
            .Default(not_intrinsic);
        assert(id != not_intrinsic);
        return builder.CreateIntrinsic(id, {left->getType()}, args.values);
    }

    if (name == "SumAbsoluteDifferences")
    {
        return builder.CreateBitCast(call(x86_avx2_psad_bw), vectorType(builder.getInt16Ty(), 256));
    }
    if (name == "BlendVariable")
    {
        auto* bytes = vectorType(builder.getInt8Ty(), 256);
        Value* result = builder.CreateIntrinsic(x86_avx2_pblendvb, {}, {builder.CreateBitCast(left, bytes),
            builder.CreateBitCast(args[1], bytes), builder.CreateBitCast(args[2], bytes)});
        return builder.CreateBitCast(result, left->getType());
    }

    if (name == "Multiply")
    {
        // VPMULDQ and VPMULUDQ widen the even dwords of each operand.
        auto* type = vectorType(builder.getInt64Ty(), 256);
        constexpr int mask[] = {0, 2, 4, 6};
        Value* evenLeft = builder.CreateShuffleVector(left, mask);
        Value* evenRight = builder.CreateShuffleVector(args[1], mask);
        return builder.CreateMul(builder.CreateIntCast(evenLeft, type, signedElement),
                                 builder.CreateIntCast(evenRight, type, signedElement));
    }

    if (name == "ConvertToInt32" || name == "ConvertToUInt32")
        return builder.CreateExtractElement(left, uint64_t(0));
    if (name.starts_with("ConvertToVector256"))
    {
        unsigned resultBits = name.ends_with("Int16") ? 16 : name.ends_with("Int32") ? 32 : 64;
        auto* type = vectorType(builder.getIntNTy(resultBits), 256);
        unsigned lanes = type->getNumElements();
        if (left->getType()->isPointerTy())
        {
            Type* element = Arguments::elementType(builder, args.elementName(0));
            left = builder.CreateAlignedLoad(FixedVectorType::get(element, lanes), left, Align(1));
        }
        else if (vectorType(left)->getNumElements() != lanes)
        {
            SmallVector<int, 16> mask;
            for (unsigned lane = 0; lane < lanes; lane++)
            {
                mask.push_back(lane);
            }
            left = builder.CreateShuffleVector(left, mask);
        }
        return builder.CreateIntCast(left, type, signedElement);
    }

    if (name == "Permute4x64" || name.starts_with("Shuffle"))
    {
        if (args[1]->getType()->isVectorTy())
            return call(x86_avx2_pshuf_b);
        unsigned lanes = vectorType(left)->getNumElements();
        unsigned lanesPerHalf = bits == 64 ? 4 : lanes / 2;
        return shuffle(builder, left, left, lanes, [&](unsigned lane) -> Value* {
            unsigned laneInHalf = lane % lanesPerHalf;
            if ((name == "ShuffleHigh" && laneInHalf < 4) || (name == "ShuffleLow" && laneInHalf >= 4))
                return builder.getInt8(static_cast<uint8_t>(lane));
            unsigned base = lane - laneInHalf;
            if (name == "ShuffleHigh")
                base += 4;
            return builder.CreateAdd(controlField(builder, args[1], 2 * (laneInHalf % 4), 3), builder.getInt8(static_cast<uint8_t>(base)));
        });
    }

    if (name == "MaskLoad" || name == "MaskStore")
    {
        bool wide = args[1]->getType()->getPrimitiveSizeInBits() == 256;
        bool quad = args[1]->getType()->getScalarSizeInBits() == 64;
        if (name == "MaskLoad")
            return call(quad ? (wide ? x86_avx2_maskload_q_256 : x86_avx2_maskload_q)
                             : (wide ? x86_avx2_maskload_d_256 : x86_avx2_maskload_d));
        return call(quad ? (wide ? x86_avx2_maskstore_q_256 : x86_avx2_maskstore_q)
                         : (wide ? x86_avx2_maskstore_d_256 : x86_avx2_maskstore_d));
    }

    if (name == "LoadAlignedVector256NonTemporal")
    {
        auto* type = vectorType(Arguments::elementType(builder, args.elementName(0)), 256);
        auto* load = builder.CreateAlignedLoad(type, left, Align(32));
        load->setMetadata(LLVMContext::MD_nontemporal,
                          MDNode::get(builder.getContext(), ConstantAsMetadata::get(builder.getInt32(1))));
        return load;
    }
    return nullptr;
}
} // namespace llvmavx

static llvm::Value* lowerAvx2(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> args)
{
    llvm::Value* result = llvmavx::lowerAvx2Operation(builder, llvmavx::Arguments(builder, op, args));
    return result != nullptr && !result->getType()->isVoidTy()
               ? builder.CreateAlignedStore(result, args[0], llvm::Align(1))
               : result;
}

#endif // LLVMAVX2_H
