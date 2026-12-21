// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVMSSE_H
#define LLVMSSE_H

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicsX86.h"

namespace
{
using namespace llvm;

class SseLowering
{
    IRBuilder<>&     builder;
    StringRef        family;
    StringRef        method;
    StringRef        types[3] = {};
    Type*            elementType;
    FixedVectorType* vectorType;
    unsigned         lanes;
    unsigned         width;
    bool             isSingle;
    bool             isFloating;
    bool             isUnsigned;

    Type* getElementType(StringRef name) const
    {
        if (!name.consume_front("V128"))
        {
            name.consume_front("P");
        }
        return StringSwitch<Type*>(name)
            .Cases({"Byte", "SByte"}, builder.getInt8Ty())
            .Cases({"Int16", "UInt16"}, builder.getInt16Ty())
            .Cases({"Int32", "UInt32"}, builder.getInt32Ty())
            .Cases({"Int64", "UInt64"}, builder.getInt64Ty())
            .Case("Single", builder.getFloatTy())
            .Case("Double", builder.getDoubleTy())
            .Default(nullptr);
    }

    Type* getStorageType(StringRef name) const
    {
        if (name.starts_with("P"))
        {
            return builder.getPtrTy();
        }
        Type* element = getElementType(name);
        if (element != nullptr && name.starts_with("V128"))
        {
            return FixedVectorType::get(element, 128 / element->getScalarSizeInBits());
        }
        return element;
    }

    Value* intrinsic(Intrinsic::ID id, ArrayRef<Value*> values)
    {
        return builder.CreateIntrinsic(id, ArrayRef<Type*>(), values);
    }

    Value* zero(Type* type) const
    {
        return Constant::getNullValue(type);
    }

    Value* low(Value* value)
    {
        return builder.CreateExtractElement(value, uint64_t(0));
    }

    Value* replaceLow(Value* upper, Value* lowValue)
    {
        return builder.CreateInsertElement(upper, lowValue, uint64_t(0));
    }

    Value* bitcastVector(Value* value, unsigned elementWidth)
    {
        return builder.CreateBitCast(value, FixedVectorType::get(builder.getIntNTy(elementWidth), 128 / elementWidth));
    }

    Value* selectLane(Value* control, unsigned shift, unsigned count)
    {
        return builder.CreateAnd(builder.CreateLShr(control, shift), count - 1);
    }

    Value* controlMask(Value* control, unsigned firstBit = 0)
    {
        SmallVector<Constant*, 8> laneBits;
        for (unsigned i = 0; i < lanes; i++)
        {
            laneBits.push_back(builder.getInt8(1u << (i + firstBit)));
        }
        Constant* bits = ConstantVector::get(laneBits);
        return builder.CreateICmpEQ(builder.CreateAnd(builder.CreateVectorSplat(lanes, control), bits), bits);
    }

    void setNonTemporal(Instruction* instruction)
    {
        instruction->setMetadata(LLVMContext::MD_nontemporal,
                                 MDNode::get(builder.getContext(), ConstantAsMetadata::get(builder.getInt32(1))));
    }

    Value* lowerMemory(Value* a, Value* b, Value* c)
    {
        if (method == "StoreFence")
        {
            return intrinsic(Intrinsic::x86_sse_sfence, {});
        }
        if (method == "LoadFence")
        {
            return intrinsic(Intrinsic::x86_sse2_lfence, {});
        }
        if (method == "MemoryFence")
        {
            return intrinsic(Intrinsic::x86_sse2_mfence, {});
        }
        if (method == "MaskMove")
        {
            return intrinsic(Intrinsic::x86_sse2_maskmov_dqu, {a, b, c});
        }

        int locality = StringSwitch<int>(method)
                           .Case("Prefetch0", 3)
                           .Case("Prefetch1", 2)
                           .Case("Prefetch2", 1)
                           .Case("PrefetchNonTemporal", 0)
                           .Default(-1);
        if (locality >= 0)
        {
            return builder.CreateIntrinsic(Intrinsic::prefetch, {a->getType()},
                                           {a, builder.getInt32(0), builder.getInt32(locality), builder.getInt32(1)});
        }
        if (method == "LoadDquVector128")
        {
            return intrinsic(Intrinsic::x86_sse3_ldu_dq, {a});
        }
        if (method == "LoadAndDuplicateToVector128")
        {
            return builder.CreateVectorSplat(lanes, builder.CreateAlignedLoad(elementType, a, Align(1)));
        }
        if (method == "LoadScalarVector128")
        {
            return replaceLow(zero(vectorType), builder.CreateAlignedLoad(elementType, a, Align(1)));
        }
        if (method == "LoadHigh" || method == "LoadLow")
        {
            auto*  halves = FixedVectorType::get(builder.getInt64Ty(), 2);
            Value* value  = builder.CreateAlignedLoad(builder.getInt64Ty(), b, Align(1));
            return builder.CreateInsertElement(builder.CreateBitCast(a, halves), value, method == "LoadHigh" ? 1u : 0u);
        }
        if (method == "LoadVector128" || method.starts_with("LoadAlignedVector128"))
        {
            auto* load = builder.CreateAlignedLoad(vectorType, a, Align(method == "LoadVector128" ? 1 : 16));
            if (method.ends_with("NonTemporal"))
            {
                setNonTemporal(load);
            }
            return load;
        }
        if (method == "StoreHigh" || method == "StoreLow")
        {
            Value* half = builder.CreateExtractElement(bitcastVector(b, 64), method == "StoreHigh" ? 1u : 0u);
            return builder.CreateAlignedStore(half, a, Align(1));
        }
        if (method == "StoreScalar")
        {
            return builder.CreateAlignedStore(low(b), a, Align(1));
        }
        if (method == "Store" || method.starts_with("StoreAligned") || method == "StoreNonTemporal")
        {
            auto* store = builder.CreateAlignedStore(b, a, Align(method.starts_with("StoreAligned") ? 16 : 1));
            if (method.ends_with("NonTemporal"))
            {
                setNonTemporal(store);
            }
            return store;
        }
        return nullptr;
    }

    Value* lowerCompare(StringRef predicate, Value* a, Value* b)
    {
        if (!isFloating)
        {
            auto condition = StringSwitch<CmpInst::Predicate>(predicate)
                                 .Case("Equal", CmpInst::ICMP_EQ)
                                 .Case("GreaterThan", CmpInst::ICMP_SGT)
                                 .Case("LessThan", CmpInst::ICMP_SLT)
                                 .Default(CmpInst::BAD_ICMP_PREDICATE);
            assert(condition != CmpInst::BAD_ICMP_PREDICATE);
            return builder.CreateSExt(builder.CreateICmp(condition, a, b), vectorType);
        }

        bool scalar = predicate.consume_front("Scalar");
        // COMI and UCOMI use the same conditions but differ in their treatment of quiet NaNs.
        if (scalar && predicate != "Ordered" && predicate != "Unordered")
        {
            bool unordered = predicate.consume_front("Unordered");
            if (unordered || predicate.consume_front("Ordered"))
            {
                struct CompareIds
                {
                    Intrinsic::ID comiss, ucomiss, comisd, ucomisd;
                };
                const CompareIds ids =
                    StringSwitch<CompareIds>(predicate)
                        .Case("Equal", {Intrinsic::x86_sse_comieq_ss, Intrinsic::x86_sse_ucomieq_ss,
                                        Intrinsic::x86_sse2_comieq_sd, Intrinsic::x86_sse2_ucomieq_sd})
                        .Case("NotEqual", {Intrinsic::x86_sse_comineq_ss, Intrinsic::x86_sse_ucomineq_ss,
                                           Intrinsic::x86_sse2_comineq_sd, Intrinsic::x86_sse2_ucomineq_sd})
                        .Case("LessThan", {Intrinsic::x86_sse_comilt_ss, Intrinsic::x86_sse_ucomilt_ss,
                                           Intrinsic::x86_sse2_comilt_sd, Intrinsic::x86_sse2_ucomilt_sd})
                        .Case("LessThanOrEqual", {Intrinsic::x86_sse_comile_ss, Intrinsic::x86_sse_ucomile_ss,
                                                  Intrinsic::x86_sse2_comile_sd, Intrinsic::x86_sse2_ucomile_sd})
                        .Case("GreaterThan", {Intrinsic::x86_sse_comigt_ss, Intrinsic::x86_sse_ucomigt_ss,
                                              Intrinsic::x86_sse2_comigt_sd, Intrinsic::x86_sse2_ucomigt_sd})
                        .Case("GreaterThanOrEqual", {Intrinsic::x86_sse_comige_ss, Intrinsic::x86_sse_ucomige_ss,
                                                     Intrinsic::x86_sse2_comige_sd, Intrinsic::x86_sse2_ucomige_sd})
                        .Default({});
                Intrinsic::ID id =
                    isSingle ? (unordered ? ids.ucomiss : ids.comiss) : (unordered ? ids.ucomisd : ids.comisd);
                assert(id != Intrinsic::not_intrinsic);
                return builder.CreateTrunc(intrinsic(id, {a, b}), builder.getInt8Ty());
            }
        }

        // Legacy CMPPS and CMPPD encode less-than and less-than-or-equal.
        // Reverse the operands for the corresponding greater-than conditions.
        bool     swap    = predicate.contains("GreaterThan");
        unsigned control = StringSwitch<unsigned>(predicate)
                               .Case("Equal", 0)
                               .Cases({"LessThan", "GreaterThan"}, 1)
                               .Cases({"LessThanOrEqual", "GreaterThanOrEqual"}, 2)
                               .Case("Unordered", 3)
                               .Case("NotEqual", 4)
                               .Cases({"NotLessThan", "NotGreaterThan"}, 5)
                               .Cases({"NotLessThanOrEqual", "NotGreaterThanOrEqual"}, 6)
                               .Case("Ordered", 7)
                               .Default(8);
        assert(control < 8);
        Intrinsic::ID id     = isSingle ? (scalar ? Intrinsic::x86_sse_cmp_ss : Intrinsic::x86_sse_cmp_ps)
                                        : (scalar ? Intrinsic::x86_sse2_cmp_sd : Intrinsic::x86_sse2_cmp_pd);
        Value*        result = intrinsic(id, {swap ? b : a, swap ? a : b, builder.getInt8(static_cast<uint8_t>(control))});
        return scalar && swap ? replaceLow(a, low(result)) : result;
    }

    Value* lowerConversion(Value* a, Value* b)
    {
        StringRef target = method;
        if (target.consume_front("ConvertScalarToVector128"))
        {
            if (b == nullptr)
            {
                return replaceLow(zero(vectorType), a);
            }
            if (target == "Single" && types[1] == "V128Double")
            {
                return intrinsic(Intrinsic::x86_sse2_cvtsd2ss, {a, b});
            }
            Value* scalar = types[1] == "V128Single" ? builder.CreateFPExt(low(b), elementType)
                                                     : builder.CreateSIToFP(b, elementType);
            return replaceLow(a, scalar);
        }

        target.consume_front("ConvertTo");
        bool truncate = target.consume_back("WithTruncation");
        if (target.consume_front("Vector128"))
        {
            Type*    destination       = getElementType(target);
            unsigned count             = 128 / destination->getScalarSizeInBits();
            auto*    destinationVector = FixedVectorType::get(destination, count);
            if (family == "Sse41")
            {
                // Only load the source elements that the widening instruction consumes.
                SmallVector<int, 8> mask;
                for (unsigned i = 0; i < count; i++)
                {
                    mask.push_back(i);
                }
                Value* source = types[0].starts_with("P")
                                    ? builder.CreateAlignedLoad(FixedVectorType::get(elementType, count), a, Align(1))
                                    : builder.CreateShuffleVector(a, mask);
                return builder.CreateIntCast(source, destinationVector, !isUnsigned);
            }
            if (target == "Double")
            {
                Value* source = builder.CreateShuffleVector(a, {0, 1});
                return isFloating ? builder.CreateFPExt(source, destinationVector)
                                  : builder.CreateSIToFP(source, destinationVector);
            }
            if (target == "Single")
            {
                return isFloating ? intrinsic(Intrinsic::x86_sse2_cvtpd2ps, {a})
                                  : builder.CreateSIToFP(a, destinationVector);
            }
            Intrinsic::ID id = isSingle ? (truncate ? Intrinsic::x86_sse2_cvttps2dq : Intrinsic::x86_sse2_cvtps2dq)
                                        : (truncate ? Intrinsic::x86_sse2_cvttpd2dq : Intrinsic::x86_sse2_cvtpd2dq);
            return intrinsic(id, {a});
        }
        if (!isFloating)
        {
            return low(a);
        }
        if (target == "Int64")
        {
            Intrinsic::ID id = isSingle ? (truncate ? Intrinsic::x86_sse_cvttss2si64 : Intrinsic::x86_sse_cvtss2si64)
                                        : (truncate ? Intrinsic::x86_sse2_cvttsd2si64 : Intrinsic::x86_sse2_cvtsd2si64);
            return intrinsic(id, {a});
        }
        Intrinsic::ID id = isSingle ? (truncate ? Intrinsic::x86_sse_cvttss2si : Intrinsic::x86_sse_cvtss2si)
                                    : (truncate ? Intrinsic::x86_sse2_cvttsd2si : Intrinsic::x86_sse2_cvtsd2si);
        return intrinsic(id, {a});
    }

    Value* lowerShuffle(Value* a, Value* b, Value* c)
    {
        if (family == "Ssse3")
        {
            return intrinsic(Intrinsic::x86_ssse3_pshuf_b_128, {a, b});
        }
        bool     half    = method != "Shuffle";
        unsigned count   = half ? lanes / 2 : lanes;
        unsigned first   = method == "ShuffleHigh" ? count : 0;
        Value*   control = c != nullptr ? c : b;
        Value*   result  = half ? a : PoisonValue::get(vectorType);
        for (unsigned i = 0; i < count; i++)
        {
            Value* index  = builder.CreateAdd(selectLane(control, i * Log2_32(count), count), builder.getInt8(static_cast<uint8_t>(first)));
            Value* source = c != nullptr && i >= count / 2 ? b : a;
            result        = builder.CreateInsertElement(result, builder.CreateExtractElement(source, index), i + first);
        }
        return result;
    }

    Value* lowerShift(Value* a, Value* b)
    {
        bool left = method.starts_with("ShiftLeft");
        if (method.ends_with("128BitLane"))
        {
            auto*  bits   = builder.getInt128Ty();
            Value* count  = builder.CreateZExt(builder.CreateAnd(b, 15), bits);
            Value* shift  = builder.CreateShl(count, 3);
            Value* data   = builder.CreateBitCast(a, bits);
            Value* result = left ? builder.CreateShl(data, shift) : builder.CreateLShr(data, shift);
            return builder.CreateSelect(builder.CreateICmpULT(b, builder.getInt8(16)), result, zero(bits));
        }

        struct ShiftIds
        {
            Intrinsic::ID word, dword, qword;
        };
        bool     immediate = b->getType()->isIntegerTy();
        ShiftIds ids;
        if (left)
        {
            ids = immediate
                      ? ShiftIds{Intrinsic::x86_sse2_pslli_w, Intrinsic::x86_sse2_pslli_d, Intrinsic::x86_sse2_pslli_q}
                      : ShiftIds{Intrinsic::x86_sse2_psll_w, Intrinsic::x86_sse2_psll_d, Intrinsic::x86_sse2_psll_q};
        }
        else if (method == "ShiftRightArithmetic")
        {
            ids = immediate
                      ? ShiftIds{Intrinsic::x86_sse2_psrai_w, Intrinsic::x86_sse2_psrai_d, Intrinsic::not_intrinsic}
                      : ShiftIds{Intrinsic::x86_sse2_psra_w, Intrinsic::x86_sse2_psra_d, Intrinsic::not_intrinsic};
        }
        else
        {
            ids = immediate
                      ? ShiftIds{Intrinsic::x86_sse2_psrli_w, Intrinsic::x86_sse2_psrli_d, Intrinsic::x86_sse2_psrli_q}
                      : ShiftIds{Intrinsic::x86_sse2_psrl_w, Intrinsic::x86_sse2_psrl_d, Intrinsic::x86_sse2_psrl_q};
        }
        return intrinsic(width == 16   ? ids.word
                         : width == 32 ? ids.dword
                                       : ids.qword,
                         {a, immediate ? builder.CreateZExt(b, builder.getInt32Ty()) : b});
    }

    Value* lowerAlignRight(Value* a, Value* b, Value* control)
    {
        // Each byte comes from the concatenation of right and left, or is zero.
        auto* byteVector = FixedVectorType::get(builder.getInt8Ty(), 16);
        // Build byte indices with enough room for every valid offset and a zeroing sentinel.
        Value* clamped = builder.CreateBinaryIntrinsic(Intrinsic::umin, control, builder.getInt8(32));
        SmallVector<Constant*, 16> indices;
        for (unsigned i = 0; i < 16; i++)
        {
            indices.push_back(builder.getInt8(static_cast<uint8_t>(i)));
        }
        Value* index = builder.CreateAdd(builder.CreateVectorSplat(16, clamped), ConstantVector::get(indices));
        auto   splat = [&](unsigned value) {
            return builder.CreateVectorSplat(16, builder.getInt8(static_cast<uint8_t>(value)));
        };
        Value* useRight  = builder.CreateICmpULT(index, splat(16));
        Value* useLeft   = builder.CreateAnd(builder.CreateNot(useRight), builder.CreateICmpULT(index, splat(32)));
        Value* leftMask  = builder.CreateSelect(useLeft, index, splat(0x80));
        Value* rightMask = builder.CreateSelect(useRight, index, splat(0x80));
        return builder.CreateOr(intrinsic(Intrinsic::x86_ssse3_pshuf_b_128,
                                          {builder.CreateBitCast(a, byteVector), leftMask}),
                                intrinsic(Intrinsic::x86_ssse3_pshuf_b_128,
                                          {builder.CreateBitCast(b, byteVector), rightMask}));
    }

    Value* lowerSse41(Value* a, Value* b, Value* c)
    {
        if (method == "Blend")
        {
            return builder.CreateSelect(controlMask(c), b, a);
        }
        if (method == "BlendVariable")
        {
            if (isFloating)
            {
                return intrinsic(isSingle ? Intrinsic::x86_sse41_blendvps : Intrinsic::x86_sse41_blendvpd, {a, b, c});
            }
            return intrinsic(Intrinsic::x86_sse41_pblendvb,
                             {bitcastVector(a, 8), bitcastVector(b, 8), bitcastVector(c, 8)});
        }
        if (method == "DotProduct")
        {
            // DPPS and DPPD take an immediate. Exclude both operands before the
            // multiplication so masked NaNs and infinities produce positive zero.
            Value* inputs = controlMask(c, 4);
            Value* result =
                intrinsic(isSingle ? Intrinsic::x86_sse41_dpps : Intrinsic::x86_sse41_dppd,
                          {builder.CreateSelect(inputs, a, zero(vectorType)),
                           builder.CreateSelect(inputs, b, zero(vectorType)), builder.getInt8(isSingle ? 0xFF : 0x33)});
            return builder.CreateSelect(controlMask(c), result, zero(vectorType));
        }
        if (method == "MinHorizontal")
        {
            return intrinsic(Intrinsic::x86_sse41_phminposuw, {a});
        }
        if (method == "MultipleSumAbsoluteDifferences")
        {
            // MPSADBW uses only the low three bits, and LLVM requires them as an immediate.
            Value* control = builder.CreateAnd(c, 7);
            Value* result  = intrinsic(Intrinsic::x86_sse41_mpsadbw, {a, b, builder.getInt8(0)});
            for (unsigned i = 1; i < 8; i++)
            {
                Value* candidate = intrinsic(Intrinsic::x86_sse41_mpsadbw, {a, b, builder.getInt8(static_cast<uint8_t>(i))});
                result = builder.CreateSelect(builder.CreateICmpEQ(control, builder.getInt8(static_cast<uint8_t>(i))), candidate, result);
            }
            return result;
        }
        if (method.starts_with("Test"))
        {
            Intrinsic::ID id = StringSwitch<Intrinsic::ID>(method)
                                   .Case("TestC", Intrinsic::x86_sse41_ptestc)
                                   .Case("TestZ", Intrinsic::x86_sse41_ptestz)
                                   .Case("TestNotZAndNotC", Intrinsic::x86_sse41_ptestnzc)
                                   .Default(Intrinsic::not_intrinsic);
            return builder.CreateTrunc(intrinsic(id, {bitcastVector(a, 64), bitcastVector(b, 64)}),
                                       builder.getInt8Ty());
        }
        StringRef rounding = method;
        bool      scalar   = rounding.consume_back("Scalar");
        int       control  = StringSwitch<int>(rounding)
                          .Case("RoundToNearestInteger", 0)
                          .Cases({"Floor", "RoundToNegativeInfinity"}, 1)
                          .Cases({"Ceiling", "RoundToPositiveInfinity"}, 2)
                          .Case("RoundToZero", 3)
                          .Case("RoundCurrentDirection", 4)
                          .Default(-1);
        if (control >= 0)
        {
            if (scalar)
            {
                return intrinsic(isSingle ? Intrinsic::x86_sse41_round_ss : Intrinsic::x86_sse41_round_sd,
                                 {a, b != nullptr ? b : a, builder.getInt32(control)});
            }
            return intrinsic(isSingle ? Intrinsic::x86_sse41_round_ps : Intrinsic::x86_sse41_round_pd,
                             {a, builder.getInt32(control)});
        }
        return nullptr;
    }

    Value* lowerOperation(Value* a, Value* b, Value* c);

public:
    SseLowering(IRBuilder<>& builder)
        : builder(builder)
    {
    }

    Value* lower(StringRef op, ArrayRef<Value*> args)
    {
        std::tie(family, op) = op.split('_');
        op.consume_front("X64_");
        std::tie(method, op) = op.split('_');
        if (args.empty() || args.size() > 4)
        {
            return nullptr;
        }
        Value* values[3] = {};
        for (unsigned i = 0; i < args.size() - 1; i++)
        {
            std::tie(types[i], op) = op.split('_');
            Type* storageType      = getStorageType(types[i]);
            if (storageType == nullptr)
            {
                return nullptr;
            }
            values[i] = builder.CreateAlignedLoad(storageType, args[i + 1], Align(1));
        }
        if (!op.empty())
        {
            return nullptr;
        }
        elementType           = getElementType(types[0]);
        width                 = elementType != nullptr ? elementType->getScalarSizeInBits() : 0;
        lanes                 = width != 0 ? 128 / width : 0;
        vectorType            = lanes != 0 ? FixedVectorType::get(elementType, lanes) : nullptr;
        isSingle              = elementType == builder.getFloatTy();
        isFloating            = isSingle || elementType == builder.getDoubleTy();
        StringRef elementName = types[0];
        if (!elementName.consume_front("V128"))
        {
            elementName.consume_front("P");
        }
        isUnsigned = elementName == "Byte" || elementName.starts_with("U");

        Value* result = lowerOperation(values[0], values[1], values[2]);
        if (result == nullptr || result->getType()->isVoidTy())
        {
            return result;
        }
        assert(args[0] != nullptr && !isa<ConstantPointerNull>(args[0]));
        return builder.CreateAlignedStore(result, args[0], Align(1));
    }
};

Value* SseLowering::lowerOperation(Value* a, Value* b, Value* c)
{
    if (method.starts_with("Load") || method.starts_with("Store") || method.starts_with("Prefetch") ||
        method == "MaskMove" || method == "MemoryFence")
    {
        return lowerMemory(a, b, c);
    }
    if (method.starts_with("Convert"))
    {
        return lowerConversion(a, b);
    }
    if (method.starts_with("Compare"))
    {
        return lowerCompare(method.drop_front(7), a, b);
    }
    if (method.starts_with("Shuffle"))
    {
        return lowerShuffle(a, b, c);
    }
    if (method.starts_with("Shift"))
    {
        return lowerShift(a, b);
    }
    if (method == "And" || method == "AndNot" || method == "Or" || method == "Xor")
    {
        Value* left  = bitcastVector(a, width);
        Value* right = bitcastVector(b, width);
        if (method == "AndNot")
        {
            left = builder.CreateNot(left);
        }
        Instruction::BinaryOps opcode = method == "Or"    ? Instruction::Or
                                        : method == "Xor" ? Instruction::Xor
                                                          : Instruction::And;
        return builder.CreateBinOp(opcode, left, right);
    }
    if (method == "AddSaturate" || method == "SubtractSaturate")
    {
        Intrinsic::ID id = method == "AddSaturate" ? (isUnsigned ? Intrinsic::uadd_sat : Intrinsic::sadd_sat)
                                                   : (isUnsigned ? Intrinsic::usub_sat : Intrinsic::ssub_sat);
        return builder.CreateBinaryIntrinsic(id, a, b);
    }
    if (method == "Abs")
    {
        // The signed minimum value is unchanged by the hardware instruction.
        return builder.CreateBinaryIntrinsic(Intrinsic::abs, a, builder.getFalse());
    }
    if (method == "AlignRight")
    {
        return lowerAlignRight(a, b, c);
    }
    if (method == "UnpackHigh" || method == "UnpackLow")
    {
        SmallVector<int, 16> mask;
        unsigned             start = method == "UnpackHigh" ? lanes / 2 : 0;
        for (unsigned i = start; i < start + lanes / 2; i++)
        {
            mask.push_back(i);
            mask.push_back(i + lanes);
        }
        return builder.CreateShuffleVector(a, b, mask);
    }
    if (method == "Extract")
    {
        return builder.CreateExtractElement(a, selectLane(b, 0, lanes));
    }
    if (method == "Insert")
    {
        if (isSingle)
        {
            Value* element  = builder.CreateExtractElement(b, selectLane(c, 6, 4));
            Value* inserted = builder.CreateInsertElement(a, element, selectLane(c, 4, 4));
            return builder.CreateSelect(controlMask(c), zero(vectorType), inserted);
        }
        return builder.CreateInsertElement(a, b, selectLane(c, 0, lanes));
    }
    if (method == "MoveHighToLow")
    {
        return builder.CreateShuffleVector(a, b, {6, 7, 2, 3});
    }
    if (method == "MoveLowToHigh")
    {
        return builder.CreateShuffleVector(a, b, {0, 1, 4, 5});
    }
    if (method == "MoveAndDuplicate")
    {
        return builder.CreateShuffleVector(a, {0, 0});
    }
    if (method == "MoveHighAndDuplicate")
    {
        return builder.CreateShuffleVector(a, {1, 1, 3, 3});
    }
    if (method == "MoveLowAndDuplicate")
    {
        return builder.CreateShuffleVector(a, {0, 0, 2, 2});
    }
    if (method == "MoveMask")
    {
        Intrinsic::ID id = isSingle     ? Intrinsic::x86_sse_movmsk_ps
                           : isFloating ? Intrinsic::x86_sse2_movmsk_pd
                                        : Intrinsic::x86_sse2_pmovmskb_128;
        return intrinsic(id, {a});
    }
    if (method == "MoveScalar")
    {
        return b != nullptr ? replaceLow(a, low(b)) : replaceLow(zero(vectorType), low(a));
    }
    if (method == "AddSubtract")
    {
        return intrinsic(isSingle ? Intrinsic::x86_sse3_addsub_ps : Intrinsic::x86_sse3_addsub_pd, {a, b});
    }
    if (method == "HorizontalAdd" || method == "HorizontalSubtract")
    {
        bool          add = method == "HorizontalAdd";
        Intrinsic::ID id =
            isFloating ? (isSingle ? (add ? Intrinsic::x86_sse3_hadd_ps : Intrinsic::x86_sse3_hsub_ps)
                                   : (add ? Intrinsic::x86_sse3_hadd_pd : Intrinsic::x86_sse3_hsub_pd))
                       : (width == 16 ? (add ? Intrinsic::x86_ssse3_phadd_w_128 : Intrinsic::x86_ssse3_phsub_w_128)
                                      : (add ? Intrinsic::x86_ssse3_phadd_d_128 : Intrinsic::x86_ssse3_phsub_d_128));
        return intrinsic(id, {a, b});
    }
    if (method == "Multiply")
    {
        if (isFloating)
        {
            return builder.CreateFMul(a, b);
        }
        // PMULUDQ and PMULDQ consume the even-numbered 32-bit lanes.
        auto*  doublewords = FixedVectorType::get(builder.getInt64Ty(), 2);
        Value* left        = builder.CreateIntCast(builder.CreateShuffleVector(a, {0, 2}), doublewords, !isUnsigned);
        Value* right       = builder.CreateIntCast(builder.CreateShuffleVector(b, {0, 2}), doublewords, !isUnsigned);
        return builder.CreateMul(left, right);
    }
    if (method == "MultiplyLow")
    {
        return builder.CreateMul(a, b);
    }
    if (method == "MultiplyHigh")
    {
        return intrinsic(isUnsigned ? Intrinsic::x86_sse2_pmulhu_w : Intrinsic::x86_sse2_pmulh_w, {a, b});
    }
    if (method == "MultiplyAddAdjacent")
    {
        return intrinsic(family == "Ssse3" ? Intrinsic::x86_ssse3_pmadd_ub_sw_128 : Intrinsic::x86_sse2_pmadd_wd,
                         {a, b});
    }
    if (method == "Sign")
    {
        Intrinsic::ID id = width == 8    ? Intrinsic::x86_ssse3_psign_b_128
                           : width == 16 ? Intrinsic::x86_ssse3_psign_w_128
                                         : Intrinsic::x86_ssse3_psign_d_128;
        return intrinsic(id, {a, b});
    }
    if (method == "Average")
    {
        return intrinsic(width == 8 ? Intrinsic::x86_sse2_pavg_b : Intrinsic::x86_sse2_pavg_w, {a, b});
    }
    if (method == "PackSignedSaturate")
    {
        return intrinsic(width == 16 ? Intrinsic::x86_sse2_packsswb_128 : Intrinsic::x86_sse2_packssdw_128, {a, b});
    }
    if (method == "PackUnsignedSaturate")
    {
        return intrinsic(width == 16 ? Intrinsic::x86_sse2_packuswb_128 : Intrinsic::x86_sse41_packusdw, {a, b});
    }
    Intrinsic::ID binaryId = StringSwitch<Intrinsic::ID>(method)
                                 .Case("HorizontalAddSaturate", Intrinsic::x86_ssse3_phadd_sw_128)
                                 .Case("HorizontalSubtractSaturate", Intrinsic::x86_ssse3_phsub_sw_128)
                                 .Case("MultiplyHighRoundScale", Intrinsic::x86_ssse3_pmul_hr_sw_128)
                                 .Case("SumAbsoluteDifferences", Intrinsic::x86_sse2_psad_bw)
                                 .Default(Intrinsic::not_intrinsic);
    if (binaryId != Intrinsic::not_intrinsic)
    {
        return intrinsic(binaryId, {a, b});
    }

    StringRef operation = method;
    bool      scalar    = operation.consume_back("Scalar");
    if (operation == "Add" || operation == "Subtract" || operation == "Multiply" || operation == "Divide")
    {
        Value*                 left   = scalar ? low(a) : a;
        Value*                 right  = scalar ? low(b) : b;
        Instruction::BinaryOps opcode = isFloating ? StringSwitch<Instruction::BinaryOps>(operation)
                                                         .Case("Add", Instruction::FAdd)
                                                         .Case("Subtract", Instruction::FSub)
                                                         .Case("Multiply", Instruction::FMul)
                                                         .Default(Instruction::FDiv)
                                        : operation == "Add" ? Instruction::Add
                                                             : Instruction::Sub;
        Value*                 result = builder.CreateBinOp(opcode, left, right);
        return scalar ? replaceLow(a, result) : result;
    }
    if (operation == "Max" || operation == "Min")
    {
        bool max = operation == "Max";
        if (!isFloating)
        {
            Intrinsic::ID id = max ? (isUnsigned ? Intrinsic::umax : Intrinsic::smax)
                                   : (isUnsigned ? Intrinsic::umin : Intrinsic::smin);
            return builder.CreateBinaryIntrinsic(id, a, b);
        }
        Intrinsic::ID id = isSingle ? (scalar ? (max ? Intrinsic::x86_sse_max_ss : Intrinsic::x86_sse_min_ss)
                                              : (max ? Intrinsic::x86_sse_max_ps : Intrinsic::x86_sse_min_ps))
                                    : (scalar ? (max ? Intrinsic::x86_sse2_max_sd : Intrinsic::x86_sse2_min_sd)
                                              : (max ? Intrinsic::x86_sse2_max_pd : Intrinsic::x86_sse2_min_pd));
        return intrinsic(id, {a, b});
    }
    if (operation == "Sqrt")
    {
        Value* operand = scalar ? low(b != nullptr ? b : a) : a;
        Value* result  = builder.CreateUnaryIntrinsic(Intrinsic::sqrt, operand);
        return scalar ? replaceLow(a, result) : result;
    }
    if (operation == "Reciprocal" || operation == "ReciprocalSqrt")
    {
        Intrinsic::ID id     = operation == "Reciprocal"
                                   ? (scalar ? Intrinsic::x86_sse_rcp_ss : Intrinsic::x86_sse_rcp_ps)
                                   : (scalar ? Intrinsic::x86_sse_rsqrt_ss : Intrinsic::x86_sse_rsqrt_ps);
        Value*        result = intrinsic(id, {b != nullptr ? b : a});
        return b != nullptr ? replaceLow(a, low(result)) : result;
    }
    return family == "Sse41" ? lowerSse41(a, b, c) : nullptr;
}

} // namespace

static llvm::Value* lowerSse(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> args)
{
    return SseLowering(builder).lower(op, args);
}

#endif // LLVMSSE_H
