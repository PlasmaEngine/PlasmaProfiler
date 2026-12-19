using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class LineDemoTarget : TargetRules
{
    public LineDemoTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;
        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);
        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;
        ExtraModules.Add("LineDemoModule");
    }
}
