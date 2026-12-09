using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProfilerSdkTarget : TargetRules
{
    public PlasmaProfilerSdkTarget(BuildContext context) : base(context)
    {
        Type = TargetType.StaticLibrary;
        OutputName = "PlasmaProfilerSdk";

        UsePCHFiles = false;
        UseUnityBuild = false;

        ExtraModules.Add("PlasmaProfilerSdkModule");
    }
}
