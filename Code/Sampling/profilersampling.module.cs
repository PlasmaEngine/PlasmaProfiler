using System;
using System.IO;
using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class ProfilerSamplingModule : ModuleRules
{
    public ProfilerSamplingModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;
        GeneratedOutputType = ModuleOutputType.StaticLibrary;
        ExportsSymbols = false;
        PublicIncludePaths.Add("include");
        PublicSystemLibraries.Add("advapi32");
        PublicSystemLibraries.Add("ole32");
        PublicSystemLibraries.Add("oleaut32");
        PublicSystemLibraries.Add("bcrypt");

        // Optional, header-only at build time. Never download or register DIA.
        var vs = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Microsoft Visual Studio");
        foreach (var version in new[] { "18", "2022" })
        foreach (var edition in new[] { "Enterprise", "Professional", "Community", "BuildTools" })
        {
            var inc = Path.Combine(vs, version, edition, "DIA SDK", "include");
            if (File.Exists(Path.Combine(inc, "dia2.h")))
            {
                PrivateIncludePaths.Add(inc);
                PlasmaProfilerRules.ApplyCommonSettings(this);
                return;
            }
        }
        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
