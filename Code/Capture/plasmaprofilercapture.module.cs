using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// PPRF codec, the in-memory capture model and analysis (digest, diff, exports).

public class PlasmaProfilerCaptureModule : ModuleRules
{
    public PlasmaProfilerCaptureModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        GeneratedOutputType = ModuleOutputType.StaticLibrary;
        ExportsSymbols = false;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        PublicIncludePaths.Add("include");
        PrivateDependencies.Add("ProfilerZstdModule");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
