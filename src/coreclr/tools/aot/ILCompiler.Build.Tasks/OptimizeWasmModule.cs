// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;

namespace Build.Tasks
{
    // TODO-LLVM: patches the function indices that stack trace data holds after wasm-opt; remove once stack trace data does not
    // identify methods by their function index. See issue #399.
    // NAOT-LLVM: runs wasm-opt over a linked browser module that keeps its stack trace data. That data identifies
    // methods by their function index ("R_WASM_FUNCTION_INDEX_I32" relocations in the data), which wasm-opt changes.
    // The module is linked with "--emit-relocs", so that the locations of those indices are known. wasm-opt gets a
    // copy whose functions are named after their index, and the symbol map it writes gives the new index of each.
    // The functions that have stack trace data are not inlined, so that their frames stay in stack traces. The
    // indices of functions that wasm-opt removed (unused, or folded into an identical function) match no frame.
    public class OptimizeWasmModule : Task
    {
        private const uint R_WASM_FUNCTION_INDEX_I32 = 26;
        private const byte ElementSectionId = 9;
        private const byte DataSectionId = 11;
        private const string NoInlinePrefix = "n$";
        private const string OtherPrefix = "f$";

        // The index written for functions that are no longer in the module. Biased by the runtime, it is still not
        // the index of a frame.
        private const uint RemovedFunctionIndex = int.MaxValue - 2;

        [Required]
        public string WasmOpt { get; set; }

        /// <summary>The linked module. It is optimized in place.</summary>
        [Required]
        public string Module { get; set; }

        /// <summary>The wasm-opt arguments, such as "-Oz".</summary>
        public string Flags { get; set; }

        public override bool Execute()
        {
            byte[] module = File.ReadAllBytes(Module);
            List<Section> sections = ReadSections(module);

            Section dataSection = sections.Find(s => s.Id == DataSectionId);
            List<Segment> segments = dataSection != null ? ReadDataSegments(module, dataSection) : new List<Segment>();
            if (!sections.Exists(s => s.Name == "linking"))
            {
                Log.LogError($"'{Module}' has no relocations. It must be linked with '--emit-relocs'.");
                return false;
            }

            // Active data has a memory address. Threaded modules initialize shared memory
            // from passive segments, where only the offset within the segment is known.
            HashSet<Segment> passiveSegments = new HashSet<Segment>();
            List<Slot> slots = new List<Slot>();
            int dataSectionIndex = sections.IndexOf(dataSection);
            foreach (Section section in sections)
            {
                if (section.Name == null || !section.Name.StartsWith("reloc.", StringComparison.Ordinal))
                    continue;

                Reader reader = new Reader(module, section.PayloadStart);
                uint target = reader.ReadULeb();
                uint count = reader.ReadULeb();
                for (uint i = 0; i < count; i++)
                {
                    uint type = reader.ReadULeb();
                    uint offset = reader.ReadULeb();
                    reader.ReadULeb(); // The symbol.
                    if (HasAddend(type))
                        reader.ReadSLeb();

                    if (target != dataSectionIndex || type != R_WASM_FUNCTION_INDEX_I32)
                        continue;

                    int position = dataSection.BodyStart + (int)offset;
                    Segment segment = segments.Find(s => position >= s.DataStart && position + 4 <= s.DataEnd);
                    if (segment == null)
                    {
                        Log.LogError($"'{Module}': a function index in data at offset {offset} is not in a data segment.");
                        return false;
                    }

                    if (!segment.IsActive)
                        passiveSegments.Add(segment);
                    slots.Add(new Slot
                    {
                        PassiveSegment = segment.IsActive ? null : segment,
                        Address = segment.Address + (uint)(position - segment.DataStart),
                        FunctionIndex = ReadUInt32(module, position)
                    });
                }
            }

            HashSet<uint> noInline = new HashSet<uint>();
            foreach (Slot slot in slots)
                noInline.Add(slot.FunctionIndex);

            // Reflection-visible methods can be identified through their function pointers
            // instead of a function-index relocation. Preserve their frames as well.
            Section elements = sections.Find(s => s.Id == ElementSectionId);
            if (elements != null)
                AddTableFunctions(module, elements, noInline);

            string inputPath = Module + ".opt-in.wasm";
            string outputPath = Module + ".opt-out.wasm";
            string symbolsPath = Module + ".opt.symbols";
            try
            {
                // The input of wasm-opt: the module without its relocations and names, with the functions named after their index.
                using (FileStream input = File.Create(inputPath))
                {
                    input.Write(module, 0, 8);
                    foreach (Section section in sections)
                    {
                        if (section.Name == "name" || section.Name == "linking" || (section.Name != null && section.Name.StartsWith("reloc.", StringComparison.Ordinal)))
                            continue;

                        input.Write(module, section.Start, section.End - section.Start);
                    }

                    byte[] names = CreateNameSection(CountFunctions(module, sections), noInline);
                    input.Write(names, 0, names.Length);
                }

                string preserveSegments = passiveSegments.Count == 0 ? "" : "--skip-pass=memory-packing";
                string arguments = $"--no-inline={NoInlinePrefix}* {Flags} {preserveSegments} -g \"{inputPath}\" -o \"{outputPath}\" --symbolmap=\"{symbolsPath}\"";
                if (!Run(WasmOpt, arguments))
                    return false;

                Dictionary<uint, uint> newIndices = new Dictionary<uint, uint>();
                foreach (string line in File.ReadAllLines(symbolsPath))
                {
                    int separator = line.IndexOf(':');
                    if (separator <= 0)
                        continue;

                    string name = line.Substring(separator + 1).Trim();
                    string prefix = name.StartsWith(NoInlinePrefix, StringComparison.Ordinal) ? NoInlinePrefix :
                                    name.StartsWith(OtherPrefix, StringComparison.Ordinal) ? OtherPrefix : null;
                    if (prefix != null &&
                        uint.TryParse(name.Substring(prefix.Length), NumberStyles.None, CultureInfo.InvariantCulture, out uint oldIndex) &&
                        uint.TryParse(line.Substring(0, separator), NumberStyles.None, CultureInfo.InvariantCulture, out uint newIndex))
                    {
                        newIndices[oldIndex] = newIndex;
                    }
                }

                byte[] optimized = File.ReadAllBytes(outputPath);
                List<Section> optimizedSections = ReadSections(optimized);
                Section optimizedDataSection = optimizedSections.Find(s => s.Id == DataSectionId);
                List<Segment> optimizedSegments = optimizedDataSection != null ? ReadDataSegments(optimized, optimizedDataSection) : new List<Segment>();

                // Match passive payloads before writing any indices. wasm-opt can renumber
                // segments, so neither the original segment index nor a memory address is safe.
                var passiveMap = new Dictionary<Segment, Segment>();
                foreach (Segment source in passiveSegments)
                {
                    int length = source.DataEnd - source.DataStart;
                    List<Segment> matches = optimizedSegments.FindAll(s => !s.IsActive && s.DataEnd - s.DataStart == length &&
                        module.AsSpan(source.DataStart, length).SequenceEqual(optimized.AsSpan(s.DataStart, length)));
                    if (matches.Count != 1)
                    {
                        Log.LogError($"'{Module}': cannot uniquely identify the passive data at offset {source.DataStart} after wasm-opt.");
                        return false;
                    }
                    passiveMap.Add(source, matches[0]);
                }

                int removed = 0;
                foreach (Slot slot in slots)
                {
                    if (!newIndices.TryGetValue(slot.FunctionIndex, out uint newIndex))
                    {
                        newIndex = RemovedFunctionIndex;
                        removed++;
                    }

                    if (slot.PassiveSegment != null)
                    {
                        WriteUInt32(optimized, passiveMap[slot.PassiveSegment].DataStart + (int)slot.Address, newIndex);
                        continue;
                    }

                    // wasm-opt may split and merge active segments, but it leaves the data at its address.
                    Segment segment = optimizedSegments.Find(s => s.IsActive && slot.Address >= s.Address && slot.Address + 4 <= s.Address + (uint)(s.DataEnd - s.DataStart));
                    if (segment == null)
                    {
                        Log.LogError($"'{Module}': the data at address {slot.Address} is not in the module optimized by wasm-opt.");
                        return false;
                    }

                    WriteUInt32(optimized, segment.DataStart + (int)(slot.Address - segment.Address), newIndex);
                }

                Log.LogMessage(MessageImportance.Low, $"Optimized '{Module}': {slots.Count} function indices in data, {removed} of removed functions.");

                using (FileStream output = File.Create(Module))
                {
                    output.Write(optimized, 0, 8);
                    foreach (Section section in optimizedSections)
                    {
                        // The names given above, and the empty sections that llvm-objcopy leaves of the debug
                        // information split off by Emscripten when the module keeps its relocations.
                        if (section.Name != "name" && (section.Name == null || !section.Name.StartsWith(".objcopy.removed", StringComparison.Ordinal)))
                            output.Write(optimized, section.Start, section.End - section.Start);
                    }
                }
            }
            finally
            {
                File.Delete(inputPath);
                File.Delete(outputPath);
                File.Delete(symbolsPath);
            }

            return !Log.HasLoggedErrors;
        }

        private bool Run(string fileName, string arguments)
        {
            Log.LogMessage(MessageImportance.Normal, $"\"{fileName}\" {arguments}");
            ProcessStartInfo startInfo = new ProcessStartInfo(fileName, arguments)
            {
                UseShellExecute = false,
                RedirectStandardError = true,
                RedirectStandardOutput = true,
            };

            using Process process = Process.Start(startInfo);
            System.Threading.Tasks.Task<string> output = process.StandardOutput.ReadToEndAsync();
            string error = process.StandardError.ReadToEnd();
            process.WaitForExit();
            if (process.ExitCode != 0)
            {
                Log.LogError($"wasm-opt failed with exit code {process.ExitCode}: {output.Result}{error}");
                return false;
            }

            return true;
        }

        private static bool HasAddend(uint type)
        {
            switch (type)
            {
                case 3: // R_WASM_MEMORY_ADDR_LEB
                case 4: // R_WASM_MEMORY_ADDR_SLEB
                case 5: // R_WASM_MEMORY_ADDR_I32
                case 8: // R_WASM_FUNCTION_OFFSET_I32
                case 9: // R_WASM_SECTION_OFFSET_I32
                case 11: // R_WASM_MEMORY_ADDR_REL_SLEB
                case 14: // R_WASM_MEMORY_ADDR_LEB64
                case 15: // R_WASM_MEMORY_ADDR_SLEB64
                case 16: // R_WASM_MEMORY_ADDR_I64
                case 17: // R_WASM_MEMORY_ADDR_REL_SLEB64
                case 21: // R_WASM_MEMORY_ADDR_TLS_SLEB
                case 22: // R_WASM_FUNCTION_OFFSET_I64
                case 23: // R_WASM_MEMORY_ADDR_LOCREL_I32
                case 25: // R_WASM_MEMORY_ADDR_TLS_SLEB64
                    return true;
                default:
                    return false;
            }
        }

        private static uint CountFunctions(byte[] module, List<Section> sections)
        {
            uint count = 0;
            Section imports = sections.Find(s => s.Id == 2);
            if (imports != null)
            {
                Reader reader = new Reader(module, imports.BodyStart);
                uint importCount = reader.ReadULeb();
                for (uint i = 0; i < importCount; i++)
                {
                    reader.ReadName();
                    reader.ReadName();
                    byte kind = reader.ReadByte();
                    switch (kind)
                    {
                        case 0: // Function: type index.
                            reader.ReadULeb();
                            count++;
                            break;
                        case 1: // Table: reference type, limits.
                            reader.ReadByte();
                            reader.ReadLimits();
                            break;
                        case 2: // Memory: limits.
                            reader.ReadLimits();
                            break;
                        case 3: // Global: value type, mutability.
                            reader.ReadByte();
                            reader.ReadByte();
                            break;
                        case 4: // Tag: attribute, type index.
                            reader.ReadByte();
                            reader.ReadULeb();
                            break;
                        default:
                            throw new InvalidDataException($"Unknown import kind {kind}.");
                    }
                }
            }

            Section functions = sections.Find(s => s.Id == 3);
            if (functions != null)
                count += new Reader(module, functions.BodyStart).ReadULeb();

            return count;
        }

        private static void AddTableFunctions(byte[] module, Section elements, HashSet<uint> noInline)
        {
            Reader reader = new Reader(module, elements.BodyStart);
            uint count = reader.ReadULeb();
            for (uint i = 0; i < count; i++)
            {
                // wasm-ld emits vectors of function indices in active or passive segments.
                uint flags = reader.ReadULeb();
                if (flags > 3)
                    throw new InvalidDataException("Unsupported element segment encoding.");
                if (flags == 2)
                    reader.ReadULeb(); // Table index.
                if (flags == 0 || flags == 2)
                {
                    if (reader.ReadByte() != 0x41)
                        throw new InvalidDataException("Unsupported element segment offset.");
                    reader.ReadSLeb();
                    if (reader.ReadByte() != 0x0b)
                        throw new InvalidDataException("Unsupported element segment offset.");
                }
                if (flags != 0)
                    reader.ReadByte(); // Element kind.

                uint length = reader.ReadULeb();
                for (uint j = 0; j < length; j++)
                    noInline.Add(reader.ReadULeb());
            }
        }

        private static byte[] CreateNameSection(uint functionCount, HashSet<uint> noInline)
        {
            List<byte> names = new List<byte>();
            WriteULeb(names, functionCount);
            for (uint i = 0; i < functionCount; i++)
            {
                WriteULeb(names, i);
                WriteName(names, (noInline.Contains(i) ? NoInlinePrefix : OtherPrefix) + i.ToString(CultureInfo.InvariantCulture));
            }

            List<byte> content = new List<byte>();
            WriteName(content, "name");
            content.Add(1); // Function names.
            WriteULeb(content, (uint)names.Count);
            content.AddRange(names);

            List<byte> section = new List<byte> { 0 };
            WriteULeb(section, (uint)content.Count);
            section.AddRange(content);
            return section.ToArray();
        }

        private static List<Section> ReadSections(byte[] module)
        {
            if (module.Length < 8 || module[0] != 0 || module[1] != (byte)'a' || module[2] != (byte)'s' || module[3] != (byte)'m')
                throw new InvalidDataException("Not a WebAssembly module.");

            List<Section> sections = new List<Section>();
            Reader reader = new Reader(module, 8);
            while (reader.Position < module.Length)
            {
                Section section = new Section { Start = reader.Position, Id = reader.ReadByte() };
                uint size = reader.ReadULeb();
                section.BodyStart = reader.Position;
                section.End = section.BodyStart + (int)size;
                if (section.Id == 0)
                {
                    section.Name = reader.ReadName();
                    section.PayloadStart = reader.Position;
                }

                sections.Add(section);
                reader.Position = section.End;
            }

            return sections;
        }

        private static List<Segment> ReadDataSegments(byte[] module, Section dataSection)
        {
            List<Segment> segments = new List<Segment>();
            Reader reader = new Reader(module, dataSection.BodyStart);
            uint count = reader.ReadULeb();
            for (uint i = 0; i < count; i++)
            {
                Segment segment = new Segment();
                uint flags = reader.ReadULeb();
                if (flags == 2)
                    reader.ReadULeb(); // The memory index.

                if (flags == 0 || flags == 2)
                {
                    // The offset of an active segment: "i32.const <offset> end".
                    if (reader.ReadByte() != 0x41)
                        throw new InvalidDataException("Unsupported data segment offset.");
                    segment.Address = (uint)reader.ReadSLeb();
                    if (reader.ReadByte() != 0x0b)
                        throw new InvalidDataException("Unsupported data segment offset.");
                    segment.IsActive = true;
                }

                uint size = reader.ReadULeb();
                segment.DataStart = reader.Position;
                segment.DataEnd = segment.DataStart + (int)size;
                reader.Position = segment.DataEnd;
                segments.Add(segment);
            }

            return segments;
        }

        private static uint ReadUInt32(byte[] bytes, int position)
            => (uint)(bytes[position] | bytes[position + 1] << 8 | bytes[position + 2] << 16 | bytes[position + 3] << 24);

        private static void WriteUInt32(byte[] bytes, int position, uint value)
        {
            bytes[position] = (byte)value;
            bytes[position + 1] = (byte)(value >> 8);
            bytes[position + 2] = (byte)(value >> 16);
            bytes[position + 3] = (byte)(value >> 24);
        }

        private static void WriteULeb(List<byte> bytes, uint value)
        {
            do
            {
                byte b = (byte)(value & 0x7f);
                value >>= 7;
                if (value != 0)
                    b |= 0x80;
                bytes.Add(b);
            }
            while (value != 0);
        }

        private static void WriteName(List<byte> bytes, string name)
        {
            byte[] utf8 = Encoding.UTF8.GetBytes(name);
            WriteULeb(bytes, (uint)utf8.Length);
            bytes.AddRange(utf8);
        }

        private sealed class Section
        {
            public byte Id;
            public string Name; // Custom sections only.
            public int Start;
            public int BodyStart;
            public int PayloadStart; // Custom sections: after the name.
            public int End;
        }

        private sealed class Segment
        {
            public bool IsActive;
            public uint Address;
            public int DataStart;
            public int DataEnd;
        }

        private struct Slot
        {
            public Segment PassiveSegment;
            public uint Address;
            public uint FunctionIndex;
        }

        private struct Reader
        {
            private readonly byte[] _bytes;
            public int Position;

            public Reader(byte[] bytes, int position)
            {
                _bytes = bytes;
                Position = position;
            }

            public byte ReadByte() => _bytes[Position++];

            public uint ReadULeb()
            {
                uint result = 0;
                int shift = 0;
                byte b;
                do
                {
                    b = _bytes[Position++];
                    result |= (uint)(b & 0x7f) << shift;
                    shift += 7;
                }
                while ((b & 0x80) != 0);
                return result;
            }

            public long ReadSLeb()
            {
                long result = 0;
                int shift = 0;
                byte b;
                do
                {
                    b = _bytes[Position++];
                    result |= (long)(b & 0x7f) << shift;
                    shift += 7;
                }
                while ((b & 0x80) != 0);
                if (shift < 64 && (b & 0x40) != 0)
                    result |= -1L << shift;
                return result;
            }

            public string ReadName()
            {
                int length = (int)ReadULeb();
                string name = Encoding.UTF8.GetString(_bytes, Position, length);
                Position += length;
                return name;
            }

            public void ReadLimits()
            {
                byte flags = ReadByte();
                ReadULeb();
                if ((flags & 1) != 0)
                    ReadULeb();
            }
        }
    }
}
