#include <pprf/Analysis.h>
#include <pprf/ScopeCalls.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace pprf
{
  namespace
  {
    std::string Format(const char* format, double value)
    {
      char buffer[64];
      std::snprintf(buffer, sizeof(buffer), format, value);
      return buffer;
    }

    std::string Ms(double ms)
    {
      return Format("%.3f", ms);
    }

    /// Percentile (0..1) of sorted values, linearly interpolated between neighbours.
    double Percentile(const std::vector<double>& sorted, double p)
    {
      if (sorted.empty())
        return 0;

      const double pos = p * static_cast<double>(sorted.size() - 1);
      const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
      const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
      const double t = pos - static_cast<double>(lo);
      return sorted[lo] + (sorted[hi] - sorted[lo]) * t;
    }

    std::size_t CountFramePackets(const Capture& capture)
    {
      std::size_t count = 0;
      for (const FrameRecord& f : capture.GetFrames())
        count += f.hasFramePacket ? 1 : 0;
      return count;
    }

    struct Accumulator
    {
      std::uint64_t calls = 0;
      double totalMs = 0;
      double selfMs = 0;
      double maxMs = 0;
      std::uint32_t frames = 0;
      std::uint64_t lastFrame = ~0ull;
    };

    std::vector<ScopeStats> ToSortedStats(const Capture& capture, const std::unordered_map<std::uint32_t, Accumulator>& byName)
    {
      const double frameCount = static_cast<double>(std::max<std::size_t>(1, CountFramePackets(capture)));

      std::vector<ScopeStats> result;
      result.reserve(byName.size());
      for (const auto& [nameId, acc] : byName)
      {
        ScopeStats s;
        s.name = std::string(capture.GetString(nameId));
        if (s.name.empty())
          s.name = "<unnamed " + std::to_string(nameId) + ">";
        s.calls = acc.calls;
        s.totalMs = acc.totalMs;
        s.selfMs = acc.selfMs;
        s.maxMs = acc.maxMs;
        s.frames = acc.frames;
        s.perFrameMs = acc.totalMs / frameCount;
        result.push_back(std::move(s));
      }

      std::sort(result.begin(), result.end(), [](const ScopeStats& a, const ScopeStats& b) { return a.totalMs != b.totalMs ? a.totalMs > b.totalMs : a.name < b.name; });
      return result;
    }

    void AddCall(Accumulator& acc, std::uint64_t frameIndex, double ms, double selfMs, std::uint64_t previousUs = 0)
    {
      if (previousUs == 0)
        ++acc.calls;
      acc.totalMs += ms;
      acc.selfMs += selfMs;
      acc.maxMs = std::max(acc.maxMs, previousUs / 1000.0 + ms);

      if (acc.lastFrame != frameIndex)
      {
        acc.lastFrame = frameIndex;
        ++acc.frames;
      }
    }

    std::string JsonEscape(std::string_view text)
    {
      std::string out;
      out.reserve(text.size());
      for (char c : text)
      {
        switch (c)
        {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
              char buffer[8];
              std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
              out += buffer;
            }
            else
            {
              out += c;
            }
        }
      }
      return out;
    }

    std::string CsvEscape(std::string_view text)
    {
      if (text.find_first_of(",\"\n\r") == std::string_view::npos)
        return std::string(text);

      std::string out = "\"";
      for (char c : text)
      {
        if (c == '"')
          out += '"';
        out += c;
      }
      out += '"';
      return out;
    }

    std::string MarkdownEscape(std::string_view text)
    {
      std::string out;
      out.reserve(text.size());
      for (char c : text)
      {
        if (c == '|')
          out += "\\|";
        else if (c == '\n' || c == '\r')
          out += ' ';
        else
          out += c;
      }
      return out;
    }

    std::string Bytes(std::uint64_t bytes)
    {
      if (bytes >= 1024ull * 1024 * 1024)
        return Format("%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
      if (bytes >= 1024ull * 1024)
        return Format("%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
      if (bytes >= 1024ull)
        return Format("%.1f KB", static_cast<double>(bytes) / 1024.0);
      return std::to_string(bytes) + " B";
    }

    void AppendFrameTable(std::string& md, const FrameTimeStats& cpu, const FrameTimeStats& gpu)
    {
      md += "| | avg | p50 | p95 | p99 | min | max | over budget |\n";
      md += "|---|---|---|---|---|---|---|---|\n";

      auto row = [&](const char* label, const FrameTimeStats& s) {
        md += std::string("| ") + label + " | " + Ms(s.avgMs) + " | " + Ms(s.p50Ms) + " | " + Ms(s.p95Ms) + " | " + Ms(s.p99Ms) + " | " + Ms(s.minMs) + " | " + Ms(s.maxMs) + " | " + std::to_string(s.overBudget) + " |\n";
      };

      row("CPU ms", cpu);
      if (gpu.frames > 0)
        row("GPU ms", gpu);
    }
  } // namespace

  FrameTimeStats ComputeFrameStats(const Capture& capture, bool gpu)
  {
    FrameTimeStats stats;
    stats.budgetMs = capture.GetHello().frameBudgetMs;

    std::vector<double> times;
    for (const FrameRecord& f : capture.GetFrames())
    {
      if (!f.hasFramePacket)
        continue;

      const std::uint32_t us = gpu ? f.frame.gpuUs : f.frame.cpuUs;
      if (gpu && us == 0)
        continue;

      times.push_back(us / 1000.0);
    }

    if (times.empty())
      return stats;

    std::sort(times.begin(), times.end());

    double sum = 0;
    for (double t : times)
    {
      sum += t;
      stats.overBudget += (stats.budgetMs > 0 && t > stats.budgetMs) ? 1 : 0;
    }

    stats.frames = times.size();
    stats.avgMs = sum / static_cast<double>(times.size());
    stats.minMs = times.front();
    stats.maxMs = times.back();
    stats.p50Ms = Percentile(times, 0.50);
    stats.p95Ms = Percentile(times, 0.95);
    stats.p99Ms = Percentile(times, 0.99);
    return stats;
  }

  std::vector<ScopeStats> AggregateScopes(const Capture& capture, std::uint64_t threadId)
  {
    std::unordered_map<std::uint32_t, Accumulator> byName;
    std::vector<double> selfUs;
    std::vector<std::size_t> stack;
    ScopeCalls calls;

    for (const FrameRecord& f : capture.GetFrames())
    {
      for (const ScopesPacket& p : f.threadScopes)
      {
        if (threadId != 0 && p.threadId != threadId)
          continue;

        // scopes of one thread are sorted by begin time; a scope's parent is the closest earlier scope one level up
        selfUs.assign(p.scopes.size(), 0.0);
        stack.clear();

        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          const Scope& s = p.scopes[i];
          selfUs[i] = s.durationUs;

          while (!stack.empty() && p.scopes[stack.back()].depth >= s.depth)
            stack.pop_back();

          if (!stack.empty() && p.scopes[stack.back()].depth + 1 == s.depth)
            selfUs[stack.back()] -= s.durationUs;

          stack.push_back(i);
        }

        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          const Scope& s = p.scopes[i];
          AddCall(byName[s.nameId], f.frame.frameIndex, s.durationUs / 1000.0, std::max(0.0, selfUs[i]) / 1000.0,
                  calls.PreviousUs(f.frame, p.threadId, s));
        }
      }
    }

    return ToSortedStats(capture, byName);
  }

  std::vector<ScopeStats> AggregateGpu(const Capture& capture)
  {
    std::unordered_map<std::uint32_t, Accumulator> byName;

    for (const FrameRecord& f : capture.GetFrames())
    {
      for (const GpuPacket& p : f.gpu)
      {
        for (const GpuPass& pass : p.passes)
        {
          if (pass.flags & (GpuPassFlags::ViewScope | GpuPassFlags::NoGpuTiming))
            continue;

          const double ms = pass.durationUs / 1000.0;
          AddCall(byName[pass.nameId], f.frame.frameIndex, ms, ms);
        }
      }
    }

    return ToSortedStats(capture, byName);
  }

  std::vector<ScopeDelta> DiffScopes(const Capture& base, const Capture& test)
  {
    std::map<std::string, ScopeDelta> byName;

    for (const ScopeStats& s : AggregateScopes(base))
    {
      ScopeDelta& d = byName[s.name];
      d.name = s.name;
      d.basePerFrameMs = s.perFrameMs;
    }

    for (const ScopeStats& s : AggregateScopes(test))
    {
      ScopeDelta& d = byName[s.name];
      d.name = s.name;
      d.testPerFrameMs = s.perFrameMs;
    }

    std::vector<ScopeDelta> result;
    result.reserve(byName.size());
    for (auto& [name, d] : byName)
    {
      d.deltaMs = d.testPerFrameMs - d.basePerFrameMs;
      d.deltaPct = d.basePerFrameMs > 0 ? 100.0 * d.deltaMs / d.basePerFrameMs : (d.testPerFrameMs > 0 ? 100.0 : 0.0);
      result.push_back(d);
    }

    std::sort(result.begin(), result.end(), [](const ScopeDelta& a, const ScopeDelta& b) { return a.deltaMs != b.deltaMs ? a.deltaMs > b.deltaMs : a.name < b.name; });
    return result;
  }

  std::string WriteDigest(const Capture& capture, const DigestOptions& options)
  {
    const Hello& hello = capture.GetHello();
    const std::vector<FrameRecord>& frames = capture.GetFrames();

    std::string md;
    md += "# Profile digest: " + MarkdownEscape(hello.appName) + "\n\n";
    md += "- Platform: " + MarkdownEscape(hello.platform) + "\n";
    md += "- Frames: " + std::to_string(CountFramePackets(capture));
    if (!frames.empty())
      md += " (" + std::to_string(frames.front().frame.frameIndex) + " to " + std::to_string(frames.back().frame.frameIndex) + ")";
    md += "\n";

    if (frames.size() >= 2)
    {
      const double spanSec = static_cast<double>(frames.back().frame.beginUs - frames.front().frame.beginUs) / 1e6;
      md += "- Duration: " + Format("%.2f", spanSec) + " s\n";
    }

    md += "- Frame budget: " + Ms(hello.frameBudgetMs) + " ms\n";
    md += "- Threads: " + std::to_string(capture.GetThreads().size()) + "\n\n";

    const FrameTimeStats cpu = ComputeFrameStats(capture, false);
    const FrameTimeStats gpu = ComputeFrameStats(capture, true);

    md += "## Frame times\n\n";
    if (cpu.frames == 0)
    {
      md += "No frames.\n\n";
    }
    else
    {
      AppendFrameTable(md, cpu, gpu);
      md += "\n";
    }

    const std::vector<ScopeStats> scopes = AggregateScopes(capture);
    if (!scopes.empty())
    {
      md += "## Hottest CPU scopes\n\n";
      md += "| scope | ms / frame | self ms total | total ms | calls | max ms |\n";
      md += "|---|---|---|---|---|---|\n";
      for (std::size_t i = 0; i < std::min(options.topScopes, scopes.size()); ++i)
      {
        const ScopeStats& s = scopes[i];
        md += "| " + MarkdownEscape(s.name) + " | " + Ms(s.perFrameMs) + " | " + Ms(s.selfMs) + " | " + Ms(s.totalMs) + " | " + std::to_string(s.calls) + " | " + Ms(s.maxMs) + " |\n";
      }
      md += "\n";
    }

    const std::vector<ScopeStats> gpuPasses = AggregateGpu(capture);
    if (!gpuPasses.empty())
    {
      md += "## Hottest GPU passes\n\n";
      md += "| pass | ms / frame | total ms | count | max ms |\n";
      md += "|---|---|---|---|---|\n";
      for (std::size_t i = 0; i < std::min(options.topGpuPasses, gpuPasses.size()); ++i)
      {
        const ScopeStats& s = gpuPasses[i];
        md += "| " + MarkdownEscape(s.name) + " | " + Ms(s.perFrameMs) + " | " + Ms(s.totalMs) + " | " + std::to_string(s.calls) + " | " + Ms(s.maxMs) + " |\n";
      }
      md += "\n";
    }

    const std::vector<Hitch>& hitches = capture.GetHitches();
    if (!hitches.empty())
    {
      std::vector<const Hitch*> worst;
      for (const Hitch& h : hitches)
        worst.push_back(&h);
      std::sort(worst.begin(), worst.end(), [](const Hitch* a, const Hitch* b) { return a->frameMs > b->frameMs; });

      md += "## Hitches (" + std::to_string(hitches.size()) + ")\n\n";
      md += "| frame | ms | culprits |\n";
      md += "|---|---|---|\n";
      for (std::size_t i = 0; i < std::min(options.maxHitches, worst.size()); ++i)
      {
        const Hitch& h = *worst[i];

        std::string culprits;
        for (const HitchCulprit& c : h.culprits)
        {
          if (c.nameId == 0)
            continue;
          if (!culprits.empty())
            culprits += ", ";
          culprits += MarkdownEscape(capture.GetString(c.nameId)) + " " + Ms(c.ms) + " ms (median " + Ms(c.medianMs) + ")";
        }

        md += "| " + std::to_string(h.frameIndex) + " | " + Ms(h.frameMs) + " | " + culprits + " |\n";
      }
      md += "\n";
    }

    const std::vector<Marker>& markers = capture.GetMarkers();
    if (!markers.empty())
    {
      md += "## Markers (" + std::to_string(markers.size()) + ")\n\n";
      for (std::size_t i = 0; i < std::min(options.maxMarkers, markers.size()); ++i)
      {
        const Marker& m = markers[i];
        md += "- frame " + std::to_string(m.frameIndex) + " [" + ToString(m.category) + "] " + MarkdownEscape(capture.GetString(m.textId)) + "\n";
      }
      md += "\n";
    }

    // counters: average, min and max of every counter over the frames it appears in
    struct CounterAcc
    {
      double sum = 0, min = 0, max = 0;
      std::size_t count = 0;
    };
    std::map<std::string, CounterAcc> counters;
    for (const FrameRecord& f : frames)
    {
      for (const CounterValue& v : f.counters)
      {
        CounterAcc& acc = counters[std::string(capture.GetString(v.counterId))];
        acc.min = acc.count == 0 ? v.value : std::min(acc.min, v.value);
        acc.max = acc.count == 0 ? v.value : std::max(acc.max, v.value);
        acc.sum += v.value;
        ++acc.count;
      }
    }

    if (!counters.empty())
    {
      md += "## Counters\n\n";
      md += "| counter | avg | min | max |\n";
      md += "|---|---|---|---|\n";
      for (const auto& [name, acc] : counters)
        md += "| " + MarkdownEscape(name) + " | " + Format("%.3f", acc.sum / static_cast<double>(acc.count)) + " | " + Format("%.3f", acc.min) + " | " + Format("%.3f", acc.max) + " |\n";
      md += "\n";
    }

    const std::vector<MemoryPacket>& memory = capture.GetMemory();
    if (!memory.empty())
    {
      const MemoryPacket& last = memory.back();

      std::vector<const AllocatorSample*> roots;
      for (const AllocatorSample& a : last.allocators)
      {
        if (a.parentAllocatorId == 0)
          roots.push_back(&a);
      }
      std::sort(roots.begin(), roots.end(), [](const AllocatorSample* a, const AllocatorSample* b) { return a->liveBytes > b->liveBytes; });

      md += "## Memory (last sample, frame " + std::to_string(last.frameIndex) + ")\n\n";
      md += "| allocator | live | peak | live allocations |\n";
      md += "|---|---|---|---|\n";
      for (std::size_t i = 0; i < std::min<std::size_t>(10, roots.size()); ++i)
      {
        const AllocatorSample& a = *roots[i];
        md += "| " + MarkdownEscape(capture.GetString(a.nameId)) + " | " + Bytes(a.liveBytes) + " | " + Bytes(a.peakBytes) + " | " + std::to_string(a.liveAllocations) + " |\n";
      }
      for (const GpuMemorySample& g : last.gpu)
        md += "| GPU: " + MarkdownEscape(capture.GetString(g.categoryId)) + " | " + Bytes(g.bytes) + " | | |\n";
      md += "\n";
    }

    const std::vector<LeakReport>& leaks = capture.GetLeakReports();
    if (!leaks.empty())
    {
      const LeakReport& report = leaks.back();

      std::size_t verdicts[5] = {};
      for (const LeakRow& row : report.rows)
      {
        if (static_cast<std::size_t>(row.verdict) < 5)
          ++verdicts[static_cast<std::size_t>(row.verdict)];
      }

      md += "## Leak check (" + std::to_string(report.cycles) + " cycles)\n\n";
      for (std::size_t v = 0; v < 5; ++v)
        md += std::string("- ") + ToString(static_cast<LeakVerdict>(v)) + ": " + std::to_string(verdicts[v]) + "\n";

      for (const LeakRow& row : report.rows)
      {
        if (row.verdict != LeakVerdict::Leak)
          continue;

        const std::uint64_t lastBytes = row.bytes.empty() ? 0 : row.bytes.back();
        md += "  - " + MarkdownEscape(capture.GetString(row.nameId)) + " (" + Bytes(lastBytes) + ")\n";
      }
      md += "\n";
    }

    return md;
  }

  DiffReport WriteDiff(const Capture& base, const Capture& test, const DiffOptions& options)
  {
    DiffReport report;
    std::string& md = report.markdown;

    md += "# Profile comparison\n\n";
    md += "- Base: " + MarkdownEscape(base.GetHello().appName) + ", " + std::to_string(CountFramePackets(base)) + " frames\n";
    md += "- Test: " + MarkdownEscape(test.GetHello().appName) + ", " + std::to_string(CountFramePackets(test)) + " frames\n\n";

    const FrameTimeStats baseCpu = ComputeFrameStats(base);
    const FrameTimeStats testCpu = ComputeFrameStats(test);

    md += "## Frame times (CPU ms)\n\n";
    md += "| | base | test | delta |\n";
    md += "|---|---|---|---|\n";

    auto row = [&](const char* label, double b, double t) {
      const double pct = b > 0 ? 100.0 * (t - b) / b : 0.0;
      md += std::string("| ") + label + " | " + Ms(b) + " | " + Ms(t) + " | " + Format("%+.3f", t - b) + " (" + Format("%+.1f", pct) + "%) |\n";
    };

    row("avg", baseCpu.avgMs, testCpu.avgMs);
    row("p50", baseCpu.p50Ms, testCpu.p50Ms);
    row("p95", baseCpu.p95Ms, testCpu.p95Ms);
    row("p99", baseCpu.p99Ms, testCpu.p99Ms);
    row("max", baseCpu.maxMs, testCpu.maxMs);
    md += "\n";

    std::vector<std::string> failures;

    if (options.failPct > 0 && baseCpu.p95Ms > 0)
    {
      const double pct = 100.0 * (testCpu.p95Ms - baseCpu.p95Ms) / baseCpu.p95Ms;
      if (pct > options.failPct)
        failures.push_back("p95 frame time +" + Format("%.1f", pct) + "%");
    }

    const std::vector<ScopeDelta> deltas = DiffScopes(base, test);

    // 'deltas' is sorted by deltaMs, largest regression first, so improvements are read from the back
    std::vector<const ScopeDelta*> regressions;
    std::vector<const ScopeDelta*> improvements;
    for (const ScopeDelta& d : deltas)
    {
      if (d.deltaMs > 0)
        regressions.push_back(&d);
    }
    for (auto it = deltas.rbegin(); it != deltas.rend() && it->deltaMs < 0; ++it)
      improvements.push_back(&*it);

    auto table = [&](const char* title, const std::vector<const ScopeDelta*>& rows) {
      md += std::string("## ") + title + "\n\n";
      if (rows.empty())
      {
        md += "None.\n\n";
        return;
      }

      md += "| scope | base ms / frame | test ms / frame | delta ms | delta % |\n";
      md += "|---|---|---|---|---|\n";
      for (std::size_t i = 0; i < std::min(options.topScopes, rows.size()); ++i)
      {
        const ScopeDelta& d = *rows[i];
        md += "| " + MarkdownEscape(d.name) + " | " + Ms(d.basePerFrameMs) + " | " + Ms(d.testPerFrameMs) + " | " + Format("%+.3f", d.deltaMs) + " | " + Format("%+.1f", d.deltaPct) + " |\n";
      }
      md += "\n";
    };

    table("Regressions", regressions);
    table("Improvements", improvements);

    if (options.failPct > 0)
    {
      for (const ScopeDelta& d : deltas)
      {
        if (d.deltaMs >= options.minDeltaMs && d.basePerFrameMs > 0 && d.deltaPct > options.failPct)
          failures.push_back(d.name + " +" + Format("%.1f", d.deltaPct) + "% (" + Format("%+.3f", d.deltaMs) + " ms / frame)");
      }

      md += "## Verdict\n\n";
      if (failures.empty())
      {
        md += "PASS: nothing regressed by more than " + Format("%.1f", options.failPct) + "%.\n";
      }
      else
      {
        report.failed = true;
        md += "FAIL:\n\n";
        for (const std::string& f : failures)
          md += "- " + MarkdownEscape(f) + "\n";
      }
    }

    return report;
  }

  bool ExportChromeTrace(const Capture& capture, const std::filesystem::path& path, std::string* out_error)
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
    {
      if (out_error)
        *out_error = "cannot open '" + path.string() + "' for writing";
      return false;
    }

    const std::uint32_t pid = capture.GetHello().processId;
    const std::uint64_t framesLane = 0;
    const std::uint64_t gpuLaneBase = 0xFFFF0000ull;

    bool first = true;
    auto event = [&](const std::string& json) {
      out << (first ? "\n" : ",\n") << json;
      first = false;
    };

    out << "{\"traceEvents\":[";

    event("{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":" + std::to_string(pid) + ",\"args\":{\"name\":\"" + JsonEscape(capture.GetHello().appName) + "\"}}");
    event("{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":" + std::to_string(pid) + ",\"tid\":0,\"args\":{\"name\":\"Frames\"}}");

    std::unordered_set<std::uint64_t> namedThreads;
    std::unordered_set<std::uint64_t> namedGpuLanes;

    for (const FrameRecord& f : capture.GetFrames())
    {
      const std::uint64_t frameBegin = f.frame.beginUs;

      if (f.hasFramePacket)
        event("{\"name\":\"Frame " + std::to_string(f.frame.frameIndex) + "\",\"ph\":\"X\",\"pid\":" + std::to_string(pid) + ",\"tid\":" + std::to_string(framesLane) + ",\"ts\":" + std::to_string(frameBegin) + ",\"dur\":" + std::to_string(f.frame.cpuUs) + "}");

      for (const ScopesPacket& p : f.threadScopes)
      {
        if (namedThreads.insert(p.threadId).second)
          event("{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":" + std::to_string(pid) + ",\"tid\":" + std::to_string(p.threadId) + ",\"args\":{\"name\":\"" + JsonEscape(capture.GetThreadName(p.threadId)) + "\"}}");

        for (const Scope& s : p.scopes)
          event("{\"name\":\"" + JsonEscape(capture.GetString(s.nameId)) + "\",\"ph\":\"X\",\"pid\":" + std::to_string(pid) + ",\"tid\":" + std::to_string(p.threadId) + ",\"ts\":" + std::to_string(frameBegin + s.beginDeltaUs) + ",\"dur\":" + std::to_string(s.durationUs) + "}");
      }

      for (const GpuPacket& p : f.gpu)
      {
        for (const GpuPass& pass : p.passes)
        {
          if (pass.flags & GpuPassFlags::NoGpuTiming)
            continue;

          const std::uint64_t lane = gpuLaneBase + p.gpuIndex * 256u + static_cast<std::uint64_t>(pass.queue);
          if (namedGpuLanes.insert(lane).second)
            event("{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":" + std::to_string(pid) + ",\"tid\":" + std::to_string(lane) + ",\"args\":{\"name\":\"GPU " + std::to_string(p.gpuIndex) + " " + ToString(pass.queue) + "\"}}");

          event("{\"name\":\"" + JsonEscape(capture.GetString(pass.nameId)) + "\",\"ph\":\"X\",\"pid\":" + std::to_string(pid) + ",\"tid\":" + std::to_string(lane) + ",\"ts\":" + std::to_string(frameBegin + pass.beginDeltaUs) + ",\"dur\":" + std::to_string(pass.durationUs) + "}");
        }
      }
    }

    for (const Marker& m : capture.GetMarkers())
      event("{\"name\":\"" + JsonEscape(capture.GetString(m.textId)) + "\",\"cat\":\"" + ToString(m.category) + "\",\"ph\":\"i\",\"s\":\"g\",\"pid\":" + std::to_string(pid) + ",\"tid\":0,\"ts\":" + std::to_string(m.timeUs) + "}");

    out << "\n],\"displayTimeUnit\":\"ms\"}\n";

    if (!out)
    {
      if (out_error)
        *out_error = "cannot write '" + path.string() + "'";
      return false;
    }

    return true;
  }

  bool ExportCsv(const Capture& capture, const std::filesystem::path& path, std::string* out_error)
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
    {
      if (out_error)
        *out_error = "cannot open '" + path.string() + "' for writing";
      return false;
    }

    out << "frame,thread id,thread name,depth,name,begin us,duration us\n";

    for (const FrameRecord& f : capture.GetFrames())
    {
      for (const ScopesPacket& p : f.threadScopes)
      {
        const std::string threadName = CsvEscape(capture.GetThreadName(p.threadId));
        for (const Scope& s : p.scopes)
          out << f.frame.frameIndex << ',' << p.threadId << ',' << threadName << ',' << unsigned(s.depth) << ',' << CsvEscape(capture.GetString(s.nameId)) << ',' << (f.frame.beginUs + s.beginDeltaUs) << ',' << s.durationUs << '\n';
      }

      for (const GpuPacket& p : f.gpu)
      {
        for (const GpuPass& pass : p.passes)
          out << f.frame.frameIndex << ",0,GPU " << unsigned(p.gpuIndex) << ' ' << ToString(pass.queue) << ",0," << CsvEscape(capture.GetString(pass.nameId)) << ',' << (f.frame.beginUs + pass.beginDeltaUs) << ',' << pass.durationUs << '\n';
      }
    }

    if (!out)
    {
      if (out_error)
        *out_error = "cannot write '" + path.string() + "'";
      return false;
    }

    return true;
  }
} // namespace pprf
