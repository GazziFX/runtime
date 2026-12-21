// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef LLVM_ARM_CRYPTO_H
#define LLVM_ARM_CRYPTO_H

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicsAArch64.h"

#include <iterator>

namespace
{
using namespace llvm;

class ArmCryptoLowering
{
    IRBuilder<>&              m_builder;
    ArrayRef<Value*>          m_storage;
    SmallVector<StringRef, 4> m_types;

    Value* load(Type* type, unsigned index, unsigned lane = 0)
    {
        // The managed vector is passed by address, so load just the element
        // consumed by the operation.
        Value* ptr = m_storage[index + 1];
        if (lane != 0)
        {
            ptr = m_builder.CreateConstGEP1_32(type, ptr, lane);
        }
        return m_builder.CreateAlignedLoad(type, ptr, Align(1));
    }

    Value* call(Intrinsic::ID id, Type* type)
    {
        if (id == Intrinsic::not_intrinsic)
        {
            return nullptr;
        }
        SmallVector<Value*, 4> values;
        for (unsigned index = 0; index < m_types.size(); index++)
        {
            values.push_back(load(type, index));
        }
        return m_builder.CreateIntrinsic(id, values);
    }

    FixedVectorType* vector(Type* elementType, StringRef type)
    {
        unsigned width = type.starts_with("V128") ? 128 : 64;
        return FixedVectorType::get(elementType, width / elementType->getIntegerBitWidth());
    }

    Value* aes(StringRef name)
    {
        Type* bytes = FixedVectorType::get(m_builder.getInt8Ty(), 16);
        if (name == "PolynomialMultiplyWideningLower" || name == "PolynomialMultiplyWideningUpper")
        {
            unsigned lane = name.ends_with("Upper") ? 1 : 0;
            Type* type = m_builder.getInt64Ty();
            return m_builder.CreateIntrinsic(Intrinsic::aarch64_neon_pmull64,
                                             {load(type, 0, lane), load(type, 1, lane)});
        }

        Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
            .Case("Encrypt", Intrinsic::aarch64_crypto_aese)
            .Case("Decrypt", Intrinsic::aarch64_crypto_aesd)
            .Case("MixColumns", Intrinsic::aarch64_crypto_aesmc)
            .Case("InverseMixColumns", Intrinsic::aarch64_crypto_aesimc)
            .Default(Intrinsic::not_intrinsic);
        return call(id, bytes);
    }

    Value* crc32(StringRef name)
    {
        if (name != "ComputeCrc32" && name != "ComputeCrc32C")
        {
            return nullptr;
        }

        bool castagnoli = name.ends_with("C");
        unsigned bits = StringSwitch<unsigned>(m_types[1])
            .Case("Byte", 8)
            .Case("UInt16", 16)
            .Case("UInt32", 32)
            .Cases({"UInt64", "UIntPtr"}, 64)
            .Default(0);
        Intrinsic::ID id;
        switch (bits)
        {
            case 8:
                id = castagnoli ? Intrinsic::aarch64_crc32cb : Intrinsic::aarch64_crc32b;
                break;
            case 16:
                id = castagnoli ? Intrinsic::aarch64_crc32ch : Intrinsic::aarch64_crc32h;
                break;
            case 32:
                id = castagnoli ? Intrinsic::aarch64_crc32cw : Intrinsic::aarch64_crc32w;
                break;
            case 64:
                id = castagnoli ? Intrinsic::aarch64_crc32cx : Intrinsic::aarch64_crc32x;
                break;
            default:
                return nullptr;
        }

        Type* i32 = m_builder.getInt32Ty();
        Value* data = load(m_builder.getIntNTy(bits), 1);
        if (bits < 32)
        {
            data = m_builder.CreateZExt(data, i32);
        }
        return m_builder.CreateIntrinsic(id, {load(i32, 0), data});
    }

    Value* dotProduct(StringRef name)
    {
        if (name != "DotProduct" && name != "DotProductBySelectedQuadruplet")
        {
            return nullptr;
        }

        Type* i32 = m_builder.getInt32Ty();
        auto* accumulatorType = vector(i32, m_types[0]);
        Type* bytes = vector(m_builder.getInt8Ty(), m_types[1]);
        Value* right;
        if (name == "DotProductBySelectedQuadruplet")
        {
            Value* groups = load(vector(i32, m_types[2]), 2);
            Value* group = m_builder.CreateExtractElement(groups, load(m_builder.getInt8Ty(), 3));
            right = m_builder.CreateBitCast(m_builder.CreateVectorSplat(accumulatorType->getNumElements(), group), bytes);
        }
        else
        {
            right = load(bytes, 2);
        }
        Intrinsic::ID id = m_types[1].ends_with("SByte") ? Intrinsic::aarch64_neon_sdot : Intrinsic::aarch64_neon_udot;
        return m_builder.CreateIntrinsic(id, {accumulatorType, bytes}, {load(accumulatorType, 0), load(bytes, 1), right});
    }

    Value* roundedDoublingMultiply(StringRef name)
    {
        Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
            .Cases({"MultiplyRoundedDoublingAndAddSaturateHigh", "MultiplyRoundedDoublingAndAddSaturateHighScalar",
                    "MultiplyRoundedDoublingBySelectedScalarAndAddSaturateHigh",
                    "MultiplyRoundedDoublingScalarBySelectedScalarAndAddSaturateHigh"}, Intrinsic::aarch64_neon_sqrdmlah)
            .Cases({"MultiplyRoundedDoublingAndSubtractSaturateHigh", "MultiplyRoundedDoublingAndSubtractSaturateHighScalar",
                    "MultiplyRoundedDoublingBySelectedScalarAndSubtractSaturateHigh",
                    "MultiplyRoundedDoublingScalarBySelectedScalarAndSubtractSaturateHigh"}, Intrinsic::aarch64_neon_sqrdmlsh)
            .Default(Intrinsic::not_intrinsic);
        if (id == Intrinsic::not_intrinsic)
        {
            return nullptr;
        }

        Type* element = m_types[0].ends_with("Int16") ? m_builder.getInt16Ty() : m_builder.getInt32Ty();
        auto* type = vector(element, m_types[0]);
        bool scalar = name.ends_with("HighScalar") || name.contains("ScalarBySelected");
        Value* right;
        if (m_types.size() == 4)
        {
            Value* source = load(vector(element, m_types[2]), 2);
            Value* lane = m_builder.CreateExtractElement(source, load(m_builder.getInt8Ty(), 3));
            right = scalar ? lowLane(type, lane) : m_builder.CreateVectorSplat(type->getNumElements(), lane);
        }
        else
        {
            right = scalar ? lowLane(type, load(element, 2)) : load(type, 2);
        }

        Value* addend = scalar ? lowLane(type, load(element, 0)) : load(type, 0);
        Value* left = scalar ? lowLane(type, load(element, 1)) : load(type, 1);
        return m_builder.CreateIntrinsic(id, {type}, {addend, left, right});
    }

    Value* lowLane(Type* vector, Value* scalar)
    {
        return m_builder.CreateInsertElement(Constant::getNullValue(vector), scalar, uint64_t(0));
    }

    Value* sha1(StringRef name)
    {
        Type* i32 = m_builder.getInt32Ty();
        Type* words = FixedVectorType::get(i32, 4);
        if (name == "FixedRotate")
        {
            Value* hash = m_builder.CreateIntrinsic(Intrinsic::aarch64_crypto_sha1h, {load(i32, 0)});
            return lowLane(FixedVectorType::get(i32, 2), hash);
        }

        Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
            .Case("HashUpdateChoose", Intrinsic::aarch64_crypto_sha1c)
            .Case("HashUpdateMajority", Intrinsic::aarch64_crypto_sha1m)
            .Case("HashUpdateParity", Intrinsic::aarch64_crypto_sha1p)
            .Default(Intrinsic::not_intrinsic);
        if (id != Intrinsic::not_intrinsic)
        {
            return m_builder.CreateIntrinsic(id, {load(words, 0), load(i32, 1), load(words, 2)});
        }

        id = StringSwitch<Intrinsic::ID>(name)
            .Case("ScheduleUpdate0", Intrinsic::aarch64_crypto_sha1su0)
            .Case("ScheduleUpdate1", Intrinsic::aarch64_crypto_sha1su1)
            .Default(Intrinsic::not_intrinsic);
        return call(id, words);
    }

    Value* sha256(StringRef name)
    {
        Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
            .Case("HashUpdate1", Intrinsic::aarch64_crypto_sha256h)
            .Case("HashUpdate2", Intrinsic::aarch64_crypto_sha256h2)
            .Case("ScheduleUpdate0", Intrinsic::aarch64_crypto_sha256su0)
            .Case("ScheduleUpdate1", Intrinsic::aarch64_crypto_sha256su1)
            .Default(Intrinsic::not_intrinsic);
        return call(id, FixedVectorType::get(m_builder.getInt32Ty(), 4));
    }

    Value* xorRotateRight(Type* words)
    {
        Value* left = load(words, 0);
        Value* right = load(words, 1);
        Value* count = load(m_builder.getInt8Ty(), 2);
        llvm::BasicBlock* entry = m_builder.GetInsertBlock();
        Function* function = entry->getParent();
        LLVMContext& context = m_builder.getContext();
        llvm::BasicBlock* done = llvm::BasicBlock::Create(context, "xar.done", function);
        if (m_builder.GetInsertPoint() != entry->end())
        {
            done->splice(done->end(), entry, m_builder.GetInsertPoint(), entry->end());
            if (done->getTerminator() != nullptr)
            {
                done->replaceSuccessorsPhiUsesWith(entry, done);
            }
            m_builder.SetInsertPoint(entry);
        }

        // XAR requires an immediate, and the managed body checks the range.
        // LLVM folds the switch to a single instruction for a constant count.
        constexpr unsigned Count = 64;
        llvm::BasicBlock* invalid = llvm::BasicBlock::Create(context, "xar.invalid", function, done);
        SwitchInst* dispatch = m_builder.CreateSwitch(count, invalid, Count);
        m_builder.SetInsertPoint(invalid);
        m_builder.CreateUnreachable();
        m_builder.SetInsertPoint(done, done->begin());
        PHINode* result = m_builder.CreatePHI(words, Count);
        for (unsigned index = 0; index < Count; index++)
        {
            llvm::BasicBlock* block = llvm::BasicBlock::Create(context, "xar.immediate", function, done);
            dispatch->addCase(m_builder.getInt8(static_cast<uint8_t>(index)), block);
            m_builder.SetInsertPoint(block);
            Value* value = m_builder.CreateIntrinsic(Intrinsic::aarch64_crypto_xar,
                                                     {left, right, m_builder.getInt64(index)});
            m_builder.CreateBr(done);
            result->addIncoming(value, block);
        }
        m_builder.SetInsertPoint(done, std::next(result->getIterator()));
        return result;
    }

    Value* sha3(StringRef name)
    {
        if (name == "BitwiseClearXor" || name == "Xor")
        {
            Type* bytes = FixedVectorType::get(m_builder.getInt8Ty(), 16);
            Intrinsic::ID id = name == "BitwiseClearXor" ? Intrinsic::aarch64_crypto_bcaxu : Intrinsic::aarch64_crypto_eor3u;
            return m_builder.CreateIntrinsic(id, {bytes}, {load(bytes, 0), load(bytes, 1), load(bytes, 2)});
        }

        Type* words = FixedVectorType::get(m_builder.getInt64Ty(), 2);
        if (name == "BitwiseRotateLeftBy1AndXor")
        {
            return call(Intrinsic::aarch64_crypto_rax1, words);
        }
        if (name == "XorRotateRight")
        {
            return xorRotateRight(words);
        }
        return nullptr;
    }

    Value* sm4(StringRef name)
    {
        Intrinsic::ID id = StringSwitch<Intrinsic::ID>(name)
            .Case("Encode", Intrinsic::aarch64_crypto_sm4e)
            .Case("KeyUpdate", Intrinsic::aarch64_crypto_sm4ekey)
            .Default(Intrinsic::not_intrinsic);
        return call(id, FixedVectorType::get(m_builder.getInt32Ty(), 4));
    }

public:
    ArmCryptoLowering(IRBuilder<>& builder, ArrayRef<Value*> storage) : m_builder(builder), m_storage(storage)
    {
    }

    Value* lower(StringRef operation)
    {
        auto [family, rest] = operation.split('_');
        rest.consume_front("Arm64_");
        auto [name, types] = rest.split('_');
        types.split(m_types, '_', -1, false);
        if (m_types.empty() || m_types.size() + 1 != m_storage.size())
        {
            return nullptr;
        }

        using Lower = Value* (ArmCryptoLowering::*)(StringRef);
        Lower lowerFamily = StringSwitch<Lower>(family)
            .Case("Aes", &ArmCryptoLowering::aes)
            .Case("Crc32", &ArmCryptoLowering::crc32)
            .Case("Dp", &ArmCryptoLowering::dotProduct)
            .Case("Rdm", &ArmCryptoLowering::roundedDoublingMultiply)
            .Case("Sha1", &ArmCryptoLowering::sha1)
            .Case("Sha256", &ArmCryptoLowering::sha256)
            .Case("Sha3", &ArmCryptoLowering::sha3)
            .Case("Sm4", &ArmCryptoLowering::sm4)
            .Default(nullptr);
        Value* value = lowerFamily == nullptr ? nullptr : (this->*lowerFamily)(name);
        return value == nullptr ? nullptr : m_builder.CreateAlignedStore(value, m_storage[0], Align(1));
    }
};
}

static llvm::Value* lowerArmCrypto(llvm::IRBuilder<>& builder, llvm::StringRef operation, llvm::ArrayRef<llvm::Value*> storage)
{
    return ArmCryptoLowering(builder, storage).lower(operation);
}

#endif // LLVM_ARM_CRYPTO_H
