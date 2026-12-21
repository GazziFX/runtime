// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Diagnostics;

using Internal.TypeSystem;

using ILCompiler.DependencyAnalysis.Wasm;

namespace ILCompiler.DependencyAnalysis.Llvm
{
    public enum LlvmValueType : byte
    {
        Void,
        I8,
        I16,
        I32,
        I64,
        Float,
        Double,
        Ptr,
        I64I64,
        I64Double,
        DoubleI64,
        DoubleDouble,
        I64I32,
        I64Float,
        DoubleI32,
        DoubleFloat,
        FloatFloat,
        FloatFloatFloat,
        FloatFloatFloatFloat,
        DoubleDoubleDouble,
        DoubleDoubleDoubleDouble,
        I64I8,
        I64I16,
        DoubleI8,
        DoubleI16,
        Vector64,
        Vector64x2,
        Vector64x3,
        Vector64x4,
        Vector128,
        Vector128x2,
        Vector128x3,
        Vector128x4,
        I128, // NAOT-LLVM: Int128 by value in the native ABI (see "ILlvmStructClassifier").
    }

    // Implemented by the LLVM node factory. The struct classification is "ILlvmStructClassifier".
    public interface ILlvmAbiClassifier
    {
        bool IsWindowsSdkImport(string module, string entryPoint);
    }

    public readonly struct LlvmFunctionType(LlvmValueType result, LlvmValueType[] parameters,
                                             string returnPrefix = null, string[] parameterAttributes = null)
    {
        public LlvmValueType Result { get; } = result;
        public ReadOnlySpan<LlvmValueType> Parameters => parameters;

        // Attributes and calling conventions are used on declarations, definitions and calls,
        // never on instructions that manipulate the parameter or result as a value.
        public string ReturnSignature => returnPrefix + LlvmAbi.GetTypeName(Result);
        public string ParameterSignature(int index) => LlvmAbi.GetTypeName(parameters[index]) + parameterAttributes?[index];

        public static LlvmFunctionType FromWasm(WasmFunctionType type)
        {
            static LlvmValueType Convert(WasmValueType type) => type switch
            {
                WasmValueType.Invalid => LlvmValueType.Void,
                WasmValueType.I32 => LlvmValueType.I32,
                WasmValueType.I64 => LlvmValueType.I64,
                WasmValueType.F32 => LlvmValueType.Float,
                WasmValueType.F64 => LlvmValueType.Double,
                _ => throw new UnreachableException(type.ToString())
            };

            ReadOnlySpan<WasmValueType> wasmParameters = type.Parameters;
            LlvmValueType[] parameters = new LlvmValueType[wasmParameters.Length];
            for (int i = 0; i < parameters.Length; i++)
            {
                parameters[i] = Convert(wasmParameters[i]);
            }

            return new LlvmFunctionType(type.Results.Length == 0 ? LlvmValueType.Void : Convert(type.Results[0]), parameters);
        }

        public WasmFunctionType ToWasm(TargetDetails target)
        {
            WasmValueType Convert(LlvmValueType type) => type switch
            {
                LlvmValueType.Void => WasmValueType.Invalid,
                LlvmValueType.I8 or LlvmValueType.I16 or LlvmValueType.I32 => WasmValueType.I32,
                LlvmValueType.I64 => WasmValueType.I64,
                LlvmValueType.Float => WasmValueType.F32,
                LlvmValueType.Double => WasmValueType.F64,
                LlvmValueType.Ptr => LlvmMethodAbi.GetNaturalIntType(target),
                _ => throw new UnreachableException(type.ToString())
            };

            ReadOnlySpan<LlvmValueType> llvmParameters = Parameters;
            WasmValueType[] wasmParameters = new WasmValueType[llvmParameters.Length];
            for (int i = 0; i < wasmParameters.Length; i++)
            {
                wasmParameters[i] = Convert(llvmParameters[i]);
            }

            return new WasmFunctionType(Convert(Result), wasmParameters);
        }
    }

    // Nodes that represent functions with a compiler-defined (as opposed to a method-derived) LLVM signature.
    public interface ILlvmFunctionNode
    {
        public LlvmFunctionType GetLlvmFunctionType(NodeFactory factory);
    }

    //
    // The LLVM-level signatures of functions. These mirror exactly the function types that the LLVM Jit
    // (src/coreclr/jit/llvmcodegen.cpp, "createFunctionType" and friends) uses for the same methods; pointer
    // types in particular are NOT interchangeable with integers in LLVM IR.
    //
    // Unlike "LlvmMethodAbi", which maps every pointer-like value to an integer:
    //  - Shadow stack, object references, byrefs, unmanaged pointers, function pointers, return buffers,
    //    "by reference" structs and the generic context are 'ptr' (llvmtypes.cpp: "getLlvmTypeForVarType",
    //    "getLlvmTypeForCorInfoType"; llvmlower.cpp: "initializeLlvmArgInfo").
    //  - 'nint' / 'nuint' are integers of the pointer size.
    //  - Small integers are not widened: bool, (s)byte are i8; char, (u)short are i16.
    //  - Enums use their underlying type. Struct classification is shared with the Jit through
    //    ILlvmAbiClassifier, including the distinction between managed and C ABIs.
    //
    public static class LlvmAbi
    {
        // COFF decorations count the original native parameter widths. After ABI
        // lowering, an aggregate may be a pointer and a hidden return buffer may
        // have been added. LLVM's default decoration would count those instead.
        public static string GetNativeImportName(string name, MethodDesc method, MethodSignature signature, bool direct)
        {
            TargetDetails target = method.Context.Target;
            if (!target.IsWindows || target.Architecture is not (TargetArchitecture.X86 or TargetArchitecture.X64))
                return name;

            bool vectorCall = signature.IsLlvmVectorCall(method);
            if (!vectorCall && target.Architecture != TargetArchitecture.X86)
                return name;

            // The LLVM no-mangle prefix belongs only on references in object files.
            string prefix = direct ? "\u0001" : "";
            if (name.Contains('@') || name.StartsWith('?') || name.StartsWith('#'))
                return prefix + name;

            int bytes = 0;
            foreach (TypeDesc parameter in signature)
            {
                int alignment = target.PointerSize;
                bytes += (parameter.GetElementSize().AsInt + alignment - 1) & -alignment;
            }

            if (vectorCall)
                return $"{prefix}{name}@@{bytes}";

            // The runtime already probes undecorated and stdcall names for lazy imports.
            return (method.GetPInvokeMethodCallingConventions() & UnmanagedCallingConventions.CallingConventionMask) switch
            {
                UnmanagedCallingConventions.Fastcall => $"{prefix}@{name}@{bytes}",
                UnmanagedCallingConventions.Stdcall when direct => $"{prefix}_{name}@{bytes}",
                _ => name
            };
        }

        public static string GetTypeName(LlvmValueType type) => type switch
        {
            LlvmValueType.Void => "void",
            LlvmValueType.I8 => "i8",
            LlvmValueType.I16 => "i16",
            LlvmValueType.I32 => "i32",
            LlvmValueType.I64 => "i64",
            LlvmValueType.Float => "float",
            LlvmValueType.Double => "double",
            LlvmValueType.Ptr => "ptr",
            LlvmValueType.I128 => "i128",
            LlvmValueType.Vector64 => "<2 x i32>",
            LlvmValueType.Vector128 => "<4 x i32>",
            _ => "<{ " + string.Join(", ", Array.ConvertAll(GetStructFields(type).ToArray(), GetTypeName)) + " }>"
        };

        // These are also the fields returned to the JIT for a direct aggregate.
        public static ReadOnlySpan<LlvmValueType> GetStructFields(LlvmValueType type) => type switch
        {
            LlvmValueType.I64I64 => [LlvmValueType.I64, LlvmValueType.I64],
            LlvmValueType.I64Double => [LlvmValueType.I64, LlvmValueType.Double],
            LlvmValueType.DoubleI64 => [LlvmValueType.Double, LlvmValueType.I64],
            LlvmValueType.DoubleDouble => [LlvmValueType.Double, LlvmValueType.Double],
            LlvmValueType.I64I32 => [LlvmValueType.I64, LlvmValueType.I32],
            LlvmValueType.I64Float => [LlvmValueType.I64, LlvmValueType.Float],
            LlvmValueType.DoubleI32 => [LlvmValueType.Double, LlvmValueType.I32],
            LlvmValueType.DoubleFloat => [LlvmValueType.Double, LlvmValueType.Float],
            LlvmValueType.FloatFloat => [LlvmValueType.Float, LlvmValueType.Float],
            LlvmValueType.FloatFloatFloat => [LlvmValueType.Float, LlvmValueType.Float, LlvmValueType.Float],
            LlvmValueType.FloatFloatFloatFloat => [LlvmValueType.Float, LlvmValueType.Float, LlvmValueType.Float, LlvmValueType.Float],
            LlvmValueType.DoubleDoubleDouble => [LlvmValueType.Double, LlvmValueType.Double, LlvmValueType.Double],
            LlvmValueType.DoubleDoubleDoubleDouble => [LlvmValueType.Double, LlvmValueType.Double, LlvmValueType.Double, LlvmValueType.Double],
            LlvmValueType.I64I8 => [LlvmValueType.I64, LlvmValueType.I8],
            LlvmValueType.I64I16 => [LlvmValueType.I64, LlvmValueType.I16],
            LlvmValueType.DoubleI8 => [LlvmValueType.Double, LlvmValueType.I8],
            LlvmValueType.DoubleI16 => [LlvmValueType.Double, LlvmValueType.I16],
            LlvmValueType.Vector64 => [LlvmValueType.Vector64],
            LlvmValueType.Vector64x2 => [LlvmValueType.Vector64, LlvmValueType.Vector64],
            LlvmValueType.Vector64x3 => [LlvmValueType.Vector64, LlvmValueType.Vector64, LlvmValueType.Vector64],
            LlvmValueType.Vector64x4 => [LlvmValueType.Vector64, LlvmValueType.Vector64, LlvmValueType.Vector64, LlvmValueType.Vector64],
            LlvmValueType.Vector128 => [LlvmValueType.Vector128],
            LlvmValueType.Vector128x2 => [LlvmValueType.Vector128, LlvmValueType.Vector128],
            LlvmValueType.Vector128x3 => [LlvmValueType.Vector128, LlvmValueType.Vector128, LlvmValueType.Vector128],
            LlvmValueType.Vector128x4 => [LlvmValueType.Vector128, LlvmValueType.Vector128, LlvmValueType.Vector128, LlvmValueType.Vector128],
            _ => throw new UnreachableException(type.ToString())
        };

        public static LlvmValueType GetNaturalIntType(TargetDetails target) =>
            target.PointerSize == 4 ? LlvmValueType.I32 : LlvmValueType.I64;

        // These RuntimeImports are native leaf functions. Other runtime helpers take the managed shadow stack.
        public static UnmanagedCallingConventions? GetLeafImportConvention(MethodDesc method)
        {
            if (!method.IsInternalCall || method.OwningType is not MetadataType type ||
                type.Module != method.Context.SystemModule || type.Name != "RuntimeImports"u8 || type.Namespace != "System.Runtime"u8)
                return null;

            switch (method.GetName())
            {
                case "RhpGetNumThunkBlocksPerMapping" or "RhpGetNumThunksPerBlock" or "RhpGetThunkSize" or
                     "RhpGetThunkDataBlockAddress" or "RhpGetThunkStubsBlockAddress" or "RhpGetThunkBlockSize":
                    TargetDetails target = method.Context.Target;
                    if (target.IsWasm)
                        return null;
                    return target.IsWindows && target.Architecture == TargetArchitecture.X86
                        ? UnmanagedCallingConventions.Fastcall : UnmanagedCallingConventions.Cdecl;

                case "acos" or "acosf" or "acosh" or "acoshf" or "asin" or "asinf" or "asinh" or "asinhf" or
                     "atan" or "atanf" or "atan2" or "atan2f" or "atanh" or "atanhf" or "cbrt" or "cbrtf" or
                     "ceil" or "ceilf" or "cos" or "cosf" or "cosh" or "coshf" or "exp" or "expf" or
                     "floor" or "floorf" or "log" or "logf" or "log2" or "log2f" or "log10" or "log10f" or
                     "pow" or "powf" or "sin" or "sinf" or "sinh" or "sinhf" or "sqrt" or "sqrtf" or
                     "tan" or "tanf" or "tanh" or "tanhf" or "fmod" or "fmodf" or "fma" or "fmaf" or "modf" or "modff":
                    return UnmanagedCallingConventions.Cdecl;

                default:
                    return null;
            }
        }

        public static LlvmFunctionType GetFunctionType(NodeFactory factory, MethodDesc method)
        {
            MethodSignature signature = method.Signature;
            TargetDetails target = method.Context.Target;
            UnmanagedCallingConventions? leafConvention = GetLeafImportConvention(method);
            bool isNative = leafConvention.HasValue || method.IsUnmanagedCallersOnly;
            bool nativeAbi = isNative && !target.IsWasm;
            ILlvmStructClassifier classifier = nativeAbi ? ((CompilerTypeSystemContext)method.Context).LlvmStructClassifier : null;
            bool vectorCall = nativeAbi && signature.IsLlvmVectorCall(method);
            LlvmValueType returnType = GetAbiType(signature.ReturnType, classifier, vectorCall, isReturn: true, out bool isReturnByRef);
            LlvmValueType[] parameters = new LlvmValueType[signature.Length + 5];
            string[] attributes = nativeAbi ? new string[parameters.Length] : null;
            string returnPrefix = null;
            int fastcallRegisters = 0;
            if (nativeAbi)
            {
                if (vectorCall)
                {
                    returnPrefix = "x86_vectorcallcc ";
                    fastcallRegisters = target.Architecture == TargetArchitecture.X86 ? 2 : 0;
                }
                else if (target.Architecture == TargetArchitecture.X86)
                {
                    UnmanagedCallingConventions convention =
                        (signature.Flags & MethodSignatureFlags.UnmanagedCallingConventionMask) != 0
                            ? signature.GetStandaloneMethodSignatureCallingConventions()
                            : leafConvention ?? method.GetUnmanagedCallersOnlyMethodCallingConventions();
                    switch (convention & UnmanagedCallingConventions.CallingConventionMask)
                    {
                        case UnmanagedCallingConventions.Stdcall:
                            returnPrefix = "x86_stdcallcc ";
                            break;
                        case UnmanagedCallingConventions.Fastcall:
                            returnPrefix = "x86_fastcallcc ";
                            fastcallRegisters = 2;
                            break;
                        case UnmanagedCallingConventions.Thiscall:
                            returnPrefix = "x86_thiscallcc ";
                            break;
                    }
                }
                else if (target.Architecture == TargetArchitecture.ARM && target.IsWindows)
                {
                    returnPrefix = "arm_aapcs_vfpcc ";
                }

                if (GetExtension(signature.ReturnType) is string extension)
                {
                    returnPrefix += extension + " ";
                }
            }
            int index = 0;
            if (!isNative)
            {
                parameters[index++] = LlvmValueType.Ptr; // Shadow stack.
            }

            // An explicit 'this' is the first parameter of the signature, but it is passed as 'this'.
            if (!signature.IsStatic)
            {
                parameters[index++] = LlvmValueType.Ptr;
            }

            if (isReturnByRef)
            {
                if (nativeAbi)
                {
                    attributes[index] = $" sret([{signature.ReturnType.GetElementSize().AsInt} x i8])";
                }
                parameters[index++] = LlvmValueType.Ptr;
            }

            if (method.RequiresInstArg())
            {
                parameters[index++] = LlvmValueType.Ptr;
            }

            if (method.IsAsyncCall())
            {
                parameters[index++] = LlvmValueType.Ptr; // Continuation, as in "LlvmMethodAbi".
            }

            bool sysV = nativeAbi && target.Architecture == TargetArchitecture.X64 && !target.IsWindows;
            int gpLeft = 6 - index; // Hidden pointers also occupy general-purpose argument registers.
            int sseLeft = 8;
            int vectorRegisters = 6;
            if (vectorCall)
            {
                for (int i = 0; i < signature.Length && (target.Architecture == TargetArchitecture.X86 || i + index < 6); i++)
                {
                    if (GetAbiType(signature[i], classifier, vectorCall, isReturn: false, out _) is
                        LlvmValueType.Float or LlvmValueType.Double or LlvmValueType.Vector128)
                        vectorRegisters--;
                }
            }
            for (int i = signature.IsExplicitThis ? 1 : 0; i < signature.Length; i++)
            {
                TypeDesc type = signature[i];
                parameters[index] = GetAbiType(type, classifier, vectorCall, isReturn: false, out bool byRefStruct);
                if (nativeAbi)
                {
                    if (vectorCall && parameters[index] > LlvmValueType.Ptr && parameters[index] is not (LlvmValueType.Vector128 or LlvmValueType.I128))
                    {
                        int count = GetStructFields(parameters[index]).Length;
                        if (count <= vectorRegisters)
                        {
                            vectorRegisters -= count;
                            attributes[index++] = " inreg";
                            continue;
                        }
                        parameters[index] = LlvmValueType.Ptr;
                    }
                    if (sysV && !byRefStruct && !TryAllocateSysVRegisters(parameters[index], ref gpLeft, ref sseLeft))
                    {
                        parameters[index] = LlvmValueType.Ptr;
                        byRefStruct = true;
                    }
                    if (byRefStruct && (target.Architecture is TargetArchitecture.X86 or TargetArchitecture.ARM or TargetArchitecture.PowerPC or TargetArchitecture.Mipsel || sysV))
                    {
                        int alignment = target.Architecture == TargetArchitecture.PowerPC
                            ? ((DefType)type).InstanceFieldAlignment.AsInt
                            : target.Architecture is TargetArchitecture.ARM or TargetArchitecture.Mipsel && ((DefType)type).RequiresAlign8()
                            ? 8 : target.PointerSize;
                        attributes[index] = $" byval([{type.GetElementSize().AsInt} x i8]) align {alignment}";
                    }
                    else
                    {
                        if (GetExtension(type) is string extension)
                        {
                            attributes[index] = " " + extension;
                        }
                        if (vectorCall && target.Architecture == TargetArchitecture.X86 &&
                            parameters[index] is LlvmValueType.Float or LlvmValueType.Double or LlvmValueType.Vector128)
                            attributes[index] = " inreg";
                        if (fastcallRegisters != 0 && parameters[index] is LlvmValueType.I8 or LlvmValueType.I16 or LlvmValueType.I32 or LlvmValueType.Ptr)
                        {
                            attributes[index] += " inreg";
                            fastcallRegisters--;
                        }
                    }
                }
                index++;
            }

            Array.Resize(ref parameters, index);
            return new LlvmFunctionType(returnType, parameters, returnPrefix, attributes);
        }

        // Mirrors SysVArgumentRegisters in llvmcodegen.cpp. Scalars spill automatically,
        // but an aggregate must go entirely on the stack if any lane would spill.
        private static bool TryAllocateSysVRegisters(LlvmValueType type, ref int gpLeft, ref int sseLeft)
        {
            if (type <= LlvmValueType.Ptr)
            {
                if (type is LlvmValueType.Float or LlvmValueType.Double)
                    sseLeft = Math.Max(0, sseLeft - 1);
                else
                    gpLeft = Math.Max(0, gpLeft - 1);
                return true;
            }

            if (type == LlvmValueType.I128) // NAOT-LLVM: two general registers, or the stack as a whole.
            {
                if (gpLeft >= 2)
                    gpLeft -= 2;
                return true;
            }

            int gp = 0, sse = 0;
            foreach (LlvmValueType field in GetStructFields(type))
            {
                if (field is LlvmValueType.Float or LlvmValueType.Double)
                    sse++;
                else
                    gp++;
            }
            if (gp > gpLeft || sse > sseLeft)
                return false;
            gpLeft -= gp;
            sseLeft -= sse;
            return true;
        }

        // Mirrors Llvm::annotateNativeSignature. The ABI extends scalar small integers
        // on these targets, but does not extend a struct coerced to the same LLVM type.
        private static string GetExtension(TypeDesc type)
        {
            TargetDetails target = type.Context.Target;
            if (target.Architecture is TargetArchitecture.X86 or TargetArchitecture.ARM or TargetArchitecture.PowerPC or TargetArchitecture.Mipsel ||
                (target.Architecture == TargetArchitecture.X64 && !target.IsWindows) ||
                (target.Architecture == TargetArchitecture.ARM64 && target.IsApplePlatform))
            {
                return type.UnderlyingType.Category switch
                {
                    TypeFlags.SByte or TypeFlags.Int16 => "signext",
                    TypeFlags.Byte or TypeFlags.UInt16 or TypeFlags.Boolean or TypeFlags.Char => "zeroext",
                    _ => null
                };
            }

            return null;
        }

        public static bool TryGetFunctionType(NodeFactory factory, ISymbolNode symbol, out LlvmFunctionType type)
        {
            switch (symbol)
            {
                case ILlvmFunctionNode llvmFunctionNode:
                    type = llvmFunctionNode.GetLlvmFunctionType(factory);
                    return true;
                case IMethodNode { Offset: 0 } methodNode:
                    type = GetFunctionType(factory, methodNode.Method);
                    return true;
                case ExternFunctionSymbolNode externFunctionNode and not IWasmFunctionNode:
                    return factory.ExternFunctionSignatures.TryGetLlvmFunctionType(factory, externFunctionNode.Utf8Name, out type);
                default:
                    type = default;
                    return false;
            }
        }

        private static LlvmValueType GetAbiType(TypeDesc type, ILlvmStructClassifier classifier, bool vectorCall, bool isReturn, out bool indirect)
        {
            indirect = false;
            if (!IsStruct(type))
            {
                return GetTypeForTypeDesc(type);
            }

            LlvmValueType value = classifier != null ? classifier.ClassifyNativeStruct(type, isReturn, vectorCall) :
                LlvmMethodAbi.GetPrimitiveTypeForTrivialWasmStruct(type) is TypeDesc scalar ? GetTypeForTypeDesc(scalar) : LlvmValueType.Void;
            indirect = value == LlvmValueType.Void;
            return indirect && !isReturn ? LlvmValueType.Ptr : value;
        }

        public static LlvmValueType GetTypeForTypeDesc(TypeDesc type)
        {
            switch (type.Category)
            {
                case TypeFlags.Boolean:
                case TypeFlags.SByte:
                case TypeFlags.Byte:
                    return LlvmValueType.I8;

                case TypeFlags.Int16:
                case TypeFlags.UInt16:
                case TypeFlags.Char:
                    return LlvmValueType.I16;

                case TypeFlags.Int32:
                case TypeFlags.UInt32:
                    return LlvmValueType.I32;

                case TypeFlags.Int64:
                case TypeFlags.UInt64:
                    return LlvmValueType.I64;

                case TypeFlags.IntPtr:
                case TypeFlags.UIntPtr:
                    return GetNaturalIntType(type.Context.Target);

                case TypeFlags.Array:
                case TypeFlags.SzArray:
                case TypeFlags.ByRef:
                case TypeFlags.Class:
                case TypeFlags.Interface:
                case TypeFlags.Pointer:
                case TypeFlags.FunctionPointer:
                    return LlvmValueType.Ptr;

                case TypeFlags.Single:
                    return LlvmValueType.Float;

                case TypeFlags.Double:
                    return LlvmValueType.Double;

                case TypeFlags.Enum:
                    return GetTypeForTypeDesc(type.UnderlyingType);

                case TypeFlags.Void:
                    return LlvmValueType.Void;

                default:
                    throw new UnreachableException(type.Category.ToString());
            }
        }

        private static bool IsStruct(TypeDesc type) => type.Category is TypeFlags.ValueType or TypeFlags.Nullable;
    }
}
