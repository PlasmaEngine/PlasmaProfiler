using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProfilerCliModule : ModuleRules
{
    public PlasmaProfilerCliModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        PrivateDependencies.Add("PlasmaProfilerCaptureModule");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
