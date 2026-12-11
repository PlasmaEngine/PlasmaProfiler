using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class GpuSampleD3D12Module : ModuleRules
{
    public GpuSampleD3D12Module(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        if (context.Platform != TargetPlatform.Windows || context.Architecture == TargetArchitecture.X86)
        {
            Enabled = false;
            DisabledReason = "Direct3D 12 needs Windows x64.";
            return;
        }

        PrivateDependencies.Add("PlasmaProfilerSdkModule");

        // the OS and the Windows SDK only: Direct3D 12, DXGI and the HLSL compiler that ships with Windows
        PublicSystemLibraries.Add("d3d12");
        PublicSystemLibraries.Add("dxgi");
        PublicSystemLibraries.Add("d3dcompiler");
        PublicSystemLibraries.Add("user32");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
