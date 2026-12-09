using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// The client SDK: plasma_profiler.h + plasma_profiler.c. Engines that do not use PlasmaBuild copy those two files instead.

public class PlasmaProfilerSdkModule : ModuleRules
{
    public PlasmaProfilerSdkModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        GeneratedOutputType = ModuleOutputType.StaticLibrary;
        ExportsSymbols = false;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        PublicIncludePaths.Add("include");

        ConfigureForPlatform(TargetPlatform.Windows, () =>
        {
            PublicSystemLibraries.Add("ws2_32.lib");
        });

        ConfigureForPlatform(TargetPlatform.Linux, () =>
        {
            PublicSystemLibraries.Add("pthread");
        });

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
