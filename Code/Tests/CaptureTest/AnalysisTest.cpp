#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#  define _CRT_SECURE_NO_WARNINGS // getenv
#endif

#include "TestMain.h"

#include <pprf/Analysis.h>
#include <pprf/ScopeCalls.h>

#include <cstdlib>
#include <filesystem>

using namespace pprf;

namespace
{
  /// Builds a capture of 'frames' frames on one thread: Frame (outer, 10 ms) > Update (6 ms) > Physics (4 ms), and
  /// Render (3 ms) next to Update. 'physicsUs' overrides the Physics duration.
  Capture MakeCapture(std::uint32_t frames, std::uint32_t physicsUs = 4000)
  {
    std::vector<std::uint8_t> bytes;
    Writer w(bytes);

    Hello hello;
    hello.appName = "Test";
    hello.frameBudgetMs = 10.0;
    w.Write(hello);

    const StringEntry strings[] = {{1, "Frame"}, {2, "Update"}, {3, "Physics"}, {4, "Render"}, {5, "Main"}, {6, "Draw Calls"}};
    w.Write(std::span<const StringEntry>(strings));

    const ThreadEntry threads[] = {{1, 5, ThreadKind::Main, true}};
    w.Write(std::span<const ThreadEntry>(threads));

    for (std::uint32_t i = 0; i < frames; ++i)
    {
      // frame i takes 10 ms + i us, so frame times are distinct and sorted
      w.Write(Frame{i + 1, 1000000ull + i * 20000ull, 10000 + i, 0, 0, 0});

      ScopesPacket scopes;
      scopes.frameIndex = i + 1;
      scopes.threadId = 1;
      scopes.scopes.push_back({1, 0, 10000, 0, 0, 0});
      scopes.scopes.push_back({2, 100, 6000, 1, 0, 0});
      scopes.scopes.push_back({3, 200, physicsUs, 2, 0, 0});
      scopes.scopes.push_back({4, 6200, 3000, 1, 0, 0});
      w.Write(scopes);

      CountersPacket counters;
      counters.frameIndex = i + 1;
      counters.values.push_back({6, 100.0 + i});
      w.Write(counters);
    }

    Capture capture;
    Decode(bytes, capture);
    return capture;
  }

  const ScopeStats* Find(const std::vector<ScopeStats>& stats, const char* name)
  {
    for (const ScopeStats& s : stats)
    {
      if (s.name == name)
        return &s;
    }
    return nullptr;
  }
} // namespace

TEST(FrameStatsPercentiles)
{
  const Capture capture = MakeCapture(101);
  const FrameTimeStats stats = ComputeFrameStats(capture);

  CHECK_EQ(stats.frames, 101u);
  CHECK_NEAR(stats.minMs, 10.0, 1e-9);
  CHECK_NEAR(stats.maxMs, 10.1, 1e-9);
  CHECK_NEAR(stats.p50Ms, 10.05, 1e-9);
  CHECK_NEAR(stats.p95Ms, 10.095, 1e-9);
  CHECK_NEAR(stats.avgMs, 10.05, 1e-9);
  CHECK_EQ(stats.overBudget, 100u); // every frame but the first is longer than 10 ms

  CHECK_EQ(ComputeFrameStats(capture, true).frames, 0u); // no GPU times
}

TEST(ScopeSelfTime)
{
  const Capture capture = MakeCapture(4);
  const std::vector<ScopeStats> stats = AggregateScopes(capture);

  CHECK_EQ(stats.size(), 4u);
  CHECK_EQ(stats[0].name, "Frame"); // sorted by total time

  const ScopeStats* frame = Find(stats, "Frame");
  const ScopeStats* update = Find(stats, "Update");
  const ScopeStats* physics = Find(stats, "Physics");
  const ScopeStats* render = Find(stats, "Render");
  CHECK(frame && update && physics && render);
  if (!frame || !update || !physics || !render)
    return;

  // Frame 10 ms - Update 6 ms - Render 3 ms = 1 ms self; Update 6 - Physics 4 = 2 ms self
  CHECK_NEAR(frame->selfMs, 4 * 1.0, 1e-9);
  CHECK_NEAR(update->selfMs, 4 * 2.0, 1e-9);
  CHECK_NEAR(physics->selfMs, 4 * 4.0, 1e-9);
  CHECK_NEAR(render->selfMs, 4 * 3.0, 1e-9);

  CHECK_EQ(update->calls, 4u);
  CHECK_EQ(update->frames, 4u);
  CHECK_NEAR(update->perFrameMs, 6.0, 1e-9);
  CHECK_NEAR(physics->maxMs, 4.0, 1e-9);

  CHECK(AggregateScopes(capture, 999).empty()); // unknown thread
}

TEST(ScopeContinuationsRequireAdjacentMatchingSegments)
{
  const Frame first{10, 1000, 500, 0, 0, 0};
  const Frame next{11, 1500, 400, 0, 0, 0};
  const Scope start{7, 100, 400, 1, 0, 5};
  const Scope tail{7, 0, 300, 1, ScopeFlags::Straddle, 5};
  auto previous = [&](Frame frame, Scope scope, std::uint64_t thread = 1) {
    ScopeCalls calls;
    CHECK_EQ(calls.PreviousUs(first, 1, start), 0u);
    return calls.PreviousUs(frame, thread, scope);
  };
  CHECK_EQ(previous(next, tail), 400u);
  CHECK_EQ(previous(next, tail, 2), 0u);
  auto changedFrame = next;
  ++changedFrame.frameIndex;
  CHECK_EQ(previous(changedFrame, tail), 0u);
  changedFrame = next;
  ++changedFrame.beginUs;
  CHECK_EQ(previous(changedFrame, tail), 0u);

  auto changed = tail;
  ++changed.objectId;
  CHECK_EQ(previous(next, changed), 0u);
  changed = tail;
  ++changed.nameId;
  CHECK_EQ(previous(next, changed), 0u);
  changed = tail;
  ++changed.depth;
  CHECK_EQ(previous(next, changed), 0u);
  changed = tail;
  changed.flags = 0;
  CHECK_EQ(previous(next, changed), 0u);

  ScopeCalls selected;
  CHECK_EQ(selected.PreviousUs(next, 1, tail), 0u); // the selection starts in the middle of a call
}

TEST(DiffFindsRegression)
{
  const Capture base = MakeCapture(10, 4000);
  const Capture test = MakeCapture(10, 5000);

  const std::vector<ScopeDelta> deltas = DiffScopes(base, test);
  CHECK(!deltas.empty());
  if (deltas.empty())
    return;

  CHECK_EQ(deltas[0].name, "Physics");
  CHECK_NEAR(deltas[0].deltaMs, 1.0, 1e-9);
  CHECK_NEAR(deltas[0].deltaPct, 25.0, 1e-9);

  DiffOptions options;
  options.failPct = 10;
  CHECK(WriteDiff(base, test, options).failed);

  options.failPct = 30;
  CHECK(!WriteDiff(base, test, options).failed);

  CHECK(!WriteDiff(base, base, DiffOptions{15, 1}).failed);
}

// Reads real captures written by another PPRF producer (for example PlasmaEngine2) listed in the environment variable
// PPRF_EXTERNAL_CAPTURES (separated by ';'), and checks that encoding and reading them again keeps their content.
// Such captures can hold private project data, so they are never part of the repository. Skipped when the variable is unset.
TEST(ExternalCapturesRoundTrip)
{
  const char* list = std::getenv("PPRF_EXTERNAL_CAPTURES");
  if (!list || !*list)
  {
    std::printf("  skipped: PPRF_EXTERNAL_CAPTURES is not set\n");
    return;
  }

  std::string paths = list;
  std::size_t start = 0;
  while (start <= paths.size())
  {
    const std::size_t end = std::min(paths.find(';', start), paths.size());
    const std::string path = paths.substr(start, end - start);
    start = end + 1;

    if (path.empty())
      continue;

    std::string error;
    const std::optional<Capture> original = Capture::Load(path, &error);
    CHECK(original.has_value());
    if (!original)
    {
      std::printf("  %s: %s\n", path.c_str(), error.c_str());
      continue;
    }

    std::vector<std::uint8_t> encoded;
    original->Encode(encoded);

    Capture reread;
    CHECK(Decode(encoded, reread).Ok());

    CHECK_EQ(reread.GetFrames().size(), original->GetFrames().size());
    CHECK_EQ(reread.GetThreads().size(), original->GetThreads().size());
    CHECK_EQ(reread.GetMarkers().size(), original->GetMarkers().size());
    CHECK_EQ(reread.GetStackCount(), original->GetStackCount());
    CHECK_EQ(WriteDigest(reread), WriteDigest(*original));

    std::printf("  %s: %zu frames, %zu threads, re-encoded to %zu bytes\n", std::filesystem::path(path).filename().string().c_str(), original->GetFrames().size(), original->GetThreads().size(), encoded.size());
  }
}

TEST(DigestMentionsEverything)
{
  const Capture capture = MakeCapture(10);
  const std::string digest = WriteDigest(capture);

  CHECK(digest.find("# Profile digest: Test") != std::string::npos);
  CHECK(digest.find("| Physics |") != std::string::npos);
  CHECK(digest.find("Draw Calls") != std::string::npos);
  CHECK(digest.find("Frames: 10") != std::string::npos);
}
