#pragma once

// Statistics, comparisons and exports computed from a Capture.

#include <pprf/Capture.h>

#include <filesystem>
#include <string>

namespace pprf
{
  struct FrameTimeStats
  {
    std::size_t frames = 0;  ///< frames with a Frame packet
    double budgetMs = 0;     ///< Hello.frameBudgetMs
    double avgMs = 0;
    double minMs = 0;
    double maxMs = 0;
    double p50Ms = 0;
    double p95Ms = 0;
    double p99Ms = 0;
    std::size_t overBudget = 0; ///< frames longer than budgetMs
  };

  /// CPU frame times (Frame.cpuUs) of every frame with a Frame packet. 'gpu' uses Frame.gpuUs and skips frames without GPU time.
  FrameTimeStats ComputeFrameStats(const Capture& capture, bool gpu = false);

  struct ScopeStats
  {
    std::string name;
    std::uint64_t calls = 0;
    double totalMs = 0;     ///< inclusive time summed over all frames and threads
    double selfMs = 0;      ///< totalMs minus the time of direct children
    double maxMs = 0;       ///< longest single call
    std::uint32_t frames = 0; ///< frames in which the scope appears
    double perFrameMs = 0;  ///< totalMs divided by the number of frames in the capture
  };

  /// CPU scopes aggregated by name over all frames, sorted by totalMs (largest first).
  /// 'threadId' restricts the aggregate to one thread when it is not 0.
  std::vector<ScopeStats> AggregateScopes(const Capture& capture, std::uint64_t threadId = 0);

  /// GPU passes aggregated by name over all frames and queues (selfMs equals totalMs), sorted by totalMs.
  /// View scopes and passes without GPU timing are skipped.
  std::vector<ScopeStats> AggregateGpu(const Capture& capture);

  struct ScopeDelta
  {
    std::string name;
    double basePerFrameMs = 0;
    double testPerFrameMs = 0;
    double deltaMs = 0;  ///< test - base
    double deltaPct = 0; ///< relative to base; 100 when the scope is new in test
  };

  /// Per-frame time of every scope name in either capture, sorted by deltaMs (largest regression first).
  std::vector<ScopeDelta> DiffScopes(const Capture& base, const Capture& test);

  struct DigestOptions
  {
    std::size_t topScopes = 15;
    std::size_t topGpuPasses = 10;
    std::size_t maxHitches = 10;
    std::size_t maxMarkers = 20;
  };

  /// Markdown summary of the capture: frame times, hottest scopes and GPU passes, hitches, markers, counters, memory and leaks.
  std::string WriteDigest(const Capture& capture, const DigestOptions& options = {});

  struct DiffOptions
  {
    std::size_t topScopes = 15;
    double failPct = 0;   ///< when > 0, a p95 frame time or scope regression above this many percent fails
    double minDeltaMs = 0.05; ///< scope changes smaller than this are ignored for failing
  };

  struct DiffReport
  {
    std::string markdown;
    bool failed = false; ///< a regression exceeded DiffOptions::failPct
  };

  DiffReport WriteDiff(const Capture& base, const Capture& test, const DiffOptions& options = {});

  /// Chrome trace JSON (chrome://tracing, Perfetto): one lane per thread, a Frames lane and one lane per GPU queue.
  bool ExportChromeTrace(const Capture& capture, const std::filesystem::path& path, std::string* out_error = nullptr);

  /// One CSV row per CPU scope and GPU pass: frame, thread id, thread name, depth, name, begin us (absolute), duration us.
  /// GPU passes use thread id 0 and the thread name "GPU <index> <queue>".
  bool ExportCsv(const Capture& capture, const std::filesystem::path& path, std::string* out_error = nullptr);
} // namespace pprf
