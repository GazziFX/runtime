// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// NAOT-LLVM: The logic of the "RelocateMstat" task. It does not use any MSBuild types so it can be unit tested.

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection.Metadata;
using System.Reflection.PortableExecutable;

namespace Build.Tasks
{
    internal static class MstatRelocator
    {
        // The largest IL method header (the fat one), the tiny one is a single byte.
        private const int MaxIlHeaderSize = 12;

        /// <summary>
        /// Decodes the header of an IL method body (ECMA-335 II.25.4).
        /// </summary>
        /// <param name="body">The first bytes of the method body (up to 12 are used).</param>
        public static bool TryDecodeIlHeader(byte[] body, out int headerSize, out int codeSize, out string error)
        {
            headerSize = 0;
            codeSize = 0;
            error = null;

            if (body.Length == 0)
            {
                error = "the method body is empty";
                return false;
            }

            byte first = body[0];
            switch (first & 0x3)
            {
                case 0x2: // CorILMethod_TinyFormat
                    headerSize = 1;
                    codeSize = first >> 2;
                    return true;

                case 0x3: // CorILMethod_FatFormat
                    if (body.Length < MaxIlHeaderSize)
                    {
                        error = "the fat method header is truncated";
                        return false;
                    }

                    // The upper nibble of the second byte of the first 16-bit word is the size of the header in DWORDs.
                    headerSize = 4 * (body[1] >> 4);
                    if (headerSize < MaxIlHeaderSize)
                    {
                        error = $"the fat method header size {headerSize} is invalid";
                        headerSize = 0;
                        return false;
                    }

                    codeSize = BitConverter.ToInt32(body, 4);
                    if (codeSize < 0)
                    {
                        error = $"the method code size {codeSize} is invalid";
                        headerSize = 0;
                        codeSize = 0;
                        return false;
                    }
                    return true;

                default:
                    error = $"the method header format 0x{first & 0x3:x} (first byte 0x{first:x2}) is neither tiny nor fat";
                    return false;
            }
        }

        /// <summary>
        /// Parses the link map written by wasm-ld, returning the total size of the code of each symbol.
        /// </summary>
        public static Dictionary<string, int> ParseLinkMap(TextReader reader)
        {
            char[] whitespace = [' '];
            bool isCode = false;
            Dictionary<string, int> result = new();
            while (reader.ReadLine() is string line)
            {
                string[] parts = line.Split(whitespace, 4, StringSplitOptions.RemoveEmptyEntries);
                if (parts.Length < 4)
                {
                    // Blank and short rows do not describe anything.
                    continue;
                }

                if (parts[3] == "CODE")
                {
                    isCode = true;
                    continue;
                }
                if (!isCode)
                {
                    continue;
                }
                if (parts[3] == "DATA")
                {
                    break;
                }

                string section = parts[3];
                int symbolStart = section.LastIndexOf(":(", StringComparison.Ordinal);
                if (symbolStart > 0 && section[section.Length - 1] == ')')
                {
                    symbolStart += 2;

                    if (!int.TryParse(parts[2], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out int size))
                    {
                        continue;
                    }

                    string symbol = section.Substring(symbolStart, section.Length - symbolStart - 1);
                    if (result.ContainsKey(symbol))
                    {
                        result[symbol] += size;
                    }
                    else
                    {
                        result.Add(symbol, size);
                    }
                }
            }
            return result;
        }

        /// <summary>
        /// Patches the code sizes of the "relocatable" methods in the "Methods" method of the report.
        /// </summary>
        /// <param name="stream">The report, opened for reading and writing.</param>
        /// <param name="linkMap">The sizes of the code symbols.</param>
        /// <param name="warn">Receives the diagnostics for the relocations that are skipped.</param>
        /// <param name="error">Describes the reason when the report is not in a supported format.</param>
        /// <returns>Whether the report was processed.</returns>
        public static bool TryRelocate(Stream stream, IReadOnlyDictionary<string, int> linkMap, Action<string> warn, out string error)
        {
            error = null;

            using PEReader reader = new(stream, PEStreamOptions.LeaveOpen);

            int methodsMethodRva = 0;
            MetadataReader mdReader = reader.GetMetadataReader();
            foreach (MethodDefinitionHandle methodDefHandle in mdReader.MethodDefinitions)
            {
                MethodDefinition methodDef = mdReader.GetMethodDefinition(methodDefHandle);
                if (mdReader.GetString(methodDef.Name) == "Methods")
                {
                    methodsMethodRva = methodDef.RelativeVirtualAddress;
                    break;
                }
            }
            if (methodsMethodRva == 0)
            {
                return true;
            }

            int sectionIndex = reader.PEHeaders.GetContainingSectionIndex(methodsMethodRva);
            if (sectionIndex < 0)
            {
                error = "the \"Methods\" method is not in a section of the file";
                return false;
            }

            BlobReader methodsBody = reader.GetSectionData(methodsMethodRva).GetReader();
            byte[] headerBytes = methodsBody.ReadBytes(Math.Min(MaxIlHeaderSize, methodsBody.RemainingBytes));
            if (!TryDecodeIlHeader(headerBytes, out int ilHeaderSize, out int codeSize, out string headerError))
            {
                error = $"cannot relocate the \"Methods\" method: {headerError}";
                return false;
            }

            SectionHeader section = reader.PEHeaders.SectionHeaders[sectionIndex];
            long ilStartFileOffset = (long)methodsMethodRva - section.VirtualAddress + section.PointerToRawData + ilHeaderSize;

            BlobReader relocs = reader.GetSectionData(".szreloc").GetReader();
            BlobReader names = reader.GetSectionData(".names").GetReader();
            List<(int IlOffset, string Target)> relocList = new();
            while (relocs.RemainingBytes != 0)
            {
                if (relocs.RemainingBytes < 2 * sizeof(int))
                {
                    warn("The relocation table is truncated, ignoring its last bytes.");
                    break;
                }

                int ilOffset = relocs.ReadInt32();
                int nameOffset = relocs.ReadInt32();
                if ((uint)nameOffset >= (uint)names.Length)
                {
                    warn($"Skipping the relocation at IL offset {ilOffset}: the name offset {nameOffset} is outside the names section.");
                    continue;
                }

                names.Offset = nameOffset;
                string target;
                try
                {
                    target = names.ReadSerializedString();
                }
                catch (BadImageFormatException)
                {
                    warn($"Skipping the relocation at IL offset {ilOffset}: the name at offset {nameOffset} is malformed.");
                    continue;
                }

                relocList.Add((ilOffset, target));
            }

            BinaryWriter writer = new(stream);
            foreach (var (ilOffset, target) in relocList)
            {
                if (!linkMap.TryGetValue(target, out int size))
                {
                    continue;
                }

                // The relocation patches a 4-byte immediate of the method.
                if (ilOffset < 0 || (long)ilOffset + sizeof(int) > codeSize)
                {
                    warn($"Skipping the relocation of '{target}': the IL offset {ilOffset} is outside the method body of {codeSize} bytes.");
                    continue;
                }

                long fileOffset = ilStartFileOffset + ilOffset;
                if (fileOffset + sizeof(int) > stream.Length)
                {
                    warn($"Skipping the relocation of '{target}': the file offset {fileOffset} is outside the file.");
                    continue;
                }

                writer.Seek((int)fileOffset, SeekOrigin.Begin);
                writer.Write(size);
            }

            return true;
        }
    }
}
