using System.IO;
using System.Runtime.CompilerServices;
using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

/// <summary>
/// Shared settings for Plasma Profiler's module rules.
/// </summary>
public static class PlasmaProfilerRules
{
    /// <summary>
    /// The folder of the calling rule file, relative to the project root (forward slashes), for
    /// <c>ModuleRules.SourceDirectory</c>. It holds wherever the checkout is, including as a submodule of another repository.
    /// </summary>
    public static string ModuleDirectory(BuildContext context, [CallerFilePath] string ruleFile = "")
    {
        var directory = Path.GetDirectoryName(ruleFile) ?? string.Empty;
        return Path.GetRelativePath(context.ProjectRoot, directory).Replace('\\', '/');
    }

    /// <summary>
    /// Language and warning settings every Plasma Profiler module uses. The code depends on the C and C++ standard
    /// libraries and the OS only.
    /// </summary>
    public static void ApplyCommonSettings(ModuleRules module)
    {
        module.CStandard = CStandard.C17;
        module.CppStandard = CppStandard.Cpp20;
        module.EnableExceptions = true;
        module.TreatWarningsAsErrors = false;
    }
}
