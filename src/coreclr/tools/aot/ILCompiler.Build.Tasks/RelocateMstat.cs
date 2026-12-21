// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Build.Tasks
{
    public class RelocateMstat : Task
    {
        [Required]
        public string MstatFilePath { get; set; }

        [Required]
        public string LinkMapPath { get; set; }

        public override bool Execute()
        {
            // NAOT-LLVM: The relocation logic is in MstatRelocator, which is covered by unit tests.
            Dictionary<string, int> linkMap;
            using (StreamReader reader = new(LinkMapPath, Encoding.UTF8))
            {
                linkMap = MstatRelocator.ParseLinkMap(reader);
            }

            using FileStream stream = File.Open(MstatFilePath, FileMode.Open);
            if (!MstatRelocator.TryRelocate(stream, linkMap, message => Log.LogWarning(message), out string error))
            {
                Log.LogError($"Cannot relocate '{MstatFilePath}': {error}");
                return false;
            }
            return true;
        }
    }
}
