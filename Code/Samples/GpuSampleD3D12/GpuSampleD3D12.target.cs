using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// A plain Direct3D 12 app timed with the SDK and plasma_profiler_d3d12.h: two graphics passes, async compute and a copy.

public class GpuSampleD3D12Target : TargetRules
{
    public GpuSampleD3D12Target(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;

        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);

        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerSdk");

        ExtraModules.Add("GpuSampleD3D12Module");
    }
}
