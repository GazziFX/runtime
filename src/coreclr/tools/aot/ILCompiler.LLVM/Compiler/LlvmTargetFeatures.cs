// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Collections.Generic;
using System.Linq;
using Internal.JitInterface;
using Internal.TypeSystem;

namespace ILCompiler
{
    // The CPU and the features that LLVM may use in all of the code of an application, from the instruction sets that
    // the compilation supports (--instruction-set). The compiler sets them on each function it emits, and the native
    // build passes them to clang, so that the code of the application uses what the hardware requirements allow.
    internal static class LlvmTargetFeatures
    {
        // The code generator only has instruction sets for the 64-bit and 32-bit x86 and for ARM64 targets.
        public static (string Cpu, string Features) Get(TargetArchitecture architecture, InstructionSetSupport support)
        {
            switch (architecture)
            {
                case TargetArchitecture.X64:
                case TargetArchitecture.X86:
                    return GetX86(architecture, support);
                case TargetArchitecture.ARM64:
                    return GetArm64(architecture, support);
                default:
                    return (null, null);
            }
        }

        private static (string, string) GetX86(TargetArchitecture architecture, InstructionSetSupport support)
        {
            // The runtime requires SSE4.2 (with CRC32) and POPCNT, which is the baseline of the instruction sets.
            var features = new List<string> { "+sse4.2", "+popcnt", "+crc32" };
            // A tuning, not a capability. The generic x86-64 tuning rotates with "shld", which takes four cycles on AMD
            // processors and puts a chain of rotations like that of Marvin (the hash of strings) three times longer.
            // "rol" is as fast on all processors.
            features.Add("-fast-shld-rotate");
            string cpu = architecture == TargetArchitecture.X64 ? "x86-64-v2" : null;

            foreach (string name in GetSupportedNames(architecture, support))
            {
                switch (name)
                {
                    case "avx": features.Add("+avx"); break;
                    case "avx2":
                        // The group also has BMI1, BMI2, F16C, FMA, LZCNT and MOVBE.
                        features.AddRange(["+avx2", "+bmi", "+bmi2", "+f16c", "+fma", "+lzcnt", "+movbe"]);
                        if (cpu != null) cpu = "x86-64-v3";
                        break;
                    case "avx512":
                        features.AddRange(["+avx512f", "+avx512bw", "+avx512cd", "+avx512dq", "+avx512vl"]);
                        if (cpu != null) cpu = "x86-64-v4";
                        break;
                    case "avx512v2": features.AddRange(["+avx512vbmi", "+avx512ifma"]); break;
                    case "avx512v3": features.AddRange(["+avx512vbmi2", "+avx512bitalg", "+avx512vnni", "+avx512vpopcntdq"]); break;
                    case "aes": features.AddRange(["+aes", "+pclmul"]); break;
                    case "sha": features.Add("+sha"); break;
                    case "gfni": features.Add("+gfni"); break;
                    case "avxvnni": features.Add("+avxvnni"); break;
                    case "avxifma": features.Add("+avxifma"); break;
                }
            }

            return (cpu, string.Join(',', features.Distinct()));
        }

        private static (string, string) GetArm64(TargetArchitecture architecture, InstructionSetSupport support)
        {
            var features = new List<string>();
            foreach (string name in GetSupportedNames(architecture, support))
            {
                switch (name)
                {
                    case "aes": features.Add("+aes"); break;
                    case "crc": features.Add("+crc"); break;
                    case "dotprod": features.Add("+dotprod"); break;
                    case "rdma": features.Add("+rdm"); break;
                    case "fp16": features.Add("+fullfp16"); break;
                    case "sha1":
                    case "sha2": features.Add("+sha2"); break;
                    case "lse": features.Add("+lse"); break;
                    case "rcpc": features.Add("+rcpc"); break;
                    case "sha3": features.Add("+sha3"); break;
                    case "sm4": features.Add("+sm4"); break;
                }
            }

            return (null, features.Count == 0 ? null : string.Join(',', features.Distinct()));
        }

        private static IEnumerable<string> GetSupportedNames(TargetArchitecture architecture, InstructionSetSupport support) =>
            InstructionSetFlags.ArchitectureToValidInstructionSets(architecture)
                .Where(info => info.Specifiable && support.IsInstructionSetSupported(info.InstructionSet))
                .Select(info => info.Name);
    }
}
