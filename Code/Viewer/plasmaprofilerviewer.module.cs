using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProfilerViewerModule : ModuleRules
{
    public PlasmaProfilerViewerModule(BuildContext context) : base(context)
    {
        Type = ModuleType.Runtime;
        SourceDirectory = PlasmaProfilerRules.ModuleDirectory(context);
        PCHUsage = PCHUsage.NoPCHs;

        if (context.Platform != TargetPlatform.Windows || context.Architecture == TargetArchitecture.X86)
        {
            Enabled = false;
            DisabledReason = "The viewer uses PlasmaUI's Windows DirectX 12 backend.";
            return;
        }

        // Sources include their own headers as <Viewer/...>.
        PublicIncludePaths.Add("..");

        PrivateDependencies.Add("PlasmaProfilerCaptureModule");
        PrivateDependencies.Add("ProfilerSamplingModule");
        PrivateDependencies.Add("UiBaseModule");
        PrivateDependencies.Add("UiCoreModule");
        PrivateDependencies.Add("UiWidgetsModule");
        PrivateDependencies.Add("UiBackendDX12Module");
        PrivateDependencies.Add("UiPlatformWin32Module");
        PrivateDependencies.Add("UiFontFreeTypeModule");
        PrivateDependencies.Add("UiAppModule");
        PublicSystemLibraries.Add("comctl32");
        PublicSystemLibraries.Add("shell32");

        PlasmaProfilerRules.ApplyCommonSettings(this);
    }
}
