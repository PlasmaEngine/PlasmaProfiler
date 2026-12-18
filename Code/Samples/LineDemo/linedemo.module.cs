using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class LineDemoModule : ModuleRules
{
    public LineDemoModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;
        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
