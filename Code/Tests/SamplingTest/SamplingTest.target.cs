using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class SamplingTestTarget : TargetRules
{
    public SamplingTestTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;
        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);
        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;
        TargetDependencies.Add("ProfilerSampling");
        ExtraModules.Add("SamplingTestModule");
    }
}
