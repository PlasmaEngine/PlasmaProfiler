using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class CaptureTestModule : ModuleRules
{
    public CaptureTestModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Test;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        PrivateDependencies.Add("PlasmaProfilerCaptureModule");
        PrivateDependencies.Add("PlasmaProfilerSdkModule");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
