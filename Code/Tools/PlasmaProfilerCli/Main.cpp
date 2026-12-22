// plasmaprof: headless reader for .plprof captures. Prints summaries, compares captures and exports them.

#include <pprf/Analysis.h>
#include <pprf/Capture.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace
{
  void PrintUsage()
  {
    std::cout << "plasmaprof - Plasma Profiler capture tool\n"
                 "\n"
                 "Usage:\n"
                 "  plasmaprof info <capture.plprof>\n"
                 "  plasmaprof repack <input.plprof> <output.plprof> <v2|v3|zstd>\n"
                 "  plasmaprof digest <capture.plprof> [-o <out.md>] [--top <n>]\n"
                 "  plasmaprof diff <base.plprof> <test.plprof> [-o <out.md>] [--fail-pct <percent>] [--min-delta-ms <ms>]\n"
                 "  plasmaprof export-chrome <capture.plprof> <out.json>\n"
                 "  plasmaprof export-csv <capture.plprof> <out.csv>\n"
                 "\n"
                 "diff exits with code 1 when --fail-pct is given and the p95 frame time or a scope regressed by more than that.\n";
  }

  std::optional<pprf::Capture> LoadOrReport(const std::string& path)
  {
    std::string error;
    std::optional<pprf::Capture> capture = pprf::Capture::Load(path, &error);
    if (!capture)
      std::cerr << "error: " << error << "\n";
    return capture;
  }

  bool WriteText(const std::string& path, const std::string& text)
  {
    if (path.empty())
    {
      std::cout << text;
      return true;
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out)
    {
      std::cerr << "error: cannot write '" << path << "'\n";
      return false;
    }

    std::cout << "Wrote " << path << "\n";
    return true;
  }

  /// Splits arguments into positional ones and "--name value" / "-o value" options.
  struct Args
  {
    std::vector<std::string> positional;
    std::string output;
    std::size_t top = 15;
    double failPct = 0;
    double minDeltaMs = 0.05;
    bool ok = true;
  };

  Args ParseArgs(int argc, char** argv, int first)
  {
    Args args;

    for (int i = first; i < argc; ++i)
    {
      const std::string a = argv[i];
      const bool hasValue = i + 1 < argc;

      if ((a == "-o" || a == "--output") && hasValue)
        args.output = argv[++i];
      else if (a == "--top" && hasValue)
        args.top = static_cast<std::size_t>(std::strtoul(argv[++i], nullptr, 10));
      else if (a == "--fail-pct" && hasValue)
        args.failPct = std::strtod(argv[++i], nullptr);
      else if (a == "--min-delta-ms" && hasValue)
        args.minDeltaMs = std::strtod(argv[++i], nullptr);
      else if (a.size() > 1 && a[0] == '-')
      {
        std::cerr << "error: unknown option '" << a << "'\n";
        args.ok = false;
      }
      else
        args.positional.push_back(a);
    }

    return args;
  }

  int Info(const Args& args)
  {
    if (args.positional.size() != 1)
    {
      PrintUsage();
      return 2;
    }

    const std::optional<pprf::Capture> capture = LoadOrReport(args.positional[0]);
    if (!capture)
      return 1;

    const pprf::Hello& hello = capture->GetHello();
    std::cout << "App:        " << hello.appName << "\n";
    std::cout << "Platform:   " << hello.platform << "\n";
    std::cout << "Process:    " << hello.processId << "\n";
    if (hello.capabilities)
      std::cout << "Capabilities: 0x" << std::hex << *hello.capabilities << std::dec << "\n";
    std::array<std::size_t, 256> queues{};
    for (const auto& frame : capture->GetFrames())
      for (const auto& gpu : frame.gpu)
        for (const auto& pass : gpu.passes)
          ++queues[static_cast<unsigned>(pass.queue)];
    for (unsigned q = 0; q < queues.size(); ++q)
      if (queues[q])
        std::cout << "GPU " << pprf::ToString(static_cast<pprf::GpuQueue>(q)) << ": " << queues[q] << " passes\n";
    std::cout << "Budget:     " << hello.frameBudgetMs << " ms\n";
    std::cout << "Frames:     " << capture->GetFrames().size() << "\n";
    std::cout << "Threads:    " << capture->GetThreads().size() << "\n";

    for (const pprf::ThreadEntry& t : capture->GetThreads())
      std::cout << "  " << t.threadId << "  " << pprf::ToString(t.kind) << "  " << capture->GetThreadName(t.threadId) << "\n";

    std::cout << "Markers:    " << capture->GetMarkers().size() << "\n";
    std::cout << "Hitches:    " << capture->GetHitches().size() << "\n";
    std::cout << "Memory:     " << capture->GetMemory().size() << " samples\n";
    std::cout << "Modules:    " << capture->GetModules().size() << "\n";
    std::cout << "Stacks:     " << capture->GetStackCount() << "\n";
    std::cout << "Symbols:    " << capture->GetSymbolCount() << "\n";
    std::cout << "Leak reports: " << capture->GetLeakReports().size() << "\n";
    for (const auto& group : capture->GetGroups())
      std::cout << "Group " << group.desc.id << " v" << group.desc.revision << ": " << group.desc.rows.size()
                << " rows, " << group.desc.metrics.size() << " metrics, " << group.samples.size() << " samples, "
                << group.evicted << " expired\n";
    if (capture->SkippedGroups())
      std::cout << "Skipped group packets: " << capture->SkippedGroups() << "\n";
    std::cout << "Packets:\n";

    const auto& counts = capture->GetPacketCounts();
    for (std::size_t type = 0; type < counts.size(); ++type)
    {
      if (counts[type] != 0)
        std::cout << "  " << pprf::ToString(static_cast<pprf::PacketType>(type)) << " (" << type << "): " << counts[type] << "\n";
    }

    return 0;
  }

  int Digest(const Args& args)
  {
    if (args.positional.size() != 1)
    {
      PrintUsage();
      return 2;
    }

    const std::optional<pprf::Capture> capture = LoadOrReport(args.positional[0]);
    if (!capture)
      return 1;

    pprf::DigestOptions options;
    options.topScopes = args.top;
    return WriteText(args.output, pprf::WriteDigest(*capture, options)) ? 0 : 1;
  }

  int Diff(const Args& args)
  {
    if (args.positional.size() != 2)
    {
      PrintUsage();
      return 2;
    }

    const std::optional<pprf::Capture> base = LoadOrReport(args.positional[0]);
    const std::optional<pprf::Capture> test = LoadOrReport(args.positional[1]);
    if (!base || !test)
      return 1;

    pprf::DiffOptions options;
    options.topScopes = args.top;
    options.failPct = args.failPct;
    options.minDeltaMs = args.minDeltaMs;

    const pprf::DiffReport report = pprf::WriteDiff(*base, *test, options);
    if (!WriteText(args.output, report.markdown))
      return 1;

    return report.failed ? 1 : 0;
  }

  int Export(const Args& args, bool chrome)
  {
    if (args.positional.size() != 2)
    {
      PrintUsage();
      return 2;
    }

    const std::optional<pprf::Capture> capture = LoadOrReport(args.positional[0]);
    if (!capture)
      return 1;

    std::string error;
    const bool ok = chrome ? pprf::ExportChromeTrace(*capture, args.positional[1], &error) : pprf::ExportCsv(*capture, args.positional[1], &error);
    if (!ok)
    {
      std::cerr << "error: " << error << "\n";
      return 1;
    }

    std::cout << "Wrote " << args.positional[1] << "\n";
    return 0;
  }
} // namespace

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    PrintUsage();
    return 2;
  }

  const std::string command = argv[1];
  if (command == "repack")
  {
    const std::string format = argc == 5 ? argv[4] : "";
    if (format != "v2" && format != "v3" && format != "zstd")
    {
      PrintUsage();
      return 2;
    }
    std::string error;
    const auto target = format == "v2" ? pprf::FileFormat::V2 :
      format == "v3" ? pprf::FileFormat::V3 : pprf::FileFormat::V3Zstd;
    if (!pprf::Capture::Repack(argv[2], argv[3], target, &error))
    {
      std::cerr << "error: " << error << "\n";
      return 1;
    }
    return 0;
  }
  const Args args = ParseArgs(argc, argv, 2);
  if (!args.ok)
    return 2;

  if (command == "info")
    return Info(args);
  if (command == "digest")
    return Digest(args);
  if (command == "diff")
    return Diff(args);
  if (command == "export-chrome")
    return Export(args, true);
  if (command == "export-csv")
    return Export(args, false);

  if (command != "help" && command != "--help" && command != "-h")
    std::cerr << "error: unknown command '" << command << "'\n\n";

  PrintUsage();
  return command == "help" || command == "--help" || command == "-h" ? 0 : 2;
}
