using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SdkSampleModule : ModuleRules
{
    public SdkSampleModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        PrivateDependencies.Add("PlasmaProfilerSdkModule");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
