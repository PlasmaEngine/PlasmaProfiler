using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProfilerCaptureTarget : TargetRules
{
    public PlasmaProfilerCaptureTarget(BuildContext context) : base(context)
    {
        Type = TargetType.StaticLibrary;
        OutputName = "PlasmaProfilerCapture";

        UsePCHFiles = false;
        UseUnityBuild = false;

        ExtraModules.Add("PlasmaProfilerCaptureModule");
    }
}
