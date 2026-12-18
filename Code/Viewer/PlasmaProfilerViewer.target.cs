using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

// The desktop viewer: opens .plprof captures and connects to a live application. Built on PlasmaUI (External/PlasmaUI).

public class PlasmaProfilerViewerTarget : TargetRules
{
    public PlasmaProfilerViewerTarget(BuildContext context) : base(context)
    {
        Type = TargetType.Executable;
        OutputName = "PlasmaProfiler";

        SupportedPlatforms.Clear();
        SupportedPlatforms.Add(TargetPlatform.Windows);

        UsePCHFiles = false;
        UseUnityBuild = false;
        UseAdaptiveUnityBuild = false;
        UseIncrementalLinking = true;
        GenerateDebugInfo = true;

        TargetDependencies.Add("PlasmaProfilerCapture");
        TargetDependencies.Add("ProfilerSampling");
        TargetDependencies.Add("UiBase");
        TargetDependencies.Add("UiCore");
        TargetDependencies.Add("UiWidgets");
        TargetDependencies.Add("UiBackendDX12");
        TargetDependencies.Add("UiPlatformWin32");
        TargetDependencies.Add("UiFontFreeType");
        TargetDependencies.Add("UiApp");

        ExtraModules.Add("PlasmaProfilerViewerModule");
    }
}
