// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Microsoft.Build.Framework;
using Microsoft.Build.Utilities;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace Build.Tasks
{
    // NAOT-LLVM: compiles the bitcode modules written by ILC to object files, a process per module.
    // Hundreds of small modules are cheaper to run from here than as one MSBuild project instance each.
    public class CompileLlvmModules : Microsoft.Build.Utilities.Task, ICancelableTask
    {
        private readonly CancellationTokenSource _cancellation = new CancellationTokenSource();

        /// <summary>The modules to compile. The "NativeObject" metadata of an item is the file to produce.</summary>
        [Required]
        public ITaskItem[] Modules { get; set; }

        [Required]
        public string Compiler { get; set; }

        /// <summary>The arguments that follow the input and output files.</summary>
        public string Arguments { get; set; }

        /// <summary>Environment variables for the compiler, as "name=value".</summary>
        public string[] EnvironmentVariables { get; set; }

        public void Cancel() => _cancellation.Cancel();

        public override bool Execute()
        {
            string compiler = Compiler.Trim().Trim('"');
            var environment = new List<KeyValuePair<string, string>>();
            foreach (string variable in EnvironmentVariables ?? Array.Empty<string>())
            {
                int separator = variable.IndexOf('=');
                if (separator <= 0)
                {
                    Log.LogError($"The environment variable '{variable}' is not in the format 'name=value'.");
                    return false;
                }

                environment.Add(new KeyValuePair<string, string>(variable.Substring(0, separator), variable.Substring(separator + 1)));
            }

            // The biggest modules go first, so that they do not end up running alone at the end.
            ITaskItem[] modules = Modules
                .OrderByDescending(module => new FileInfo(module.ItemSpec) is { Exists: true } file ? file.Length : 0)
                .ToArray();

            var exitCodes = new int[modules.Length];
            var outputs = new string[modules.Length];
            var options = new ParallelOptions { MaxDegreeOfParallelism = Environment.ProcessorCount, CancellationToken = _cancellation.Token };
            try
            {
                Parallel.For(0, modules.Length, options, index =>
                {
                    ITaskItem module = modules[index];
                    // NAOT-LLVM: The object appears under its name only when it is complete. A build which is killed leaves
                    // no partial object behind that a later build takes for an up-to-date one.
                    string objectPath = module.GetMetadata("NativeObject");
                    string temporaryPath = objectPath + ".tmp";
                    var startInfo = new ProcessStartInfo(compiler)
                    {
                        Arguments = $"\"{module.ItemSpec}\" -o \"{temporaryPath}\" {Arguments}",
                        UseShellExecute = false,
                        RedirectStandardOutput = true,
                        RedirectStandardError = true,
                        CreateNoWindow = true,
                    };
                    foreach (KeyValuePair<string, string> variable in environment)
                    {
                        startInfo.Environment[variable.Key] = variable.Value;
                    }

                    var output = new StringBuilder();
                    try
                    {
                        using Process process = Process.Start(startInfo);
                        using CancellationTokenRegistration registration = _cancellation.Token.Register(() =>
                        {
                            try { process.Kill(); } catch (Exception) { }
                        });
                        process.OutputDataReceived += (_, e) => { if (e.Data != null) lock (output) output.AppendLine(e.Data); };
                        process.ErrorDataReceived += (_, e) => { if (e.Data != null) lock (output) output.AppendLine(e.Data); };
                        process.BeginOutputReadLine();
                        process.BeginErrorReadLine();
                        process.WaitForExit();
                        exitCodes[index] = process.ExitCode;
                        outputs[index] = output.ToString();
                        if (exitCodes[index] == 0 && !_cancellation.IsCancellationRequested)
                        {
                            File.Delete(objectPath);
                            File.Move(temporaryPath, objectPath);
                        }
                    }
                    catch (Exception ex)
                    {
                        exitCodes[index] = -1;
                        outputs[index] = ex.Message;
                    }

                    if (File.Exists(temporaryPath))
                    {
                        try { File.Delete(temporaryPath); } catch (IOException) { }
                    }
                });
            }
            catch (OperationCanceledException)
            {
                return false;
            }

            bool success = true;
            for (int index = 0; index < modules.Length; index++)
            {
                int exitCode = exitCodes[index];
                string output = outputs[index];
                if (exitCode != 0)
                {
                    Log.LogError($"Compiling '{modules[index].ItemSpec}' failed with exit code {exitCode}:{Environment.NewLine}{output}");
                    success = false;
                }
                else if (output.Length != 0)
                {
                    Log.LogMessage(MessageImportance.High, $"'{modules[index].ItemSpec}': {output.TrimEnd()}");
                }
            }

            return success;
        }
    }
}
