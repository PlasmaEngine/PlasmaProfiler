using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// A plain C program instrumented with the SDK.

public class SdkSampleTarget : TargetRules
{
    public SdkSampleTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;

        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerSdk");

        ExtraModules.Add("SdkSampleModule");
    }
}
