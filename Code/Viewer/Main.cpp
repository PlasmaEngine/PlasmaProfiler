#include <UiBase/UiLog.h>
#include <Viewer/ViewerApp.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
  /// PlasmaProfiler [capture.plprof] [--demo] [--connect host[:port]]
  /// Testing: --snapshot <path.bmp> --size WxH --page 0-9 --tab N --select first[-last] --scope <name> --mouse x,y --compare-demo --wait <ms> --stop-capture
  ///          --click x,y --double-click x,y --drag x0,y0,x1,y1 --wheel x,y,dy[,c|s] (played in order before the snapshot)
  ppv::Options ParseCommandLine(int argc, const char** argv)
  {
    ppv::Options o;
    for (int i = 1; i < argc; ++i)
    {
      const bool bHasValue = i + 1 < argc;
      const char* a = argv[i];
      if (bHasValue && strcmp(a, "--snapshot") == 0)
        o.snapshotPath = argv[++i];
      else if (bHasValue && strcmp(a, "--group") == 0)
        o.group = argv[++i];
      else if (bHasValue && strcmp(a, "--save-snapshot-capture") == 0)
        o.saveSnapshotCapture = argv[++i];
      else if (strcmp(a, "--resume-capture") == 0)
        o.resumeCapture = true;
      else if (bHasValue && strcmp(a, "--drop") == 0)
        o.dropPath = argv[++i];
      else if (bHasValue && strcmp(a, "--size") == 0)
      {
        int w = 0, h = 0;
        if (sscanf_s(argv[++i], "%dx%d", &w, &h) == 2 && w >= 640 && h >= 400)
          o.size = plUiSizeU32(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
      }
      else if (bHasValue && strcmp(a, "--page") == 0)
        o.page = static_cast<std::uint32_t>(atoi(argv[++i]));
      else if (bHasValue && strcmp(a, "--tab") == 0)
        o.tab = atoi(argv[++i]);
      else if (bHasValue && strcmp(a, "--select") == 0)
      {
        int first = 0, last = 0;
        const int n = sscanf_s(argv[++i], "%d-%d", &first, &last);
        if (n >= 1)
        {
          o.selFirst = first;
          o.selLast = n == 2 ? last : first;
        }
      }
      else if (bHasValue && strcmp(a, "--scope") == 0)
        o.scope = argv[++i];
      else if (bHasValue && strcmp(a, "--mouse") == 0)
        sscanf_s(argv[++i], "%f,%f", &o.mouseX, &o.mouseY);
      else if (bHasValue && strcmp(a, "--connect") == 0)
        o.host = argv[++i];
      else if (bHasValue && (strcmp(a, "--click") == 0 || strcmp(a, "--double-click") == 0))
      {
        ppv::Options::Gesture g;
        g.doubleClick = a[2] == 'd';
        if (sscanf_s(argv[++i], "%f,%f", &g.from.x, &g.from.y) == 2)
        {
          g.to = g.from;
          o.gestures.push_back(g);
        }
      }
      else if (bHasValue && strcmp(a, "--wheel") == 0)
      {
        // x,y,delta[,c|s] where c holds Ctrl and s holds Shift
        ppv::Options::Gesture g;
        char mods[8] = {};
        if (sscanf_s(argv[++i], "%f,%f,%f,%7s", &g.from.x, &g.from.y, &g.wheel, mods, static_cast<unsigned>(sizeof(mods))) >= 3)
        {
          g.to = g.from;
          g.ctrl = strchr(mods, 'c') != nullptr;
          g.shift = strchr(mods, 's') != nullptr;
          o.gestures.push_back(g);
        }
      }
      else if (bHasValue && strcmp(a, "--drag") == 0)
      {
        ppv::Options::Gesture g;
        if (sscanf_s(argv[++i], "%f,%f,%f,%f", &g.from.x, &g.from.y, &g.to.x, &g.to.y) == 4)
          o.gestures.push_back(g);
      }
      else if (bHasValue && strcmp(a, "--wait") == 0)
        o.waitMs = static_cast<std::uint32_t>(atoi(argv[++i]));
      else if (strcmp(a, "--stop-capture") == 0)
        o.stopCapture = true;
      else if (strcmp(a, "--demo") == 0)
        o.demo = true;
      else if (strcmp(a, "--no-settings") == 0)
        o.noSettings = true;
      else if (strcmp(a, "--sample-demo") == 0)
        o.sampleDemo = true;
      else if (strcmp(a, "--compare-demo") == 0)
        o.compareDemo = true;
      else if (a[0] != '-')
        o.openPath = a;
    }
    return o;
  }
} // namespace

int main(int argc, const char** argv)
{
  const ppv::Options options = ParseCommandLine(argc, argv);
  const auto& path = options.openPath;
  if ((options.sampleDemo || (path.size() >= 4 && _stricmp(path.c_str() + path.size() - 4, ".etl") == 0)) &&
      (!options.host.empty() || !options.dropPath.empty() || options.demo || options.compareDemo || (options.sampleDemo && !path.empty())))
  {
    std::fprintf(stderr, "Open offline samples separately from a capture or live connection.\n");
    return 1;
  }

  // micro sign and middle dot, besides the code points every PlasmaUI font has
  static const std::uint32_t kExtraCodepoints[] = {0xB5, 0xB7};

  plUiAppDesc desc;
  desc.m_sTitle = "Plasma Profiler";
  desc.m_Size = plUiSizeU32(1440, 900);
  desc.m_MinSize = plUiSizeU32(1024, 640);
  if (!options.noSettings && options.snapshotPath.empty())
    desc.m_sAppName = "PlasmaProfiler";
  desc.m_bHeadless = !options.snapshotPath.empty();
  desc.m_ExtraCodepoints = std::span(kExtraCodepoints);

  int iExitCode = 1;
  {
    plUiApp uiApp;
    if (uiApp.Startup(desc).Failed())
      plUiLog::Error("Plasma Profiler: failed to start the DirectX 12 backend, the window or the fonts.");
    else
    {
      ppv::ViewerApp app(uiApp);
      app.Initialize(options);
      iExitCode = options.snapshotPath.empty() ? app.RunInteractive() : app.RunSnapshot(options);
    }
    uiApp.Shutdown();
  }

  return iExitCode;
}
