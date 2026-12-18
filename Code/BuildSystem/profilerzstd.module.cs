using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// Build only the codec. No CLI, dictionary trainer, legacy codecs or runtime DLL.
public class ProfilerZstdModule : ModuleRules
{
    public ProfilerZstdModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        GeneratedOutputType = ModuleOutputType.StaticLibrary;
        ExportsSymbols = false;
        PCHUsage = PCHUsage.NoPCHs;
        UseUnityBuild = false;
        var lib = PlasmaProfilerRules.ModuleDirectory(context) + "/../../External/zstd/lib";
        SourceDirectory = lib + "/common";
        AdditionalSourceDirectories.Add(lib + "/compress");
        AdditionalSourceDirectories.Add(lib + "/decompress");
        PublicIncludePaths.Add("..");
        PrivateDefinitions.Add("ZSTD_DISABLE_ASM=1");
        PrivateDefinitions.Add("ZSTD_LEGACY_SUPPORT=0");
        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
