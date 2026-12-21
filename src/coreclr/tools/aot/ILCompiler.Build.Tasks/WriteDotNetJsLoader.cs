// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;
using System.IO;

namespace Build.Tasks
{
    /// <summary>
    /// Writes the JS loader ("dotnet.js") of an application: the loader of the runtime with the boot config
    /// of the application in place of the empty one. The text of the loader does not pass through MSBuild,
    /// which would change its backslashes on Unix.
    /// </summary>
    public class WriteDotNetJsLoader : Task
    {
        private const string BootConfigPlaceholder = "/*! dotnetBootConfig */{}";

        [Required]
        public string SourcePath { get; set; }

        [Required]
        public string DestinationPath { get; set; }

        [Required]
        public string BootConfig { get; set; }

        public override bool Execute()
        {
            string loader = File.ReadAllText(SourcePath);
            if (!loader.Contains(BootConfigPlaceholder))
            {
                Log.LogError($"'{SourcePath}' does not contain the boot config placeholder '{BootConfigPlaceholder}'.");
                return false;
            }

            loader = loader.Replace(BootConfigPlaceholder, BootConfig);
            if (!File.Exists(DestinationPath) || File.ReadAllText(DestinationPath) != loader)
            {
                File.WriteAllText(DestinationPath, loader);
            }

            return true;
        }
    }
}
