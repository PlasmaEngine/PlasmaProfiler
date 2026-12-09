using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// plasmaprof: headless digest, diff and export of .plprof captures.

public class PlasmaProfilerCliTarget : TargetRules
{
    public PlasmaProfilerCliTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;
        OutputName = "plasmaprof";

        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerCapture");

        ExtraModules.Add("PlasmaProfilerCliModule");
    }
}
