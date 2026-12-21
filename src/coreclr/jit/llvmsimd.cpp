// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                     SIMD and hardware intrinsics codegen                                     |
// ================================================================================================================
//
// SIMD values ("TYP_SIMD16", i. e. Vector128<T>) are represented as "<16 x i8>" LLVM values, which the operations
// below bitcast to "<N x T>" vectors of the node's base type as needed. With the "simd128" target feature, LLVM
// maps these to Wasm "v128" values and instructions. On x86/x64 and AArch64 the same generic IR maps to SSE
// and NEON without enabling any WebAssembly instruction set. Vector2 and Vector3 ("TYP_SIMD8" and "TYP_SIMD12") are
// "<8 x i8>" and "<12 x i8>" values. The managed implementations of their APIs use Vector128<float>, so they are
// mostly converted to and from "TYP_SIMD16" (see "buildSimdResize"); element accesses (created for their fields)
// widen their operand and narrow their result the same way.
//
// The importer only expands the intrinsics for which "IsHWIntrinsicSupported" returns "true"; the rest is left
// as calls to the managed implementations. The nodes handled here are the "PackedSimd" ones, created for the
// "PackedSimd" APIs themselves and by the upstream Wasm support in "gtNewSimd*Node" for the cross-platform APIs,
// plus the few "Vector" nodes that the importer keeps as such.
//
// Operations are expressed with generic LLVM IR where LLVM selects the matching Wasm instruction for it, and with
// the "llvm.wasm.*" intrinsics otherwise (pairwise addition, narrowing, Q15 multiplication, rounding average,
// bitmask and swizzle). Note that the bitcode is compiled by the (newer) LLVM of the Emscripten or WASI
// SDK, so only intrinsics that this LLVM still understands can be used.
//
// The "PackedSimd" methods are implemented as calls to themselves, which the Jit must replace. This is why every
// "PackedSimd" intrinsic is reported as supported, and why every one, for every base type its API offers, must be
// handled by "buildHWIntrinsic". A node that is not is a compilation failure ("NYI"), never a recursive call.
//

#include "llvm.h"
#include "llvmconsole.h"
#include "llvm/IR/IntrinsicsARM.h"
#include "llvm/IR/IntrinsicsAArch64.h"
#include "llvm/IR/IntrinsicsWebAssembly.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/InlineAsm.h"
#include "llvmjitassert.h"
#include "llvmbmi.h"
#include "llvmx86base.h"
#include "llvmsse.h"
#include "llvmavx2.h"
#include "llvmavx512.h"
#include "llvmavx10.h"
#include "llvmavx512bmm.h"
#include "llvmfma.h"
#include "llvmx86extensions.h"
#include "llvmtargetfeatures.h"
#include "llvmadvsimd.h"
#include "llvmsve.h"
#include "llvmffr.h"
#include "llvmarmcrypto.h"

void Llvm::setSimdAccessAlignment(Value* loadOrStore)
{
    // SIMD values are 16 byte aligned per the data layout, but managed code does not provide that
    // guarantee (neither for heap nor for shadow stack locations). Wasm itself has no alignment
    // requirements for "v128" accesses.
    if (llvm::LoadInst* load = llvm::dyn_cast<llvm::LoadInst>(loadOrStore))
    {
        if (load->getType()->isVectorTy())
        {
            load->setAlignment(llvm::Align(1));
        }
    }
    else if (llvm::StoreInst* store = llvm::dyn_cast<llvm::StoreInst>(loadOrStore))
    {
        if (store->getValueOperand()->getType()->isVectorTy())
        {
            store->setAlignment(llvm::Align(1));
        }
    }
}

#ifdef FEATURE_SIMD
void Llvm::buildCnsVec(GenTreeVecCon* node)
{
    assert(node->TypeIs(TYP_SIMD8, TYP_SIMD12, TYP_SIMD16));

    if (GetConsoleCpu(m_context->Module.getTargetTriple()) == ConsoleCpu::PowerPC750)
    {
        // The PowerPC importer admits only 32-bit lane constructors. Keep
        // their numeric values until LLVM lays out each word in target order.
        // Bitcasts preserve the exact bits of floats, including NaN payloads.
        ArrayRef<uint32_t> words(node->gtSimdVal.u32, genTypeSize(node) / 4);
        auto* value = llvm::ConstantDataVector::get(m_context->Context, words);
        mapGenTreeToValue(node, _builder.CreateBitCast(value, getLlvmTypeForVarType(node->TypeGet())));
        return;
    }
    ArrayRef<uint8_t> bytes(node->gtSimdVal.u8, genTypeSize(node));
    mapGenTreeToValue(node, llvm::ConstantDataVector::get(m_context->Context, bytes));
}
#endif // FEATURE_SIMD

#ifdef FEATURE_HW_INTRINSICS
bool Llvm::SupportsVectorFmaEstimate() const
{
    return GetConsoleCpu(m_context->Module.getTargetTriple()) == ConsoleCpu::PowerPC750;
}

bool Llvm::UsesConsoleWordShuffle() const
{
    ConsoleCpu cpu = GetConsoleCpu(m_context->Module.getTargetTriple());
    return cpu == ConsoleCpu::PowerPC750 || cpu == ConsoleCpu::Allegrex;
}

bool Llvm::PrefersScalarVectorFallback() const
{
    // Do not select general-purpose SIMD algorithms on hardware with only
    // packed halfwords or paired floats. Explicit intrinsics still import.
    ConsoleCpu cpu = GetConsoleCpu(m_context->Module.getTargetTriple());
    return cpu != ConsoleCpu::None && cpu != ConsoleCpu::CortexA9;
}

bool Llvm::SupportsNativeVector128() const
{
    const llvm::Triple& triple = m_context->Module.getTargetTriple();
    return (JitConfig.EnableHWIntrinsic() != 0) &&
           (triple.isX86() || triple.getArch() == llvm::Triple::aarch64 || GetConsoleCpu(triple) != ConsoleCpu::None);
}

// A caller can inline several intrinsic families. Preserve the strongest requirement.
static void requireVectorFeatures(llvm::Function* function, unsigned width)
{
    llvm::Attribute attr = function->getFnAttribute("target-features");
    llvm::StringRef current = attr.isValid() ? attr.getValueAsString() : llvm::StringRef();
    if (current.contains("+avx512f") || (width <= 256 && current.contains("+avx2")))
        return;

    const char* features = width == 512 ? "+sse4.2,+popcnt,+avx,+avx2,+fma,+avx512f,+avx512bw,+avx512cd,+avx512dq,+avx512vl"
                         : width == 256 ? "+sse4.2,+popcnt,+avx,+avx2,+fma"
                                        : "+sse4.2,+popcnt,+avx";
    addTargetFeatures(function, features);
}

static llvm::Value* lowerVectorOperator(llvm::IRBuilder<>& builder, llvm::StringRef name, llvm::ArrayRef<llvm::Value*> args)
{
    using namespace llvm;
    auto [op, parameters] = name.split('_');
    StringRef lane = parameters.split('_').first;
    unsigned width = lane.consume_front("V64") ? 64 : lane.consume_front("V256") ? 256 : lane.consume_front("V512") ? 512 : 0;
    if (width == 0 || args.size() != 3)
        return nullptr;
    if (width > 64)
        requireVectorFeatures(builder.GetInsertBlock()->getParent(), width);
    Type* element = (lane == "IntPtr" || lane == "UIntPtr")
                        ? builder.getIntPtrTy(builder.GetInsertBlock()->getModule()->getDataLayout())
                        : llvmavx::Arguments::elementType(builder, lane);
    if (element == nullptr)
        return nullptr;
    bool floating = element->isFloatingPointTy();
    if (op == "BitwiseAnd" || op == "BitwiseOr" || op == "ExclusiveOr")
        element = builder.getIntNTy(element->getScalarSizeInBits());
    auto* type = FixedVectorType::get(element, width / element->getScalarSizeInBits());
    Value* left = builder.CreateAlignedLoad(type, args[1], Align(1));
    Value* right = builder.CreateAlignedLoad(type, args[2], Align(1));
    Value* result;
    if (op == "Addition")
        result = floating ? builder.CreateFAdd(left, right) : builder.CreateAdd(left, right);
    else if (op == "Subtraction")
        result = floating ? builder.CreateFSub(left, right) : builder.CreateSub(left, right);
    else if (op == "Multiply")
        result = floating ? builder.CreateFMul(left, right) : builder.CreateMul(left, right);
    else if (op == "Division" && floating)
        result = builder.CreateFDiv(left, right);
    else if (op == "BitwiseAnd")
        result = builder.CreateAnd(left, right);
    else if (op == "BitwiseOr")
        result = builder.CreateOr(left, right);
    else if (op == "ExclusiveOr")
        result = builder.CreateXor(left, right);
    else
        return nullptr;
    if (width == 64 && floating && GetConsoleCpu(builder.GetInsertBlock()->getModule()->getTargetTriple()) == ConsoleCpu::PowerPC750)
    {
        if (auto* binary = dyn_cast<BinaryOperator>(result))
            binary->setMetadata("naot.paired", MDNode::get(binary->getContext(), {}));
    }
    return builder.CreateAlignedStore(result, args[0], Align(1));
}

// Consume ILC markers before emitting the call, including in address-taken wrappers.
Value* Llvm::tryBuildPlatformIntrinsic(StringRef name, ArrayRef<Value*> args)
{
    const llvm::Triple& triple = m_context->Module.getTargetTriple();
    if (name.consume_front("__naot_llvm_"))
    {
        // LLVM can inline a leaf when the caller already enables its features.
        // A baseline caller must keep the feature boundary around the guarded code.
        bool optional = name.consume_front("Optional_");
        bool bmi = triple.isX86() && (name.starts_with("Bmi1_") || name.starts_with("Bmi2_"));
        if (optional && !bmi)
        {
            llvm::Module* module = _builder.GetInsertBlock()->getModule();
            std::string symbol = ("__llvm_optional_" + name).str();
            Function* leaf = module->getFunction(symbol);
            if (leaf == nullptr)
            {
                llvm::SmallVector<Type*, 6> types;
                for (Value* arg : args)
                    types.push_back(arg->getType());
                auto* signature = llvm::FunctionType::get(_builder.getVoidTy(), types, false);
                leaf = Function::Create(signature, Function::InternalLinkage, symbol, module);
                leaf->addFnAttr(llvm::Attribute::InlineHint);
                llvm::IRBuilderBase::InsertPointGuard guard(_builder);
                _builder.SetInsertPoint(llvm::BasicBlock::Create(module->getContext(), "entry", leaf));
                llvm::SmallVector<Value*, 6> parameters;
                for (llvm::Argument& arg : leaf->args())
                    parameters.push_back(&arg);
                tryBuildPlatformIntrinsic(("__naot_llvm_" + name).str(), parameters);
                _builder.CreateRetVoid();
            }
            return _builder.CreateCall(leaf, args);
        }

        // The pointer-only marker ABI avoids platform-specific vector passing rules.
        // Ordinary LLVM promotion removes these stack slots in optimized callers.
        llvm::SmallVector<Value*, 6> storage;
        for (Value* arg : args)
            storage.push_back(_builder.CreateIntToPtr(arg, _builder.getPtrTy()));

        Value* result = nullptr;
        if (name.consume_front("Vector_op_"))
            result = lowerVectorOperator(_builder, name, storage);
        else if (triple.isAArch64() && name.consume_front("ArmBase_"))
        {
            name.consume_front("Arm64_");
            if (name == "Yield")
                return _builder.CreateIntrinsic(llvm::Intrinsic::aarch64_hint, {}, {_builder.getInt32(1)});
            Type* type = name.ends_with("32") ? _builder.getInt32Ty() : _builder.getInt64Ty();
            Value* value = _builder.CreateAlignedLoad(type, storage[1], llvm::Align(1));
            if (name.starts_with("ReverseElementBits_"))
                result = _builder.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, value);
            else if (name.starts_with("MultiplyHigh_"))
            {
                bool isSigned = name.ends_with("_Int64");
                Value* right = _builder.CreateAlignedLoad(type, storage[2], llvm::Align(1));
                Type* wide = _builder.getInt128Ty();
                Value* product = _builder.CreateMul(_builder.CreateIntCast(value, wide, isSigned),
                                                    _builder.CreateIntCast(right, wide, isSigned));
                result = _builder.CreateTrunc(_builder.CreateLShr(product, 64), type);
            }
            if (result != nullptr)
                return _builder.CreateAlignedStore(result, storage[0], llvm::Align(1));
        }
        else if (triple.isAArch64() && name.starts_with("Sve"))
        {
            Function* function = _builder.GetInsertBlock()->getParent();
            addTargetFeatures(function, name.starts_with("Sve2_") ? "+sve2" :
                                        name.starts_with("SveSha3_") ? "+sve2-sha3" :
                                        name.starts_with("SveSm4_") ? "+sve2-sm4" : "+sve");
            if (name == "Sve_get_IsSupported")
            {
                Value* scale = _builder.CreateIntrinsic(llvm::Intrinsic::vscale, {_builder.getInt32Ty()}, {});
                return _builder.CreateAlignedStore(scale, storage[0], llvm::Align(1));
            }
            if (sveUsesFfr(name))
            {
                storage.push_back(isSveFfrEntry(function) ? sveFfrTransfer(_builder) : sveFfrLocal(_builder));
            }
            result = lowerSve(_builder, m_context->IntrinsicRecipes, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("AdvSimd_"))
            result = lowerAdvSimd(_builder, m_context->IntrinsicRecipes, name, storage);
        else if (triple.isX86() && name.consume_front("X86Base_"))
            result = lowerX86Base(_builder, name, storage);
        else if (bmi)
            result = lowerBmi(_builder, name, storage, optional);
        else if (triple.isX86() && name.consume_front("Avx512Bmm_"))
            result = lowerAvx512Bmm(_builder, name, storage);
        else if (triple.isX86() && name.starts_with("Avx512"))
        {
            Function* function = _builder.GetInsertBlock()->getParent();
            requireVectorFeatures(function, 512);
            if (name.starts_with("Avx512Vbmi"))
            {
                std::string features = function->getFnAttribute("target-features").getValueAsString().str();
                if (features.find("+avx512vbmi") == std::string::npos)
                    features += ",+avx512vbmi";
                if (name.starts_with("Avx512Vbmi2_") && features.find("+avx512vbmi2") == std::string::npos)
                    features += ",+avx512vbmi2";
                function->addFnAttr("target-features", features);
            }
            result = lowerAvx512(_builder, m_context->IntrinsicRecipes, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Aes_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+aes");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Crc32_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+crc");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Dp_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+dotprod");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Rdm_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+rdm");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Sha1_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+sha2");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Sha256_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+sha2");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Sha3_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+sha3");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isAArch64() && name.starts_with("Sm4_"))
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+sm4");
            result = lowerArmCrypto(_builder, name, storage);
        }
        else if (triple.isX86() && name.starts_with("Avx10"))
        {
            Function* function = _builder.GetInsertBlock()->getParent();
            addTargetFeatures(function, name.starts_with("Avx10v1_") ? "+avx10.1" : "+avx10.2");
            result = lowerAvx10(_builder, m_context->IntrinsicRecipes, name, storage);
        }
        else if (triple.isX86() && name.starts_with("Fma_"))
        {
            requireVectorFeatures(_builder.GetInsertBlock()->getParent(), 256);
            result = lowerFma(_builder, name, storage);
        }
        else if (triple.isX86() && name == "X86Serialize_Serialize")
        {
            addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+serialize");
            result = _builder.CreateIntrinsic(llvm::Intrinsic::x86_serialize, ArrayRef<Type*>(), {});
        }
        else if (triple.isX86() && name.consume_front("Sse42_"))
        {
            if (name.starts_with("CompareGreaterThan_"))
            {
                auto* type = llvm::FixedVectorType::get(_builder.getInt64Ty(), 2);
                Value* left = _builder.CreateAlignedLoad(type, storage[1], llvm::Align(1));
                Value* right = _builder.CreateAlignedLoad(type, storage[2], llvm::Align(1));
                result = _builder.CreateSExt(_builder.CreateICmpSGT(left, right), type);
            }
            else
            {
                addTargetFeatures(_builder.GetInsertBlock()->getParent(), "+crc32");
                auto id = name.ends_with("_Byte") ? llvm::Intrinsic::x86_sse42_crc32_32_8 :
                          name.ends_with("_UInt16") ? llvm::Intrinsic::x86_sse42_crc32_32_16 :
                          name.ends_with("_UInt32") ? llvm::Intrinsic::x86_sse42_crc32_32_32 :
                                                       llvm::Intrinsic::x86_sse42_crc32_64_64;
                auto* type = llvm::Intrinsic::getType(_builder.getContext(), id);
                Value* crc = _builder.CreateAlignedLoad(type->getParamType(0), storage[1], llvm::Align(1));
                Value* data = _builder.CreateAlignedLoad(type->getParamType(1), storage[2], llvm::Align(1));
                result = _builder.CreateIntrinsic(id, {crc, data});
            }
            return _builder.CreateAlignedStore(result, storage[0], llvm::Align(1));
        }
        else if (triple.isX86() && name.starts_with("S"))
            result = lowerSse(_builder, name, storage);
        else if (triple.isX86() && (name.starts_with("Avx_") || name.starts_with("Avx2_")))
        {
            Function* function = _builder.GetInsertBlock()->getParent();
            bool avx2 = name.starts_with("Avx2_");
            requireVectorFeatures(function, avx2 ? 256 : 128);
            result = avx2 ? lowerAvx2(_builder, name, storage) : lowerAvx(_builder, name, storage);
        }

        else if (triple.isX86())
            result = lowerX86Extension(_builder, name, storage);

        if (result == nullptr)
            NYI("LLVM/native intrinsic");
        return result;
    }
    return nullptr;
}

//------------------------------------------------------------------------
// IsHWIntrinsicSupported: Can the LLVM backend generate code for this intrinsic?
//
// Arguments:
//    intrinsic    - The intrinsic, as looked up by the importer
//    simdBaseType - Its base type
//
// Return Value:
//    Whether the importer should expand "intrinsic".
//
bool Llvm::IsHWIntrinsicSupported(NamedIntrinsic intrinsic, var_types simdBaseType) const
{
    // Restrict partial SIMD targets to operations with efficient native lowering.
    ConsoleCpu cpu = GetConsoleCpu(m_context->Module.getTargetTriple());
    if (cpu != ConsoleCpu::None)
    {
        bool wordLane = simdBaseType == TYP_FLOAT || simdBaseType == TYP_INT || simdBaseType == TYP_UINT;
        switch (intrinsic)
        {
            case NI_Vector_op_Addition:
            case NI_Vector_op_Subtraction:
            case NI_Vector_op_Multiply:
                if (cpu == ConsoleCpu::CortexA9 && varTypeIsIntegral(simdBaseType) && genTypeSize(simdBaseType) <= 4)
                    return true;
                if (cpu == ConsoleCpu::Arm11 && varTypeIsSmall(simdBaseType))
                    return intrinsic != NI_Vector_op_Multiply;
                return wordLane;
            case NI_Vector_op_Equality:
            case NI_Vector_op_Inequality:
            case NI_Vector_Equals:
            case NI_Vector_EqualsAny:
            case NI_Vector_ExtractMostSignificantBits:
                return cpu == ConsoleCpu::CortexA9 && varTypeIsSmall(simdBaseType);
            case NI_Vector_MultiplyAddEstimate:
            case NI_Vector_op_Division:
                return cpu == ConsoleCpu::PowerPC750 && simdBaseType == TYP_FLOAT;
            case NI_Vector_GreaterThan:
            case NI_Vector_ConditionalSelect:
            case NI_Vector_Create:
            case NI_Vector_op_BitwiseAnd:
            case NI_Vector_op_BitwiseOr:
            case NI_Vector_op_ExclusiveOr:
            case NI_Vector_op_OnesComplement:
            case NI_Vector_AndNot:
            case NI_Vector_Shuffle:
            case NI_Vector_AsVector2:
            case NI_Vector_AsVector3:
            case NI_Vector_AsVector4:
            case NI_Vector_AsVector128Unsafe:
            case NI_Vector_As:
            case NI_Vector_AsInt32:
            case NI_Vector_AsSingle:
            case NI_Vector_GetElement:
            case NI_Vector_WithElement:
            case NI_Vector_op_UnaryNegation:
            case NI_Vector_Abs:
                return wordLane;
            case NI_Vector_Dot:
                return cpu == ConsoleCpu::CortexA9 && simdBaseType == TYP_FLOAT;
            case NI_Vector_LoadUnsafe:
            case NI_Vector_StoreUnsafe:
            case NI_Vector_AsVector:
            case NI_Vector_AsVector128:
                return true;
            default:
                return false;
        }
    }

    // All of PackedSimd is supported, see the header. WasmBase is imported as GT_INTRINSIC nodes.
    CORINFO_InstructionSet isa = HWIntrinsicInfo::lookupIsa(intrinsic);
    if ((isa == InstructionSet_PackedSimd) || (isa == InstructionSet_WasmBase))
    {
        return true;
    }

    switch (intrinsic)
    {
        // Reinterpretations, constants and element access.
        case NI_Vector_As:
        case NI_Vector_AsByte:
        case NI_Vector_AsDouble:
        case NI_Vector_AsInt16:
        case NI_Vector_AsInt32:
        case NI_Vector_AsInt64:
        case NI_Vector_AsNInt:
        case NI_Vector_AsNUInt:
        case NI_Vector_AsSByte:
        case NI_Vector_AsSingle:
        case NI_Vector_AsUInt16:
        case NI_Vector_AsUInt32:
        case NI_Vector_AsUInt64:
        case NI_Vector_get_Zero:
        case NI_Vector_get_AllBitsSet:
        case NI_Vector_get_One:
        case NI_Vector_Create:
        case NI_Vector_CreateScalar:
        case NI_Vector_CreateScalarUnsafe:
        case NI_Vector_GetElement:
        case NI_Vector_ToScalar:
        case NI_Vector_WithElement:
        case NI_Vector_LoadUnsafe:
        case NI_Vector_StoreUnsafe:
        case NI_Vector_LoadAligned:
        case NI_Vector_LoadAlignedNonTemporal:
        case NI_Vector_StoreAligned:
        case NI_Vector_StoreAlignedNonTemporal:
        case NI_Vector_AsVector:
        case NI_Vector_AsVector128:
        case NI_Vector_AsVector128Unsafe:
        case NI_Vector_AsVector2:
        case NI_Vector_AsVector3:
        case NI_Vector_AsVector4:
        case NI_Vector_get_E:
        case NI_Vector_get_Epsilon:
        case NI_Vector_get_Indices:
        case NI_Vector_get_NaN:
        case NI_Vector_get_NegativeInfinity:
        case NI_Vector_get_NegativeOne:
        case NI_Vector_get_NegativeZero:
        case NI_Vector_get_Pi:
        case NI_Vector_get_PositiveInfinity:
        case NI_Vector_get_SignSequence:
        case NI_Vector_get_Tau:
        case NI_Vector_CreateAlternatingSequence:
        case NI_Vector_CreateGeometricSequence:
        case NI_Vector_CreateSequence:
            return true;

        // Element-wise arithmetic and bitwise operations.
        case NI_Vector_op_Addition:
        case NI_Vector_op_Subtraction:
        case NI_Vector_op_Multiply:
        case NI_Vector_op_UnaryNegation:
        case NI_Vector_op_UnaryPlus:
        case NI_Vector_op_BitwiseAnd:
        case NI_Vector_op_BitwiseOr:
        case NI_Vector_op_ExclusiveOr:
        case NI_Vector_op_OnesComplement:
        case NI_Vector_AndNot:
        case NI_Vector_ConditionalSelect:
        case NI_Vector_Abs:
        case NI_Vector_AddSaturate:
        case NI_Vector_SubtractSaturate:
        case NI_Vector_MultiplyAddEstimate:
            return true;

        case NI_Vector_op_Division:
            return varTypeIsFloating(simdBaseType);

        // Shifts by a scalar count (the importer leaves per-element shifts as calls).
        case NI_Vector_op_LeftShift:
        case NI_Vector_op_RightShift:
        case NI_Vector_op_UnsignedRightShift:
        case NI_Vector_ShiftLeft:
            return true;

        // Minimum and maximum.
        case NI_Vector_Max:
        case NI_Vector_MaxMagnitude:
        case NI_Vector_MaxMagnitudeNumber:
        case NI_Vector_MaxNative:
        case NI_Vector_MaxNumber:
        case NI_Vector_Min:
        case NI_Vector_MinMagnitude:
        case NI_Vector_MinMagnitudeNumber:
        case NI_Vector_MinNative:
        case NI_Vector_MinNumber:
            return true;

        // Rounding and square root.
        case NI_Vector_Ceiling:
        case NI_Vector_Floor:
        case NI_Vector_Round:
        case NI_Vector_Truncate:
        case NI_Vector_Sqrt:
            return true;

        // Comparisons.
        case NI_Vector_op_Equality:
        case NI_Vector_op_Inequality:
        case NI_Vector_Equals:
        case NI_Vector_EqualsAny:
        case NI_Vector_GreaterThan:
        case NI_Vector_GreaterThanAll:
        case NI_Vector_GreaterThanAny:
        case NI_Vector_GreaterThanOrEqual:
        case NI_Vector_GreaterThanOrEqualAll:
        case NI_Vector_GreaterThanOrEqualAny:
        case NI_Vector_LessThan:
        case NI_Vector_LessThanAll:
        case NI_Vector_LessThanAny:
        case NI_Vector_LessThanOrEqual:
        case NI_Vector_LessThanOrEqualAll:
        case NI_Vector_LessThanOrEqualAny:
        case NI_Vector_ExtractMostSignificantBits:
        case NI_Vector_IsEvenInteger:
        case NI_Vector_IsFinite:
        case NI_Vector_IsInfinity:
        case NI_Vector_IsInteger:
        case NI_Vector_IsNaN:
        case NI_Vector_IsNegative:
        case NI_Vector_IsNegativeInfinity:
        case NI_Vector_IsNormal:
        case NI_Vector_IsOddInteger:
        case NI_Vector_IsPositive:
        case NI_Vector_IsPositiveInfinity:
        case NI_Vector_IsSubnormal:
        case NI_Vector_IsZero:
            return true;

        // Horizontal operations and permutations.
        case NI_Vector_Sum:
        case NI_Vector_Dot:
        case NI_Vector_Shuffle:
        case NI_Vector_ShuffleNative:
        case NI_Vector_ShuffleNativeFallback:
        case NI_Vector_ConcatLowerLower:
        case NI_Vector_ConcatLowerUpper:
        case NI_Vector_ConcatUpperLower:
        case NI_Vector_ConcatUpperUpper:
        case NI_Vector_Reverse:
        case NI_Vector_UnzipEven:
        case NI_Vector_UnzipOdd:
        case NI_Vector_ZipLower:
        case NI_Vector_ZipUpper:
            return true;

        // Narrowing, widening and conversions. The importer leaves the ones Wasm has no instructions
        // for (64 bit integer <-> floating point) as calls, like FusedMultiplyAdd.
        case NI_Vector_Narrow:
        case NI_Vector_NarrowWithSaturation:
        case NI_Vector_WidenLower:
        case NI_Vector_WidenUpper:
        case NI_Vector_ConvertToDouble:
        case NI_Vector_ConvertToSingle:
        case NI_Vector_ConvertToInt32:
        case NI_Vector_ConvertToInt32Native:
        case NI_Vector_ConvertToUInt32:
        case NI_Vector_ConvertToUInt32Native:
        case NI_Vector_ConvertToInt64:
        case NI_Vector_ConvertToInt64Native:
        case NI_Vector_ConvertToUInt64:
        case NI_Vector_ConvertToUInt64Native:
        case NI_Vector_FusedMultiplyAdd:
            return true;

        // TODO-LLVM: the APIs on the other vector sizes (Vector64/256/512).
        default:
            return false;
    }
}

llvm::FixedVectorType* Llvm::getLlvmVectorType(var_types simdBaseType)
{
    assert(varTypeIsArithmetic(simdBaseType));
    Type* elementType = getLlvmTypeForVarType(simdBaseType);
    return llvm::FixedVectorType::get(elementType, 16 / genTypeSize(simdBaseType));
}

Value* Llvm::consumeSimdOperand(GenTree* operand, var_types simdBaseType)
{
    Value* value = consumeValue(operand, getLlvmTypeForVarType(operand->TypeGet()));
    if (!operand->TypeIs(TYP_SIMD16))
    {
        // A Vector2 or Vector3 operand, see "buildSimdResize".
        value = buildSimdResize(value, genTypeSize(TYP_SIMD16));
    }
    return _builder.CreateBitCast(value, getLlvmVectorType(simdBaseType));
}

// Consume a scalar operand (an element value) as the element type of "simdBaseType" vectors.
Value* Llvm::consumeSimdScalarOperand(GenTree* operand, var_types simdBaseType)
{
    Type* elementType = getLlvmTypeForVarType(simdBaseType);
    if (varTypeIsFloating(simdBaseType))
    {
        assert(operand->TypeIs(simdBaseType));
        return consumeValue(operand, elementType);
    }

    Value* value = consumeValue(operand, getLlvmTypeForVarType(genActualType(operand)));
    return _builder.CreateZExtOrTrunc(value, elementType);
}

// Consume the address operand of a memory access intrinsic, checking it for null like an indirection.
Value* Llvm::consumeSimdAddress(GenTreeHWIntrinsic* node, unsigned index)
{
    GenTree* addr = node->Op(index);
    Value* addrValue = consumeValue(addr, getPtrLlvmType());
    emitNullCheckForAddress(addr, addrValue DEBUGARG(node));
    return addrValue;
}

// Returns the "<N x i1>" result of comparing two "<N x T>" vectors.
Value* Llvm::buildSimdCompare(NamedIntrinsic id, var_types simdBaseType, Value* op1Value, Value* op2Value)
{
    bool isFloating = varTypeIsFloating(simdBaseType);
    bool isUnsigned = varTypeIsUnsigned(simdBaseType);
    llvm::CmpInst::Predicate predicate;
    switch (id)
    {
        case NI_PackedSimd_CompareEqual:
        case NI_Vector_op_Equality:
            predicate = isFloating ? llvm::CmpInst::FCMP_OEQ : llvm::CmpInst::ICMP_EQ;
            break;
        case NI_PackedSimd_CompareNotEqual:
        case NI_Vector_op_Inequality:
            predicate = isFloating ? llvm::CmpInst::FCMP_UNE : llvm::CmpInst::ICMP_NE;
            break;
        case NI_PackedSimd_CompareLessThan:
            predicate = isFloating ? llvm::CmpInst::FCMP_OLT : (isUnsigned ? llvm::CmpInst::ICMP_ULT : llvm::CmpInst::ICMP_SLT);
            break;
        case NI_PackedSimd_CompareLessThanOrEqual:
            predicate = isFloating ? llvm::CmpInst::FCMP_OLE : (isUnsigned ? llvm::CmpInst::ICMP_ULE : llvm::CmpInst::ICMP_SLE);
            break;
        case NI_PackedSimd_CompareGreaterThan:
            predicate = isFloating ? llvm::CmpInst::FCMP_OGT : (isUnsigned ? llvm::CmpInst::ICMP_UGT : llvm::CmpInst::ICMP_SGT);
            break;
        case NI_PackedSimd_CompareGreaterThanOrEqual:
            predicate = isFloating ? llvm::CmpInst::FCMP_OGE : (isUnsigned ? llvm::CmpInst::ICMP_UGE : llvm::CmpInst::ICMP_SGE);
            break;
        default:
            unreached();
    }

    return isFloating ? _builder.CreateFCmp(predicate, op1Value, op2Value)
                      : _builder.CreateICmp(predicate, op1Value, op2Value);
}

// Returns the "i1" result of and-ing ("any": or-ing) all lanes of a "<N x i1>" mask.
Value* Llvm::buildSimdAllLanes(Value* maskValue, bool any)
{
    return any ? _builder.CreateOrReduce(maskValue) : _builder.CreateAndReduce(maskValue);
}

// Returns the lower ("upper": upper) half of the elements of a "<N x T>" vector, as a "<N/2 x T>" vector.
Value* Llvm::buildSimdHalf(Value* vectorValue, bool upper)
{
    unsigned elementCount = llvm::cast<llvm::FixedVectorType>(vectorValue->getType())->getNumElements();
    llvm::SmallVector<int, 16> mask;
    for (unsigned i = 0; i < elementCount / 2; i++)
    {
        mask.push_back(upper ? (elementCount / 2 + i) : i);
    }

    return _builder.CreateShuffleVector(vectorValue, mask);
}

// Sign- or zero-extends the lower ("upper": upper) half of an "<N x iK>" vector to an "<N/2 x i2K>" one.
Value* Llvm::buildSimdWiden(Value* vectorValue, bool upper, bool isSigned)
{
    llvm::FixedVectorType* vectorType = llvm::cast<llvm::FixedVectorType>(vectorValue->getType());
    unsigned elementBits = vectorType->getScalarSizeInBits();
    Type* wideType = llvm::FixedVectorType::get(_builder.getIntNTy(elementBits * 2), vectorType->getNumElements() / 2);

    Value* halfValue = buildSimdHalf(vectorValue, upper);
    return isSigned ? _builder.CreateSExt(halfValue, wideType) : _builder.CreateZExt(halfValue, wideType);
}

// Returns the "<2N x T>" vector made of the elements of an "<N x T>" one followed by zeroes.
Value* Llvm::buildSimdConcatWithZero(Value* halfValue)
{
    unsigned elementCount = llvm::cast<llvm::FixedVectorType>(halfValue->getType())->getNumElements();
    llvm::SmallVector<int, 16> mask;
    for (unsigned i = 0; i < elementCount * 2; i++)
    {
        mask.push_back(i);
    }

    return _builder.CreateShuffleVector(halfValue, llvm::Constant::getNullValue(halfValue->getType()), mask);
}

//------------------------------------------------------------------------
// buildSimdResize: Generate code for the conversions between Vector128<float> and Vector2/Vector3.
//
// Arguments:
//    node - The "AsVector128Unsafe", "AsVector2" or "AsVector3" node
//
// Notes:
//    Vector2 and Vector3 values ("TYP_SIMD8" and "TYP_SIMD12") are "<8 x i8>" and "<12 x i8>" LLVM values. The
//    conversions keep the leading bytes; the upper elements of "AsVector128Unsafe" are undefined (frozen "poison"). The
//    zeroing "AsVector128" is imported as "AsVector128Unsafe" followed by inserting the zeroes.
//
void Llvm::buildSimdResize(GenTreeHWIntrinsic* node)
{
    assert(node->GetSimdBaseType() == TYP_FLOAT);
    GenTree* operand = node->Op(1);
    Value* operandValue = consumeValue(operand, getLlvmTypeForVarType(operand->TypeGet()));
    mapGenTreeToValue(node, buildSimdResize(operandValue, genTypeSize(node)));
}

// Returns the "<resultSize x i8>" vector made of the leading bytes of "vectorValue" (an "<N x i8>" vector),
// followed by undefined bytes if it is larger.
Value* Llvm::buildSimdResize(Value* vectorValue, unsigned resultSize)
{
    unsigned size = llvm::cast<llvm::FixedVectorType>(vectorValue->getType())->getNumElements();
    llvm::SmallVector<int, 16> mask;
    for (unsigned i = 0; i < resultSize; i++)
    {
        mask.push_back((i < size) ? static_cast<int>(i) : llvm::PoisonMaskElem);
    }

    Value* resultValue = _builder.CreateShuffleVector(vectorValue, mask);
    if (resultSize > size)
    {
        // The added bytes are "poison", which LLVM folds through masks and comparisons ("and" with zero of a poison
        // lane is still poison), so even a lane the code masks off could change the result. Freeze them into
        // arbitrary but fixed values, which is what the upper elements of "AsVector128Unsafe" are in .NET.
        resultValue = _builder.CreateFreeze(resultValue);
    }

    return resultValue;
}

//------------------------------------------------------------------------
// buildSimdByteShuffle: Select bytes from one or two "<16 x i8>" vectors.
//
// Arguments:
//    indicesNode - The node for the byte indices
//    lowerValue  - The first (or only) source vector
//    upperValue  - The second source vector, "nullptr" for a single source
//
// Return Value:
//    The selected bytes, with zero for the indices that are out of range: 16 or more for a single source
//    ("i8x16.swizzle" semantics), 32 or more for two sources.
//
Value* Llvm::buildSimdByteShuffle(GenTree* indicesNode, Value* lowerValue, Value* upperValue)
{
    const unsigned byteCount = 16;
    Value* zeroValue = llvm::Constant::getNullValue(lowerValue->getType());
    unsigned limit = (upperValue == nullptr) ? byteCount : (2 * byteCount);

    if (indicesNode->IsCnsVec())
    {
        // Constant indices: a "shufflevector", for which LLVM selects "i8x16.shuffle".
        const uint8_t* indices = indicesNode->AsVecCon()->gtSimdVal.u8;
        llvm::SmallVector<int, 16> mask;
        llvm::SmallVector<uint8_t, 16> keepMask;
        bool needsZeroing = false;
        for (unsigned i = 0; i < byteCount; i++)
        {
            bool inRange = indices[i] < limit;
            if (upperValue == nullptr)
            {
                // Select from the zero vector for the out-of-range indices.
                mask.push_back(inRange ? indices[i] : byteCount);
            }
            else
            {
                mask.push_back(inRange ? indices[i] : 0);
                needsZeroing |= !inRange;
            }
            keepMask.push_back(inRange ? UINT8_MAX : 0);
        }

        Value* result = _builder.CreateShuffleVector(lowerValue, (upperValue == nullptr) ? zeroValue : upperValue, mask);
        if (needsZeroing)
        {
            result = _builder.CreateAnd(result, llvm::ConstantDataVector::get(m_context->Context, ArrayRef<uint8_t>(keepMask)));
        }
        return result;
    }

    Value* indicesValue = consumeSimdOperand(indicesNode, TYP_UBYTE);
    const llvm::Triple& triple = m_context->Module.getTargetTriple();
    if (triple.isAArch64())
    {
        // NEON table lookups already replace out-of-range indices by zero.
        if (upperValue == nullptr)
        {
            return _builder.CreateIntrinsic(llvm::Intrinsic::aarch64_neon_tbl1, lowerValue->getType(),
                                            {lowerValue, indicesValue});
        }
        return _builder.CreateIntrinsic(llvm::Intrinsic::aarch64_neon_tbl2, lowerValue->getType(),
                                        {lowerValue, upperValue, indicesValue});
    }
    if (triple.isX86())
    {
        // PSHUFB only checks the top bit for zeroing. Set it for every index outside
        // this source's range, then combine the disjoint halves for a two-source shuffle.
        Value* width = llvm::ConstantInt::get(indicesValue->getType(), byteCount);
        auto shuffle = [&](Value* source, Value* indices) {
            Value* valid = _builder.CreateICmpULT(indices, width);
            Value* mask = _builder.CreateSelect(valid, indices, llvm::Constant::getAllOnesValue(indices->getType()));
            return _builder.CreateIntrinsic(llvm::Intrinsic::x86_ssse3_pshuf_b_128, {}, {source, mask});
        };
        Value* result = shuffle(lowerValue, indicesValue);
        if (upperValue != nullptr)
        {
            result = _builder.CreateOr(result, shuffle(upperValue, _builder.CreateSub(indicesValue, width)));
        }
        return result;
    }

    if (!triple.isWasm())
    {
        // A reduction's shuffle mask may only become constant after inlining.
        // Keep it in portable IR. Mask before extracting to avoid poison for
        // out-of-range indices, then implement the zeroing semantics.
        Value* result = llvm::PoisonValue::get(lowerValue->getType());
        for (unsigned i = 0; i < byteCount; i++)
        {
            Value* index = _builder.CreateExtractElement(indicesValue, i);
            Value* lane = _builder.CreateAnd(index, _builder.getInt8(byteCount - 1));
            Value* value = _builder.CreateExtractElement(lowerValue, lane);
            if (upperValue != nullptr)
            {
                value = _builder.CreateSelect(_builder.CreateICmpULT(index, _builder.getInt8(byteCount)), value,
                                              _builder.CreateExtractElement(upperValue, lane));
            }
            Value* valid = _builder.CreateICmpULT(index, _builder.getInt8(static_cast<uint8_t>(limit)));
            result = _builder.CreateInsertElement(result, _builder.CreateSelect(valid, value, _builder.getInt8(0)), i);
        }
        return result;
    }

    Value* result = _builder.CreateIntrinsic(llvm::Intrinsic::wasm_swizzle, {}, {lowerValue, indicesValue});
    if (upperValue != nullptr)
    {
        // Indices below 16 wrap around to 240 or more here, selecting zero from the upper source.
        Value* upperIndicesValue = _builder.CreateSub(indicesValue, _builder.CreateVectorSplat(byteCount, _builder.getInt8(16)));
        Value* upperResult = _builder.CreateIntrinsic(llvm::Intrinsic::wasm_swizzle, {}, {upperValue, upperIndicesValue});
        result = _builder.CreateOr(result, upperResult);
    }
    return result;
}

void Llvm::buildHWIntrinsic(GenTreeHWIntrinsic* node)
{
    NamedIntrinsic id = node->GetHWIntrinsicId();
    if ((id == NI_Vector_AsVector128Unsafe) || (id == NI_Vector_AsVector2) || (id == NI_Vector_AsVector3))
    {
        buildSimdResize(node);
        return;
    }

    var_types simdBaseType = node->GetSimdBaseType();
    unsigned operandCount = static_cast<unsigned>(node->GetOperandCount());
    // Element accesses of Vector2 and Vector3 values (created for their fields) are the only nodes of other sizes.
    assert((node->GetSimdSize() == 16) ||
           ((simdBaseType == TYP_FLOAT) &&
            ((id == NI_Vector_GetElement) || (id == NI_Vector_ToScalar) || (id == NI_Vector_WithElement))));
    assert(varTypeIsArithmetic(simdBaseType));

    bool isFloating = varTypeIsFloating(simdBaseType);
    bool isUnsigned = varTypeIsUnsigned(simdBaseType);
    bool isWasm = m_context->Module.getTargetTriple().isWasm();
    llvm::FixedVectorType* vectorType = getLlvmVectorType(simdBaseType);
    llvm::VectorType* intVectorType = llvm::VectorType::getInteger(vectorType);
    Type* elementType = vectorType->getElementType();
    unsigned elementCount = vectorType->getNumElements();
    unsigned elementBits = genTypeSize(simdBaseType) * BITS_PER_BYTE;
    Type* simdLlvmType = getLlvmTypeForVarType(TYP_SIMD16);

    auto simdOp = [&](unsigned index) {
        return consumeSimdOperand(node->Op(index), simdBaseType);
    };
    auto intSimdOp = [&](unsigned index) {
        return _builder.CreateBitCast(consumeSimdOperand(node->Op(index), simdBaseType), intVectorType);
    };
    auto byteSimdOp = [&](unsigned index) {
        return consumeSimdOperand(node->Op(index), TYP_UBYTE);
    };
    auto indexOp = [&](unsigned index) {
        return consumeValue(node->Op(index), Type::getInt32Ty(m_context->Context));
    };
    auto maskToVector = [&](Value* mask) {
        return _builder.CreateSExt(mask, intVectorType);
    };
    auto wideVectorType = [&]() {
        return llvm::FixedVectorType::get(_builder.getIntNTy(elementBits * 2), elementCount / 2);
    };

    Value* result = nullptr;
    switch (id)
    {
        // Creation and element access.
        case NI_Vector_Create:
        case NI_PackedSimd_Splat:
            if (operandCount == 1)
            {
                result = _builder.CreateVectorSplat(elementCount, consumeSimdScalarOperand(node->Op(1), simdBaseType));
            }
            else
            {
                assert(operandCount == elementCount);
                result = llvm::PoisonValue::get(vectorType);
                for (unsigned i = 0; i < elementCount; i++)
                {
                    Value* elementValue = consumeSimdScalarOperand(node->Op(i + 1), simdBaseType);
                    result = _builder.CreateInsertElement(result, elementValue, _builder.getInt32(i));
                }
            }
            break;

        case NI_Vector_CreateScalar:
        case NI_Vector_CreateScalarUnsafe: // We do not take advantage of the upper elements being undefined.
            result = _builder.CreateInsertElement(llvm::Constant::getNullValue(vectorType),
                                                  consumeSimdScalarOperand(node->Op(1), simdBaseType),
                                                  _builder.getInt32(0));
            break;

        case NI_Vector_GetElement:
        case NI_PackedSimd_ExtractScalar:
        case NI_Vector_ToScalar:
        {
            Value* vectorValue = simdOp(1);
            Value* indexValue = (id == NI_Vector_ToScalar) ? _builder.getInt32(0) : indexOp(2);
            result = _builder.CreateExtractElement(vectorValue, indexValue);
            break;
        }

        case NI_Vector_WithElement:
        case NI_PackedSimd_ReplaceScalar:
        {
            Value* vectorValue = simdOp(1);
            Value* indexValue = indexOp(2);
            Value* elementValue = consumeSimdScalarOperand(node->Op(3), simdBaseType);
            result = _builder.CreateInsertElement(vectorValue, elementValue, indexValue);
            break;
        }

        // Permutations.
        case NI_PackedSimd_Swizzle:
            if (simdBaseType == TYP_INT)
            {
                // Test the full index before masking it for extractelement.
                // Large and negative indices must produce zero, not wrap.
                Value* source = simdOp(1);
                Value* indices = simdOp(2);
                result = llvm::PoisonValue::get(vectorType);
                for (unsigned i = 0; i < elementCount; i++)
                {
                    Value* index = _builder.CreateExtractElement(indices, i);
                    Value* valid = _builder.CreateICmpULT(index, _builder.getInt32(elementCount));
                    Value* lane = _builder.CreateAnd(index, _builder.getInt32(elementCount - 1));
                    Value* value = _builder.CreateExtractElement(source, lane);
                    result = _builder.CreateInsertElement(result, _builder.CreateSelect(valid, value, _builder.getInt32(0)), i);
                }
                break;
            }
            assert(varTypeIsByte(simdBaseType));
            result = buildSimdByteShuffle(node->Op(2), byteSimdOp(1), nullptr);
            break;

        case NI_PackedSimd_Shuffle:
        {
            assert(varTypeIsByte(simdBaseType));
            Value* lowerValue = byteSimdOp(1);
            Value* upperValue = byteSimdOp(2);
            result = buildSimdByteShuffle(node->Op(3), lowerValue, upperValue);
            break;
        }

        // Arithmetic.
        case NI_PackedSimd_Add:
        case NI_PackedSimd_Subtract:
        case NI_PackedSimd_Multiply:
        {
            Value* left = simdOp(1);
            Value* right = simdOp(2);
            ConsoleCpu cpu = GetConsoleCpu(m_context->Module.getTargetTriple());
            bool add = id == NI_PackedSimd_Add;
            bool sub = id == NI_PackedSimd_Subtract;
            if (cpu == ConsoleCpu::Arm11 && (add || sub) && elementBits <= 16)
            {
                // ARMv6K performs packed wrapping arithmetic in general-purpose registers.
                auto op = elementBits == 8 ? (add ? llvm::Intrinsic::arm_uadd8 : llvm::Intrinsic::arm_usub8)
                                           : (add ? llvm::Intrinsic::arm_uadd16 : llvm::Intrinsic::arm_usub16);
                auto* words = llvm::FixedVectorType::get(_builder.getInt32Ty(), 4);
                left = _builder.CreateBitCast(left, words);
                right = _builder.CreateBitCast(right, words);
                result = llvm::PoisonValue::get(words);
                for (unsigned i = 0; i < 4; i++)
                {
                    Value* word = _builder.CreateIntrinsic(op, {}, {_builder.CreateExtractElement(left, i),
                                                                  _builder.CreateExtractElement(right, i)});
                    result = _builder.CreateInsertElement(result, word, i);
                }
            }
            else if (simdBaseType == TYP_FLOAT &&
                     (cpu == ConsoleCpu::Allegrex || (cpu == ConsoleCpu::PowerPC750 && JitConfig.LlvmConsoleOz())))
            {
                // Keep the shared helpers for size builds and Allegrex VFPU.
                llvm::IRBuilder<> prolog(m_context->Context);
                prolog.restoreIP(getOrCreateEarlyPrologForFunction(getCurrentLlvmFunctionIndex()));
                auto* a = prolog.CreateAlloca(vectorType);
                auto* b = prolog.CreateAlloca(vectorType);
                _builder.CreateStore(left, a);
                _builder.CreateStore(right, b);
                const char* name = add ? "RhpSimdAddSingle" : sub ? "RhpSimdSubtractSingle" : "RhpSimdMultiplySingle";
                auto helper = m_context->Module.getOrInsertFunction(name, _builder.getVoidTy(), a->getType(), b->getType());
                _builder.CreateCall(helper, {a, b});
                result = _builder.CreateLoad(vectorType, a);
            }
            else if (add)
                result = isFloating ? _builder.CreateFAdd(left, right) : _builder.CreateAdd(left, right);
            else if (sub)
                result = isFloating ? _builder.CreateFSub(left, right) : _builder.CreateSub(left, right);
            else
                result = isFloating ? _builder.CreateFMul(left, right) : _builder.CreateMul(left, right);

            // Only explicit SIMD operations may use paired singles after LLVM optimization.
            if (cpu == ConsoleCpu::PowerPC750 && simdBaseType == TYP_FLOAT)
            {
                if (auto* op = llvm::dyn_cast<llvm::BinaryOperator>(result))
                    op->setMetadata("naot.paired", llvm::MDNode::get(op->getContext(), {}));
            }
            break;
        }
        case NI_Vector_MultiplyAddEstimate:
            assert(SupportsVectorFmaEstimate() && simdBaseType == TYP_FLOAT);
            result = _builder.CreateIntrinsic(llvm::Intrinsic::fma, {vectorType}, {simdOp(1), simdOp(2), simdOp(3)});
            if (auto* fma = llvm::dyn_cast<llvm::CallInst>(result))
                fma->setMetadata("naot.paired", llvm::MDNode::get(fma->getContext(), {}));
            break;
        case NI_PackedSimd_Divide:
            assert(isFloating);
            result = _builder.CreateFDiv(simdOp(1), simdOp(2));
            if (GetConsoleCpu(m_context->Module.getTargetTriple()) == ConsoleCpu::PowerPC750)
            {
                if (auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(result))
                    binary->setMetadata("naot.paired", llvm::MDNode::get(binary->getContext(), {}));
            }
            break;
        case NI_PackedSimd_Negate:
            result = isFloating ? _builder.CreateFNeg(simdOp(1)) : _builder.CreateNeg(simdOp(1));
            break;
        case NI_PackedSimd_Abs:
            result = isFloating ? _builder.CreateUnaryIntrinsic(llvm::Intrinsic::fabs, simdOp(1))
                                : _builder.CreateBinaryIntrinsic(llvm::Intrinsic::abs, simdOp(1), _builder.getFalse());
            break;

        case NI_PackedSimd_Min:
        case NI_PackedSimd_Max:
        {
            // The floating point "f32x4.min/max" propagate NaNs and order -0.0 before +0.0, like "llvm.minimum/maximum".
            bool isMax = id == NI_PackedSimd_Max;
            llvm::Intrinsic::ID intrinsicId;
            if (isFloating)
            {
                intrinsicId = isMax ? llvm::Intrinsic::maximum : llvm::Intrinsic::minimum;
            }
            else if (isUnsigned)
            {
                intrinsicId = isMax ? llvm::Intrinsic::umax : llvm::Intrinsic::umin;
            }
            else
            {
                intrinsicId = isMax ? llvm::Intrinsic::smax : llvm::Intrinsic::smin;
            }
            result = _builder.CreateBinaryIntrinsic(intrinsicId, simdOp(1), simdOp(2));
            break;
        }

        case NI_PackedSimd_PseudoMin: // op2 < op1 ? op2 : op1, like "f32x4.pmin".
        case NI_PackedSimd_PseudoMax: // op1 < op2 ? op2 : op1, like "f32x4.pmax".
        {
            assert(isFloating);
            Value* op1Value = simdOp(1);
            Value* op2Value = simdOp(2);
            Value* condValue = (id == NI_PackedSimd_PseudoMin) ? _builder.CreateFCmpOLT(op2Value, op1Value)
                                                               : _builder.CreateFCmpOLT(op1Value, op2Value);
            result = _builder.CreateSelect(condValue, op2Value, op1Value);
            break;
        }

        case NI_PackedSimd_Sqrt:
        case NI_PackedSimd_Ceiling:
        case NI_PackedSimd_Floor:
        case NI_PackedSimd_Truncate:
        case NI_PackedSimd_RoundToNearest:
        {
            assert(isFloating);
            llvm::Intrinsic::ID intrinsicId;
            switch (id)
            {
                case NI_PackedSimd_Sqrt:
                    intrinsicId = llvm::Intrinsic::sqrt;
                    break;
                case NI_PackedSimd_Ceiling:
                    intrinsicId = llvm::Intrinsic::ceil;
                    break;
                case NI_PackedSimd_Floor:
                    intrinsicId = llvm::Intrinsic::floor;
                    break;
                case NI_PackedSimd_Truncate:
                    intrinsicId = llvm::Intrinsic::trunc;
                    break;
                default: // Round half to even, like "f32x4.nearest".
                    intrinsicId = llvm::Intrinsic::nearbyint;
                    break;
            }
            result = _builder.CreateUnaryIntrinsic(intrinsicId, simdOp(1));
            break;
        }

        case NI_PackedSimd_AddSaturate:
            result = _builder.CreateBinaryIntrinsic(isUnsigned ? llvm::Intrinsic::uadd_sat : llvm::Intrinsic::sadd_sat,
                                                    simdOp(1), simdOp(2));
            break;
        case NI_PackedSimd_SubtractSaturate:
            result = _builder.CreateBinaryIntrinsic(isUnsigned ? llvm::Intrinsic::usub_sat : llvm::Intrinsic::ssub_sat,
                                                    simdOp(1), simdOp(2));
            break;

        case NI_PackedSimd_AverageRounded: // (op1 + op2 + 1) >> 1, without overflow.
            assert(isUnsigned);
            if (isWasm)
            {
                result = _builder.CreateIntrinsic(llvm::Intrinsic::wasm_avgr_unsigned, {vectorType}, {simdOp(1), simdOp(2)});
            }
            else
            {
                Value* lhs = simdOp(1);
                Value* rhs = simdOp(2);
                result = _builder.CreateSub(_builder.CreateOr(lhs, rhs), _builder.CreateLShr(_builder.CreateXor(lhs, rhs), 1));
            }
            break;

        case NI_PackedSimd_MultiplyRoundedSaturateQ15:
            assert(simdBaseType == TYP_SHORT);
            if (isWasm)
            {
                result = _builder.CreateIntrinsic(llvm::Intrinsic::wasm_q15mulr_sat_signed, {}, {simdOp(1), simdOp(2)});
            }
            else
            {
                // Q15 only overflows for -1 times -1.
                Type* wide = llvm::FixedVectorType::get(_builder.getInt32Ty(), elementCount);
                Value* lhs = _builder.CreateSExt(simdOp(1), wide);
                Value* rhs = _builder.CreateSExt(simdOp(2), wide);
                Value* rounded = _builder.CreateAdd(_builder.CreateMul(lhs, rhs), llvm::ConstantInt::get(wide, 1 << 14));
                Value* scaled = _builder.CreateAShr(rounded, 15);
                Value* maxValue = llvm::ConstantInt::get(wide, INT16_MAX);
                result = _builder.CreateTrunc(_builder.CreateBinaryIntrinsic(llvm::Intrinsic::smin, scaled, maxValue), vectorType);
            }
            break;

        case NI_PackedSimd_Dot: // Sums of the products of adjacent pairs of 16 bit elements, as 32 bit elements.
        {
            // LLVM selects "i32x4.dot_i16x8_s" for this. "llvm.wasm.dot" is not used because constant folding it
            // crashes LLVM 23 when an element of an operand is undefined.
            assert(simdBaseType == TYP_SHORT);
            llvm::FixedVectorType* productsType = llvm::FixedVectorType::get(_builder.getInt32Ty(), elementCount);
            Value* op1Value = _builder.CreateSExt(simdOp(1), productsType);
            Value* op2Value = _builder.CreateSExt(simdOp(2), productsType);
            Value* products = _builder.CreateMul(op1Value, op2Value);
            Value* evenProducts = _builder.CreateShuffleVector(products, {0, 2, 4, 6});
            Value* oddProducts = _builder.CreateShuffleVector(products, {1, 3, 5, 7});
            result = _builder.CreateAdd(evenProducts, oddProducts);
            break;
        }

        case NI_PackedSimd_MultiplyWideningLower:
        case NI_PackedSimd_MultiplyWideningUpper:
        {
            // LLVM selects "extmul" for multiplications of extended halves.
            assert(!isFloating && !varTypeIsLong(simdBaseType));
            bool upper = id == NI_PackedSimd_MultiplyWideningUpper;
            Value* op1Value = buildSimdWiden(simdOp(1), upper, !isUnsigned);
            Value* op2Value = buildSimdWiden(simdOp(2), upper, !isUnsigned);
            result = _builder.CreateMul(op1Value, op2Value);
            break;
        }

        case NI_PackedSimd_AddPairwiseWidening:
        {
            assert(varTypeIsByte(simdBaseType) || varTypeIsShort(simdBaseType));
            if (isWasm)
            {
                llvm::Intrinsic::ID intrinsicId =
                    isUnsigned ? llvm::Intrinsic::wasm_extadd_pairwise_unsigned : llvm::Intrinsic::wasm_extadd_pairwise_signed;
                result = _builder.CreateIntrinsic(intrinsicId, {wideVectorType()}, {simdOp(1)});
            }
            else
            {
                llvm::SmallVector<int, 8> even, odd;
                for (unsigned i = 0; i < elementCount; i += 2)
                {
                    even.push_back(i);
                    odd.push_back(i + 1);
                }
                Value* src = simdOp(1);
                Value* lhs = _builder.CreateIntCast(_builder.CreateShuffleVector(src, even), wideVectorType(), !isUnsigned);
                Value* rhs = _builder.CreateIntCast(_builder.CreateShuffleVector(src, odd), wideVectorType(), !isUnsigned);
                result = _builder.CreateAdd(lhs, rhs);
            }
            break;
        }

        // Bitwise operations; these are done on integer vectors since LLVM does not allow them on FP ones.
        case NI_PackedSimd_And:
            result = _builder.CreateAnd(intSimdOp(1), intSimdOp(2));
            break;
        case NI_PackedSimd_Or:
            result = _builder.CreateOr(intSimdOp(1), intSimdOp(2));
            break;
        case NI_PackedSimd_Xor:
            result = _builder.CreateXor(intSimdOp(1), intSimdOp(2));
            break;
        case NI_PackedSimd_Not:
            result = _builder.CreateNot(intSimdOp(1));
            break;
        case NI_PackedSimd_AndNot: // op1 & ~op2, like "v128.andnot".
        {
            Value* op1Value = intSimdOp(1);
            result = _builder.CreateAnd(op1Value, _builder.CreateNot(intSimdOp(2)));
            break;
        }
        case NI_Vector_ConditionalSelect: // (op2 & op1) | (op3 & ~op1).
        case NI_PackedSimd_BitwiseSelect: // (op1 & op3) | (op2 & ~op3), like "v128.bitselect".
        {
            Value* maskValue;
            Value* trueValue;
            Value* falseValue;
            if (id == NI_Vector_ConditionalSelect)
            {
                maskValue = intSimdOp(1);
                trueValue = intSimdOp(2);
                falseValue = intSimdOp(3);
            }
            else
            {
                trueValue = intSimdOp(1);
                falseValue = intSimdOp(2);
                maskValue = intSimdOp(3);
            }
            result = _builder.CreateOr(_builder.CreateAnd(trueValue, maskValue),
                                       _builder.CreateAnd(falseValue, _builder.CreateNot(maskValue)));
            break;
        }

        case NI_PackedSimd_PopCount:
            assert(varTypeIsByte(simdBaseType));
            result = _builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, simdOp(1));
            break;

        // Shifts by a scalar count; Wasm takes the count modulo the element width.
        case NI_PackedSimd_ShiftLeft:
        case NI_PackedSimd_ShiftRightArithmetic: // Arithmetic even for unsigned elements.
        case NI_PackedSimd_ShiftRightLogical:
        {
            Value* vectorValue = intSimdOp(1);
            Value* countValue = _builder.CreateAnd(indexOp(2), elementBits - 1);
            countValue = _builder.CreateZExtOrTrunc(countValue, intVectorType->getElementType());
            countValue = _builder.CreateVectorSplat(elementCount, countValue);
            switch (id)
            {
                case NI_PackedSimd_ShiftLeft:
                    result = _builder.CreateShl(vectorValue, countValue);
                    break;
                case NI_PackedSimd_ShiftRightArithmetic:
                    result = _builder.CreateAShr(vectorValue, countValue);
                    break;
                default:
                    result = _builder.CreateLShr(vectorValue, countValue);
                    break;
            }
            break;
        }

        // Comparisons, producing all-bits-set or zero elements.
        case NI_PackedSimd_CompareEqual:
        case NI_PackedSimd_CompareNotEqual:
        case NI_PackedSimd_CompareLessThan:
        case NI_PackedSimd_CompareLessThanOrEqual:
        case NI_PackedSimd_CompareGreaterThan:
        case NI_PackedSimd_CompareGreaterThanOrEqual:
            result = maskToVector(buildSimdCompare(id, simdBaseType, simdOp(1), simdOp(2)));
            break;

        // Whole-vector comparisons, producing a bool.
        case NI_Vector_op_Equality:
            result = buildSimdAllLanes(buildSimdCompare(id, simdBaseType, simdOp(1), simdOp(2)), /* any */ false);
            break;
        case NI_Vector_op_Inequality:
            result = buildSimdAllLanes(buildSimdCompare(id, simdBaseType, simdOp(1), simdOp(2)), /* any */ true);
            break;
        case NI_PackedSimd_AllTrue: // All elements are non-zero.
            result = buildSimdAllLanes(_builder.CreateIsNotNull(intSimdOp(1)), /* any */ false);
            break;
        case NI_PackedSimd_AnyTrue: // Any bit is set.
            result = buildSimdAllLanes(_builder.CreateIsNotNull(intSimdOp(1)), /* any */ true);
            break;
        case NI_PackedSimd_Bitmask: // The most significant bits of the elements.
            if (isWasm)
            {
                result = _builder.CreateIntrinsic(llvm::Intrinsic::wasm_bitmask, {intVectorType}, {intSimdOp(1)});
            }
            else if ((elementBits == 8) && m_context->Module.getTargetTriple().isX86())
            {
                result = _builder.CreateIntrinsic(llvm::Intrinsic::x86_sse2_pmovmskb_128, {}, {byteSimdOp(1)});
            }
            else
            {
                // On little-endian targets lane zero becomes bit zero of the integer mask.
                Value* signs = _builder.CreateICmpSLT(intSimdOp(1), llvm::Constant::getNullValue(intVectorType));
                Value* bits = _builder.CreateBitCast(signs, _builder.getIntNTy(elementCount));
                result = _builder.CreateZExt(bits, _builder.getInt32Ty());
            }
            break;

        // Widening, narrowing and conversions. Note the base type is that of the source elements.
        case NI_PackedSimd_SignExtendWideningLower: // Sign extension even for unsigned elements.
        case NI_PackedSimd_SignExtendWideningUpper:
        case NI_PackedSimd_ZeroExtendWideningLower: // Zero extension even for signed elements.
        case NI_PackedSimd_ZeroExtendWideningUpper:
        {
            assert(!isFloating && !varTypeIsLong(simdBaseType));
            bool upper = (id == NI_PackedSimd_SignExtendWideningUpper) || (id == NI_PackedSimd_ZeroExtendWideningUpper);
            bool isSigned = (id == NI_PackedSimd_SignExtendWideningLower) || (id == NI_PackedSimd_SignExtendWideningUpper);
            result = buildSimdWiden(simdOp(1), upper, isSigned);
            break;
        }

        case NI_PackedSimd_ConvertNarrowingSaturateSigned:
        case NI_PackedSimd_ConvertNarrowingSaturateUnsigned:
        {
            // Signed source elements, saturated to the signed or unsigned range of the half as wide ones.
            assert((simdBaseType == TYP_SHORT) || (simdBaseType == TYP_INT));
            Type* narrowVectorType = llvm::FixedVectorType::get(_builder.getIntNTy(elementBits / 2), elementCount * 2);
            llvm::Intrinsic::ID intrinsicId = (id == NI_PackedSimd_ConvertNarrowingSaturateSigned)
                                                  ? llvm::Intrinsic::wasm_narrow_signed
                                                  : llvm::Intrinsic::wasm_narrow_unsigned;
            Value* op1Value = simdOp(1);
            Value* op2Value = simdOp(2);
            if (isWasm)
            {
                result = _builder.CreateIntrinsic(intrinsicId, {narrowVectorType, vectorType}, {op1Value, op2Value});
            }
            else
            {
                bool signedResult = id == NI_PackedSimd_ConvertNarrowingSaturateSigned;
                int limit = 1 << ((elementBits / 2) - (signedResult ? 1 : 0));
                auto clamp = [&](Value* value) {
                    Value* minValue = llvm::ConstantInt::getSigned(vectorType, signedResult ? -limit : 0);
                    Value* maxValue = llvm::ConstantInt::getSigned(vectorType, limit - 1);
                    Value* lowerBounded = _builder.CreateBinaryIntrinsic(llvm::Intrinsic::smax, value, minValue);
                    return _builder.CreateBinaryIntrinsic(llvm::Intrinsic::smin, lowerBounded, maxValue);
                };
                llvm::SmallVector<int, 16> mask;
                for (unsigned i = 0; i < elementCount * 2; i++)
                {
                    mask.push_back(i);
                }
                Value* both = _builder.CreateShuffleVector(clamp(op1Value), clamp(op2Value), mask);
                result = _builder.CreateTrunc(both, narrowVectorType);
            }
            break;
        }

        case NI_PackedSimd_ConvertToSingle:
        {
            Type* floatVectorType = getLlvmVectorType(TYP_FLOAT);
            switch (simdBaseType)
            {
                case TYP_INT:
                    result = _builder.CreateSIToFP(simdOp(1), floatVectorType);
                    break;
                case TYP_UINT:
                    result = _builder.CreateUIToFP(simdOp(1), floatVectorType);
                    break;
                case TYP_DOUBLE: // Upper elements are zero, like "f32x4.demote_f64x2_zero".
                {
                    Type* halfFloatVectorType = llvm::FixedVectorType::get(_builder.getFloatTy(), 2);
                    result = buildSimdConcatWithZero(_builder.CreateFPTrunc(simdOp(1), halfFloatVectorType));
                    break;
                }
                default:
                    unreached();
            }
            break;
        }

        case NI_PackedSimd_ConvertToDoubleLower:
        {
            Type* doubleVectorType = getLlvmVectorType(TYP_DOUBLE);
            Value* halfValue = buildSimdHalf(simdOp(1), /* upper */ false);
            switch (simdBaseType)
            {
                case TYP_INT:
                    result = _builder.CreateSIToFP(halfValue, doubleVectorType);
                    break;
                case TYP_UINT:
                    result = _builder.CreateUIToFP(halfValue, doubleVectorType);
                    break;
                case TYP_FLOAT:
                    result = _builder.CreateFPExt(halfValue, doubleVectorType);
                    break;
                default:
                    unreached();
            }
            break;
        }

        case NI_PackedSimd_ConvertToInt32Saturate:
        case NI_PackedSimd_ConvertToUInt32Saturate:
        {
            // Truncating, saturating conversions (NaN converts to zero), with zero upper elements for doubles.
            assert(isFloating);
            llvm::Intrinsic::ID intrinsicId = (id == NI_PackedSimd_ConvertToInt32Saturate) ? llvm::Intrinsic::fptosi_sat
                                                                                         : llvm::Intrinsic::fptoui_sat;
            Type* intResultType = llvm::FixedVectorType::get(_builder.getInt32Ty(), elementCount);
            result = _builder.CreateIntrinsic(intResultType, intrinsicId, {simdOp(1)});
            if (simdBaseType == TYP_DOUBLE)
            {
                result = buildSimdConcatWithZero(result);
            }
            break;
        }

        // Memory accesses. These use alignment 1, like vector loads and stores, see "setSimdAccessAlignment".
        case NI_PackedSimd_LoadScalarVector128: // An element, with zero upper elements.
        {
            Value* addrValue = consumeSimdAddress(node, 1);
            Value* elementValue = _builder.CreateAlignedLoad(elementType, addrValue, llvm::Align(1));
            result = _builder.CreateInsertElement(llvm::Constant::getNullValue(vectorType), elementValue,
                                                  _builder.getInt32(0));
            break;
        }

        case NI_PackedSimd_LoadScalarAndSplatVector128:
        {
            Value* addrValue = consumeSimdAddress(node, 1);
            Value* elementValue = _builder.CreateAlignedLoad(elementType, addrValue, llvm::Align(1));
            result = _builder.CreateVectorSplat(elementCount, elementValue);
            break;
        }

        case NI_PackedSimd_LoadWideningVector128: // Eight bytes of elements, extended per their signedness.
        {
            assert(!isFloating && !varTypeIsLong(simdBaseType));
            Value* addrValue = consumeSimdAddress(node, 1);
            Type* halfVectorType = llvm::FixedVectorType::get(elementType, elementCount / 2);
            Value* halfValue = _builder.CreateAlignedLoad(halfVectorType, addrValue, llvm::Align(1));
            result = isUnsigned ? _builder.CreateZExt(halfValue, wideVectorType())
                                : _builder.CreateSExt(halfValue, wideVectorType());
            break;
        }

        case NI_PackedSimd_LoadScalarAndInsert: // (address, vector, index)
        {
            Value* addrValue = consumeSimdAddress(node, 1);
            Value* vectorValue = simdOp(2);
            Value* indexValue = indexOp(3);
            Value* elementValue = _builder.CreateAlignedLoad(elementType, addrValue, llvm::Align(1));
            result = _builder.CreateInsertElement(vectorValue, elementValue, indexValue);
            break;
        }

        case NI_PackedSimd_StoreSelectedScalar: // (address, vector, index)
        {
            assert(node->TypeIs(TYP_VOID));
            Value* addrValue = consumeSimdAddress(node, 1);
            Value* vectorValue = simdOp(2);
            Value* indexValue = indexOp(3);
            _builder.CreateAlignedStore(_builder.CreateExtractElement(vectorValue, indexValue), addrValue,
                                        llvm::Align(1));
            return;
        }

        default:
            // The importer should only create the nodes we support - see "IsHWIntrinsicSupported".
            JITDUMP("Unsupported hardware intrinsic: %s\n", HWIntrinsicInfo::lookupName(id));
            NYI("LLVM/HWIntrinsic");
    }

    // Normalize the result to the type of the node.
    if (node->TypeIs(TYP_SIMD16))
    {
        result = _builder.CreateBitCast(result, simdLlvmType);
    }
    else if (varTypeIsSIMD(node))
    {
        result = buildSimdResize(_builder.CreateBitCast(result, simdLlvmType), genTypeSize(node));
    }
    else
    {
        Type* nodeLlvmType = getLlvmTypeForVarType(node->TypeGet());
        if (result->getType() != nodeLlvmType)
        {
            // Small elements extracted as "int", or bools produced as "i1".
            assert(result->getType()->isIntegerTy() && nodeLlvmType->isIntegerTy());
            bool isSigned = !result->getType()->isIntegerTy(1) && !isUnsigned;
            result = _builder.CreateIntCast(result, nodeLlvmType, isSigned);
        }
    }

    mapGenTreeToValue(node, result);
}
#endif // FEATURE_HW_INTRINSICS
