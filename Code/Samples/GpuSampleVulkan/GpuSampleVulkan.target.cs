using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// A plain Vulkan app timed with the SDK and plasma_profiler_vulkan.h: two render passes, async compute and a transfer.

public class GpuSampleVulkanTarget : TargetRules
{
    public GpuSampleVulkanTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;

        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);
        SupportedPlatforms.Add(TargetPlatform.Linux);

        UsePCHFiles = false;
        UseUnityBuild = false;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerSdk");

        ExtraModules.Add("GpuSampleVulkanModule");
    }
}
