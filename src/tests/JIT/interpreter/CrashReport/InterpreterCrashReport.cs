// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.Json;
using Xunit;

// A crash report names the bytecode of each interpreted method. Only methods that the optimizer has compiled count as
// optimized, not those that were compiled again because the optimizer does not support them.
public class InterpreterCrashReport
{
    [Fact]
    public static void BytecodeOfMethods()
    {
        string coreRoot = Environment.GetEnvironmentVariable("CORE_ROOT")!;
        if (Directory.GetFiles(coreRoot, "*clrinterpreter*").Length == 0)
        {
            Console.WriteLine("This runtime has no interpreter.");
            return;
        }

        string directory = Directory.CreateTempSubdirectory("InterpreterCrashReport").FullName;
        try
        {
            using Process process = new();
            process.StartInfo.FileName = Path.Combine(coreRoot, "corerun");
            process.StartInfo.Arguments = "InterpreterCrash.dll";
            process.StartInfo.UseShellExecute = false;
            IDictionary<string, string?> environment = process.StartInfo.Environment;
            environment.Remove("DOTNET_DbgEnableMiniDump");
            environment.Remove("DOTNET_EnableCrashReport");
            environment["DOTNET_EnableCrashReportOnly"] = "1";
            environment["DOTNET_CrashReportRootPath"] = directory;
            environment["DOTNET_Interpreter"] = "InterpreterCrash:*";
            environment["DOTNET_InterpTieredCompilation"] = "2";
            environment["DOTNET_InterpTieringThreshold"] = "1";
            process.Start();
            if (!process.WaitForExit(TimeSpan.FromMinutes(5)))
            {
                process.Kill();
                Assert.Fail("The process did not end.");
            }

            string report = File.ReadAllText(Directory.GetFiles(directory, "*.crashreport.json", SearchOption.AllDirectories).Single());
            bool hasOptimizer = Directory.GetFiles(coreRoot, "*clrjit_universal_interp_*").Length != 0;
            Assert.Equal(hasOptimizer ? "optimized" : "initial", BytecodeOf(report, "InterpreterCrash.Optimized"));
            Assert.Equal("initial", BytecodeOf(report, "InterpreterCrash.NotOptimized"));
        }
        finally
        {
            Directory.Delete(directory, recursive: true);
        }
    }

    private static string? BytecodeOf(string report, string method)
    {
        using JsonDocument document = JsonDocument.Parse(report);
        return document.RootElement.GetProperty("payload").GetProperty("threads").EnumerateArray()
            .SelectMany(thread => thread.GetProperty("stack_frames").EnumerateArray())
            .Where(frame => frame.TryGetProperty("method_name", out JsonElement name) && name.GetString() == method)
            .Select(frame => frame.TryGetProperty("bytecode", out JsonElement bytecode) ? bytecode.GetString() : null)
            .Single();
    }
}
