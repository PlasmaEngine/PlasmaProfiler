using System;
using System.IO;
using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class GpuSampleVulkanModule : ModuleRules
{
    public GpuSampleVulkanModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        if (context.Architecture == TargetArchitecture.X86)
        {
            Enabled = false;
            DisabledReason = "The sample is built for 64-bit targets only.";
            return;
        }

        // the Vulkan headers and loader from the Vulkan SDK (Windows) or the system packages (Linux); nothing is vendored
        var vulkanSdk = Environment.GetEnvironmentVariable("VULKAN_SDK") ?? string.Empty;
        if (context.Platform == TargetPlatform.Windows)
        {
            if (vulkanSdk.Length == 0 || !File.Exists(Path.Combine(vulkanSdk, "Include", "vulkan", "vulkan.h")) || !File.Exists(Path.Combine(vulkanSdk, "Lib", "vulkan-1.lib")))
            {
                Enabled = false;
                DisabledReason = "The Vulkan SDK was not found: install it from vulkan.lunarg.com and set VULKAN_SDK.";
                return;
            }
            PublicIncludePaths.Add($"{vulkanSdk}/Include");
            PublicLibraries.Add($"{vulkanSdk}/Lib/vulkan-1.lib");
        }
        else
        {
            if (!File.Exists("/usr/include/vulkan/vulkan.h") && (vulkanSdk.Length == 0 || !File.Exists(Path.Combine(vulkanSdk, "include", "vulkan", "vulkan.h"))))
            {
                Enabled = false;
                DisabledReason = "The Vulkan headers were not found: install libvulkan-dev or the Vulkan SDK.";
                return;
            }
            if (vulkanSdk.Length != 0)
                PublicIncludePaths.Add($"{vulkanSdk}/include");
            PublicSystemLibraries.Add("vulkan");
            PublicSystemLibraries.Add("pthread");
        }

        PrivateDependencies.Add("PlasmaProfilerSdkModule");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
