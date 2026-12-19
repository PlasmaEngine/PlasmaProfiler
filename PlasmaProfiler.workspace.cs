using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProfilerWorkspace : WorkspaceRules
{
    public PlasmaProfilerWorkspace(BuildContext context) : base(context)
    {
        // Client SDK and capture library, the command-line tool, the samples and the tests.
        TargetNames.Add("PlasmaProfilerSdk");
        TargetNames.Add("PlasmaProfilerCapture");
        TargetNames.Add("PlasmaProfilerCli");
        TargetNames.Add("SdkSample");
        TargetNames.Add("CaptureTest");
        TargetNames.Add("PlasmaProfilerViewer");
        TargetNames.Add("GpuSampleD3D12");
        TargetNames.Add("GpuSampleVulkan");
        TargetNames.Add("ProfilerSampling");
        TargetNames.Add("SamplingTest");
        TargetNames.Add("LineDemo");
    }
}
