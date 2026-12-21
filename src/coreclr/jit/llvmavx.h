// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVMAVX_H
#define LLVMAVX_H

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/MDBuilder.h"

namespace llvmavx
{
using namespace llvm;

struct Arguments
{
    StringRef name;
    SmallVector<StringRef, 5> types;
    SmallVector<Value*, 5> values;

    static Type* elementType(IRBuilder<>& builder, StringRef type)
    {
        return StringSwitch<Type*>(type)
            .Cases({"Byte", "SByte", "FloatComparisonMode"}, builder.getInt8Ty())
            .Cases({"Int16", "UInt16"}, builder.getInt16Ty())
            .Cases({"Int32", "UInt32"}, builder.getInt32Ty())
            .Cases({"Int64", "UInt64"}, builder.getInt64Ty())
            .Case("Single", builder.getFloatTy())
            .Case("Double", builder.getDoubleTy())
            .Default(nullptr);
    }

    Arguments(IRBuilder<>& builder, StringRef encoding, ArrayRef<Value*> storage)
    {
        encoding = encoding.split('_').second;
        encoding.consume_front("X64_");
        auto method = encoding.split('_');
        name = method.first;
        method.second.split(types, '_', -1, false);
        assert(storage.size() == types.size() + 1);
        for (auto [index, type] : enumerate(types))
        {
            Type* valueType;
            if (type.consume_front("P"))
            {
                valueType = builder.getPtrTy();
            }
            else if (type.starts_with("V128") || type.starts_with("V256"))
            {
                unsigned width = type.starts_with("V128") ? 128 : 256;
                Type* element = elementType(builder, type.drop_front(4));
                valueType = FixedVectorType::get(element, width / element->getScalarSizeInBits());
            }
            else
            {
                valueType = elementType(builder, type);
            }
            values.push_back(builder.CreateAlignedLoad(valueType, storage[index + 1], Align(1)));
        }
    }

    StringRef elementName(unsigned index) const
    {
        StringRef type = types[index];
        if (type.consume_front("P"))
        {
            return type;
        }
        return type.starts_with("V") ? type.drop_front(4) : type;
    }

    bool isSigned(unsigned index) const
    {
        StringRef type = elementName(index);
        return type.starts_with("Int") || type == "SByte";
    }

    Value* operator[](unsigned index) const
    {
        return values[index];
    }
};

static FixedVectorType* vectorType(Value* value)
{
    return cast<FixedVectorType>(value->getType());
}

static FixedVectorType* vectorType(Type* element, unsigned width)
{
    return FixedVectorType::get(element, width / element->getScalarSizeInBits());
}

static FixedVectorType* integerVectorType(IRBuilder<>& builder, Value* value)
{
    auto* type = vectorType(value);
    return FixedVectorType::get(builder.getIntNTy(type->getScalarSizeInBits()), type->getNumElements());
}

static Constant* splat(FixedVectorType* type, uint64_t value)
{
    return ConstantVector::getSplat(type->getElementCount(), ConstantInt::get(type->getElementType(), value));
}

static Value* controlBit(IRBuilder<>& builder, Value* control, unsigned bit)
{
    return builder.CreateIsNotNull(builder.CreateAnd(control, 1ULL << bit));
}

static Value* controlField(IRBuilder<>& builder, Value* control, unsigned offset, unsigned mask)
{
    return builder.CreateAnd(builder.CreateLShr(control, offset), mask);
}

// Build a fixed shuffle whenever the control is visible as a constant.
// Dynamic controls use bounded element indices so every byte is defined.
template <typename GetIndex>
static Value* shuffle(IRBuilder<>& builder, Value* left, Value* right, unsigned lanes, GetIndex getIndex)
{
    SmallVector<int, 32> mask;
    SmallVector<Value*, 32> indices;
    for (unsigned lane = 0; lane < lanes; lane++)
    {
        Value* index = getIndex(lane);
        indices.push_back(index);
        if (auto* constant = dyn_cast<ConstantInt>(index))
        {
            mask.push_back(static_cast<int>(constant->getZExtValue()));
        }
    }
    if (mask.size() == lanes)
    {
        return builder.CreateShuffleVector(left, right, mask);
    }

    unsigned inputLanes = vectorType(left)->getNumElements();
    if (left != right)
    {
        SmallVector<int, 32> concat;
        for (unsigned lane = 0; lane < 2 * inputLanes; lane++)
        {
            concat.push_back(lane);
        }
        left = builder.CreateShuffleVector(left, right, concat);
    }
    Value* result = PoisonValue::get(FixedVectorType::get(vectorType(left)->getElementType(), lanes));
    for (unsigned lane = 0; lane < lanes; lane++)
    {
        result = builder.CreateInsertElement(result, builder.CreateExtractElement(left, indices[lane]), lane);
    }
    return result;
}

// LLVM x86 immediates must be constant. Put the instruction in each case so
// only the chosen comparison or memory operation executes.
template <typename EmitCase>
static Value* immediateSwitch(IRBuilder<>& builder, Type* type, Value* control, ArrayRef<unsigned> cases,
                              EmitCase emitCase)
{
    if (auto* constant = dyn_cast<ConstantInt>(control))
    {
        return emitCase(static_cast<unsigned>(constant->getZExtValue()));
    }

    llvm::BasicBlock* current = builder.GetInsertBlock();
    Function* function = current->getParent();
    llvm::BasicBlock* continuation;
    if (builder.GetInsertPoint() == current->end())
    {
        continuation = llvm::BasicBlock::Create(builder.getContext(), "avx.merge", function, current->getNextNode());
    }
    else
    {
        continuation = current->splitBasicBlock(builder.GetInsertPoint(), "avx.merge");
        current->getTerminator()->eraseFromParent();
        builder.SetInsertPoint(current);
    }

    llvm::BasicBlock* invalid = llvm::BasicBlock::Create(builder.getContext(), "avx.invalid", function, continuation);
    auto* dispatch = builder.CreateSwitch(control, invalid, static_cast<unsigned>(cases.size()));
    builder.SetInsertPoint(invalid);
    builder.CreateUnreachable();

    auto* result = PHINode::Create(type, static_cast<unsigned>(cases.size()), "avx.result");
    for (unsigned index : cases)
    {
        llvm::BasicBlock* block = llvm::BasicBlock::Create(builder.getContext(), "avx.case", function, continuation);
        builder.SetInsertPoint(block);
        Value* value = emitCase(index);
        result->addIncoming(value, block);
        builder.CreateBr(continuation);
        dispatch->addCase(ConstantInt::get(cast<IntegerType>(control->getType()), index), block);
    }
    builder.SetInsertPoint(continuation, continuation->begin());
    builder.Insert(result);
    return result;
}

static Value* bitwise(IRBuilder<>& builder, StringRef name, Value* left, Value* right)
{
    auto* type = integerVectorType(builder, left);
    Value* a = builder.CreateBitCast(left, type);
    Value* b = builder.CreateBitCast(right, type);
    Value* result;
    if (name == "AndNot")
    {
        result = builder.CreateAnd(builder.CreateNot(a), b);
    }
    else if (name == "And")
    {
        result = builder.CreateAnd(a, b);
    }
    else if (name == "Or")
    {
        result = builder.CreateOr(a, b);
    }
    else
    {
        assert(name == "Xor");
        result = builder.CreateXor(a, b);
    }
    return builder.CreateBitCast(result, left->getType());
}

static Value* broadcast(IRBuilder<>& builder, const Arguments& args)
{
    Type* element = Arguments::elementType(builder, args.elementName(0));
    if (args.name == "BroadcastVector128ToVector256")
    {
        auto* type = vectorType(element, 128);
        Value* value = builder.CreateAlignedLoad(type, args[0], Align(1));
        SmallVector<int, 32> mask;
        for (unsigned lane = 0; lane < 2 * type->getNumElements(); lane++)
        {
            mask.push_back(lane % type->getNumElements());
        }
        return builder.CreateShuffleVector(value, mask);
    }
    Value* scalar = args[0]->getType()->isPointerTy()
                        ? builder.CreateAlignedLoad(element, args[0], Align(1))
                        : builder.CreateExtractElement(args[0], uint64_t(0));
    unsigned width = args.name == "BroadcastScalarToVector128" ? 128 : 256;
    return builder.CreateVectorSplat(width / element->getScalarSizeInBits(), scalar);
}

static Value* blend(IRBuilder<>& builder, Value* left, Value* right, Value* control, unsigned maskPeriod)
{
    unsigned lanes = vectorType(left)->getNumElements();
    // Test all control bits in parallel, repeating the mask in each 128-bit lane for VPBLENDW.
    auto* element = builder.getIntNTy(vectorType(left)->getScalarSizeInBits());
    SmallVector<Constant*, 16> bits;
    for (unsigned lane = 0; lane < lanes; lane++)
        bits.push_back(ConstantInt::get(element, 1ULL << (lane % maskPeriod)));
    Value* controls = builder.CreateVectorSplat(lanes, builder.CreateZExtOrTrunc(control, element));
    Value* mask = builder.CreateIsNotNull(builder.CreateAnd(controls, ConstantVector::get(bits)));
    return builder.CreateSelect(mask, right, left);
}

static Value* extractHalf(IRBuilder<>& builder, Value* value, bool upper)
{
    unsigned lanes = vectorType(value)->getNumElements() / 2;
    return builder.CreateExtractVector(FixedVectorType::get(vectorType(value)->getElementType(), lanes), value,
                                       upper ? lanes : 0);
}

static Value* moveHalf(IRBuilder<>& builder, const Arguments& args)
{
    bool extract = args.name == "ExtractVector128";
    Value* high = controlBit(builder, args[extract ? 1 : 2], 0);
    if (extract)
    {
        return builder.CreateSelect(high, extractHalf(builder, args[0], true), extractHalf(builder, args[0], false));
    }
    unsigned lanes = vectorType(args[1])->getNumElements();
    return builder.CreateSelect(high, builder.CreateInsertVector(args[0]->getType(), args[0], args[1], lanes),
                                builder.CreateInsertVector(args[0]->getType(), args[0], args[1], uint64_t(0)));
}

static Value* permuteHalves(IRBuilder<>& builder, Value* left, Value* right, Value* control)
{
    // Bits [1:0] and [5:4] choose a half. Bits 3 and 7 zero the corresponding half.
    auto* type = FixedVectorType::get(builder.getInt64Ty(), 4);
    Value* halves[] = {builder.CreateBitCast(left, type), builder.CreateBitCast(right, type)};
    Value* result = PoisonValue::get(type);
    for (unsigned half = 0; half < 2; half++)
    {
        unsigned offset = half * 4;
        Value* source = builder.CreateSelect(controlBit(builder, control, offset + 1), halves[1], halves[0]);
        // Select a whole half so a variable control never needs indexed stack loads.
        Value* value = builder.CreateSelect(controlBit(builder, control, offset),
                                            extractHalf(builder, source, true), extractHalf(builder, source, false));
        Value* zero = controlBit(builder, control, offset + 3);
        value = builder.CreateSelect(zero, Constant::getNullValue(value->getType()), value);
        result = builder.CreateInsertVector(type, result, value, half * 2);
    }
    return builder.CreateBitCast(result, left->getType());
}

static Value* unpack(IRBuilder<>& builder, Value* left, Value* right, bool high)
{
    unsigned lanes = vectorType(left)->getNumElements();
    unsigned half = lanes / 2;
    SmallVector<int, 32> mask;
    for (unsigned cluster = 0; cluster < lanes; cluster += half)
    {
        unsigned first = cluster + (high ? half / 2 : 0);
        for (unsigned lane = first; lane < first + half / 2; lane++)
        {
            mask.push_back(lane);
            mask.push_back(lane + lanes);
        }
    }
    return builder.CreateShuffleVector(left, right, mask);
}

static Intrinsic::ID fpWidthIntrinsic(Value* value,
                                     Intrinsic::ID ps128,
                                     Intrinsic::ID pd128,
                                     Intrinsic::ID ps256,
                                     Intrinsic::ID pd256)
{
    bool isDouble = vectorType(value)->getElementType()->isDoubleTy();
    if (value->getType()->getPrimitiveSizeInBits() == 128)
    {
        return isDouble ? pd128 : ps128;
    }
    return isDouble ? pd256 : ps256;
}

static Value* lower(IRBuilder<>& builder, const Arguments& args)
{
    using namespace Intrinsic;
    StringRef name = args.name;
    Value* left = args[0];
    bool isDouble = args.elementName(0) == "Double";
    auto call = [&](Intrinsic::ID id) { return builder.CreateIntrinsic(id, {}, args.values); };

    if (name == "Add")
        return builder.CreateFAdd(left, args[1]);
    if (name == "Subtract")
        return builder.CreateFSub(left, args[1]);
    if (name == "Multiply")
        return builder.CreateFMul(left, args[1]);
    if (name == "Divide")
        return builder.CreateFDiv(left, args[1]);
    if (name == "Sqrt")
        return builder.CreateIntrinsic(Intrinsic::sqrt, {left->getType()}, {left});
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
    if (name == "PermuteVar")
        return call(fpWidthIntrinsic(left, x86_avx_vpermilvar_ps, x86_avx_vpermilvar_pd,
                                     x86_avx_vpermilvar_ps_256, x86_avx_vpermilvar_pd_256));

    Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
        .Case("AddSubtract", isDouble ? x86_avx_addsub_pd_256 : x86_avx_addsub_ps_256)
        .Case("BlendVariable", isDouble ? x86_avx_blendv_pd_256 : x86_avx_blendv_ps_256)
        .Case("HorizontalAdd", isDouble ? x86_avx_hadd_pd_256 : x86_avx_hadd_ps_256)
        .Case("HorizontalSubtract", isDouble ? x86_avx_hsub_pd_256 : x86_avx_hsub_ps_256)
        .Case("Max", isDouble ? x86_avx_max_pd_256 : x86_avx_max_ps_256)
        .Case("Min", isDouble ? x86_avx_min_pd_256 : x86_avx_min_ps_256)
        .Case("MoveMask", isDouble ? x86_avx_movmsk_pd_256 : x86_avx_movmsk_ps_256)
        .Case("Reciprocal", x86_avx_rcp_ps_256)
        .Case("ReciprocalSqrt", x86_avx_rsqrt_ps_256)
        .Case("ConvertToVector128Int32", x86_avx_cvt_pd2dq_256)
        .Case("ConvertToVector128Int32WithTruncation", x86_avx_cvtt_pd2dq_256)
        .Case("ConvertToVector128Single", x86_avx_cvt_pd2_ps_256)
        .Case("ConvertToVector256Int32", x86_avx_cvt_ps2dq_256)
        .Case("ConvertToVector256Int32WithTruncation", x86_avx_cvtt_ps2dq_256)
        .Default(not_intrinsic);
    if (id != not_intrinsic)
        return call(id);

    if (name == "ConvertToVector256Double")
    {
        auto* type = vectorType(builder.getDoubleTy(), 256);
        return left->getType()->isIntOrIntVectorTy() ? builder.CreateSIToFP(left, type) : builder.CreateFPExt(left, type);
    }
    if (name == "ConvertToVector256Single")
        return builder.CreateSIToFP(left, vectorType(builder.getFloatTy(), 256));

    if (name.starts_with("Compare"))
    {
        Intrinsic::ID compare = name == "CompareScalar"
            ? (isDouble ? x86_sse2_cmp_sd : x86_sse_cmp_ss)
            : fpWidthIntrinsic(left, x86_sse_cmp_ps, x86_sse2_cmp_pd, x86_avx_cmp_ps_256, x86_avx_cmp_pd_256);
        auto emit = [&](unsigned mode) {
            return builder.CreateIntrinsic(compare, {}, {left, args[1], builder.getInt8(static_cast<uint8_t>(mode))});
        };
        if (name == "Compare" || name == "CompareScalar")
        {
            constexpr unsigned modes[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                          16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
            return immediateSwitch(builder, left->getType(), builder.CreateAnd(args[2], 31), modes, emit);
        }
        unsigned mode = StringSwitch<unsigned>(name)
            .Case("CompareEqual", 0)
            .Case("CompareLessThan", 1)
            .Case("CompareLessThanOrEqual", 2)
            .Case("CompareUnordered", 3)
            .Case("CompareNotEqual", 4)
            .Case("CompareNotLessThan", 5)
            .Case("CompareNotLessThanOrEqual", 6)
            .Case("CompareOrdered", 7)
            .Case("CompareNotGreaterThanOrEqual", 9)
            .Case("CompareNotGreaterThan", 10)
            .Case("CompareGreaterThanOrEqual", 13)
            .Case("CompareGreaterThan", 14)
            .Default(32);
        assert(mode < 32);
        return emit(mode);
    }

    if (name.starts_with("Round") || name == "Floor" || name == "Ceiling")
    {
        unsigned mode = StringSwitch<unsigned>(name)
            .Case("RoundToNearestInteger", 8)
            .Cases({"Floor", "RoundToNegativeInfinity"}, 9)
            .Cases({"Ceiling", "RoundToPositiveInfinity"}, 10)
            .Case("RoundToZero", 11)
            .Case("RoundCurrentDirection", 4)
            .Default(0);
        return builder.CreateIntrinsic(isDouble ? x86_avx_round_pd_256 : x86_avx_round_ps_256,
                                       {}, {left, builder.getInt32(mode)});
    }

    if (name.starts_with("Test"))
    {
        unsigned test = StringSwitch<unsigned>(name).Case("TestC", 0).Case("TestZ", 1).Default(2);
        constexpr Intrinsic::ID tests[][3] = {
            {x86_avx_vtestc_ps, x86_avx_vtestz_ps, x86_avx_vtestnzc_ps},
            {x86_avx_vtestc_pd, x86_avx_vtestz_pd, x86_avx_vtestnzc_pd},
            {x86_avx_vtestc_ps_256, x86_avx_vtestz_ps_256, x86_avx_vtestnzc_ps_256},
            {x86_avx_vtestc_pd_256, x86_avx_vtestz_pd_256, x86_avx_vtestnzc_pd_256},
            {x86_avx_ptestc_256, x86_avx_ptestz_256, x86_avx_ptestnzc_256},
        };
        Value* right = args[1];
        Intrinsic::ID testId = fpWidthIntrinsic(left, tests[0][test], tests[1][test], tests[2][test], tests[3][test]);
        if (left->getType()->isIntOrIntVectorTy())
        {
            auto* type = vectorType(builder.getInt64Ty(), 256);
            left = builder.CreateBitCast(left, type);
            right = builder.CreateBitCast(right, type);
            testId = tests[4][test];
        }
        return builder.CreateZExt(builder.CreateIsNotNull(builder.CreateIntrinsic(testId, {}, {left, right})),
                                  builder.getInt8Ty());
    }

    if (name == "DotProduct")
    {
        if (isa<ConstantInt>(args[2]))
            return call(x86_avx_dp_ps_256);
        // A disabled input pair contributes +0. Zero both factors before
        // multiplication so a disabled NaN or infinity cannot affect the sum.
        Value* zero = Constant::getNullValue(left->getType());
        Value* inputs = builder.CreateLShr(args[2], 4);
        Value* a = blend(builder, zero, left, inputs, 4);
        Value* b = blend(builder, zero, args[1], inputs, 4);
        Value* product = builder.CreateIntrinsic(x86_avx_dp_ps_256, {}, {a, b, builder.getInt8(255)});
        return blend(builder, zero, product, args[2], 4);
    }

    if (name == "Permute" || name == "Shuffle")
    {
        bool twoSources = name == "Shuffle";
        unsigned lanes = vectorType(left)->getNumElements();
        unsigned halfLanes = isDouble ? 2 : 4;
        Value* control = args[twoSources ? 2 : 1];
        return shuffle(builder, left, twoSources ? args[1] : left, lanes, [&](unsigned lane) {
            unsigned laneWithinHalf = lane % halfLanes;
            unsigned offset = isDouble ? lane : 2 * laneWithinHalf;
            unsigned base = lane - laneWithinHalf;
            if (twoSources && laneWithinHalf >= halfLanes / 2)
                base += lanes;
            return builder.CreateAdd(controlField(builder, control, offset, halfLanes - 1), builder.getInt8(static_cast<uint8_t>(base)));
        });
    }

    if (name == "DuplicateEvenIndexed" || name == "DuplicateOddIndexed")
    {
        unsigned odd = name == "DuplicateOddIndexed" ? 1 : 0;
        return shuffle(builder, left, left, vectorType(left)->getNumElements(),
                       [&](unsigned lane) { return builder.getInt32((lane & ~1u) + odd); });
    }

    if (name == "MaskLoad" || name == "MaskStore")
    {
        bool load = name == "MaskLoad";
        Value* mask = builder.CreateBitCast(args[1], integerVectorType(builder, args[1]));
        if (load)
        {
            id = fpWidthIntrinsic(args[1], x86_avx_maskload_ps, x86_avx_maskload_pd,
                                   x86_avx_maskload_ps_256, x86_avx_maskload_pd_256);
            return builder.CreateIntrinsic(id, {}, {left, mask});
        }
        id = fpWidthIntrinsic(args[1], x86_avx_maskstore_ps, x86_avx_maskstore_pd,
                               x86_avx_maskstore_ps_256, x86_avx_maskstore_pd_256);
        return builder.CreateIntrinsic(id, {}, {left, mask, args[2]});
    }

    if (name.starts_with("Load"))
    {
        auto* type = vectorType(Arguments::elementType(builder, args.elementName(0)), 256);
        if (name == "LoadDquVector256")
            return builder.CreateBitCast(call(x86_avx_ldu_dq_256), type);
        return builder.CreateAlignedLoad(type, left, Align(name == "LoadAlignedVector256" ? 32 : 1));
    }
    if (name.starts_with("Store"))
    {
        auto* store = builder.CreateAlignedStore(args[1], left, Align(name == "Store" ? 1 : 32));
        if (name == "StoreAlignedNonTemporal")
            store->setMetadata(LLVMContext::MD_nontemporal,
                               MDNode::get(builder.getContext(), ConstantAsMetadata::get(builder.getInt32(1))));
        return store;
    }
    return nullptr;
}
} // namespace llvmavx

static llvm::Value* lowerAvx(llvm::IRBuilder<>& builder, llvm::StringRef op, llvm::ArrayRef<llvm::Value*> args)
{
    llvm::Value* result = llvmavx::lower(builder, llvmavx::Arguments(builder, op, args));
    return result != nullptr && !result->getType()->isVoidTy()
               ? builder.CreateAlignedStore(result, args[0], llvm::Align(1))
               : result;
}

#endif // LLVMAVX_H
