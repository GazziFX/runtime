// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;
using System;
using System.IO;
using System.Text;

namespace Build.Tasks
{
    /// <summary>
    /// Wraps ICU data files in WebAssembly modules, so that they are served as "application/wasm" like the other
    /// binary files of an application. The module has one custom section ("icudata") holding the file; the loader
    /// reads the section back and hands the bytes to the native side. The module is never compiled.
    /// </summary>
    public class WrapIcuDataInWasm : Task
    {
        public const string SectionName = "icudata";

        [Required]
        public ITaskItem[] Files { get; set; }

        [Required]
        public string OutputDirectory { get; set; }

        [Output]
        public ITaskItem[] WrappedFiles { get; set; }

        public override bool Execute()
        {
            Directory.CreateDirectory(OutputDirectory);
            WrappedFiles = new ITaskItem[Files.Length];
            for (int i = 0; i < Files.Length; i++)
            {
                string source = Files[i].ItemSpec;
                string destination = Path.Combine(OutputDirectory, Path.GetFileName(source) + ".wasm");
                if (!File.Exists(destination) || File.GetLastWriteTimeUtc(destination) < File.GetLastWriteTimeUtc(source))
                {
                    File.WriteAllBytes(destination, Wrap(File.ReadAllBytes(source)));
                }

                var item = new TaskItem(destination);
                item.SetMetadata("OriginalName", Path.GetFileName(source));
                WrappedFiles[i] = item;
            }

            return true;
        }

        internal static byte[] Wrap(byte[] data)
        {
            byte[] name = Encoding.ASCII.GetBytes(SectionName);
            using var stream = new MemoryStream(data.Length + 32);
            stream.Write(new byte[] { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 }, 0, 8); // magic, version
            stream.WriteByte(0); // custom section
            WriteLeb128(stream, (uint)(LebSize((uint)name.Length) + name.Length + data.Length));
            WriteLeb128(stream, (uint)name.Length);
            stream.Write(name, 0, name.Length);
            stream.Write(data, 0, data.Length);
            return stream.ToArray();
        }

        private static int LebSize(uint value)
        {
            int size = 1;
            while ((value >>= 7) != 0)
            {
                size++;
            }

            return size;
        }

        private static void WriteLeb128(MemoryStream stream, uint value)
        {
            do
            {
                byte b = (byte)(value & 0x7F);
                value >>= 7;
                stream.WriteByte(value != 0 ? (byte)(b | 0x80) : b);
            }
            while (value != 0);
        }
    }
}
