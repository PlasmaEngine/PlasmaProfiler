using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SamplingTestModule : ModuleRules
{
    public SamplingTestModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Test;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;
        PrivateDependencies.Add("ProfilerSamplingModule");
        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
