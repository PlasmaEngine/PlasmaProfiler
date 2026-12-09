using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// Codec golden vectors, capture model, analysis, and the SDK writing files and streaming over TCP.

public class CaptureTestTarget : TargetRules
{
    public CaptureTestTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;

        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerCapture");
        TargetDependencies.Add("PlasmaProfilerSdk");

        ExtraModules.Add("CaptureTestModule");
    }
}
