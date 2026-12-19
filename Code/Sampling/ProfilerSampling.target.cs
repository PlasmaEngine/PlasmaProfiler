using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class ProfilerSamplingTarget : TargetRules
{
    public ProfilerSamplingTarget(BuildContext context) : base(context)
    {
        Type = TargetType.StaticLibrary;
        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);
        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;
        ExtraModules.Add("ProfilerSamplingModule");
    }
}
