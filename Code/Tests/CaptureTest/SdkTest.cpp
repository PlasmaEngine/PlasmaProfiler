#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#  define _CRT_SECURE_NO_WARNINGS // getenv
#endif
#include "TestMain.h"

#include <plasma_profiler.h>
#include <pprf/Analysis.h>
#include <pprf/MemoryAnalysis.h>
#include <pprf/Capture.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <thread>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

using namespace pprf;

namespace
{
  void Spin(std::chrono::microseconds duration)
  {
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end)
    {
    }
  }

  /// One frame: Frame > (Update > Physics), Render, plus a worker scope and a counter.
  void ProfileFrame(int frame)
  {
    PLP_FRAME();
    PLP_SCOPE("Frame");

    {
      PLP_SCOPE("Update");
      PLP_SCOPE_BEGIN("Physics");
      Spin(std::chrono::microseconds(300));
      PLP_SCOPE_END();
    }

    {
      PLP_SCOPE("Render");
      Spin(std::chrono::microseconds(200));
    }

    PLP_COUNTER("Frame Number", frame);
  }

  std::filesystem::path TempCapture(const char* name)
  {
    return std::filesystem::temp_directory_path() / name;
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

TEST(SdkCheckedShutdown)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;

#if defined(__linux__)
  // The kernel accepts the open and rejects writes. Test both buffered shutdown and an earlier failed write.
  if (std::filesystem::exists("/dev/full"))
  {
    config.capture_path = "/dev/full";
    for (int count : {0, 128})
    {
      CHECK_EQ(plp_init(&config), 0);
      for (int frame = 0; frame < count; ++frame)
        PLP_FRAME();
      CHECK_EQ(plp_shutdown_checked(), -1);
    }
  }
#endif

  // A failed file must not poison another session.
  config.capture_path = nullptr;
  CHECK_EQ(plp_init(&config), 0);
  CHECK_EQ(plp_shutdown_checked(), 0);
  CHECK_EQ(plp_shutdown_checked(), -1);
}

TEST(SdkWritesCaptureFile)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_sdk_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.app_name = "SdkTest";
  config.listen_port = 0;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  std::thread worker([] {
    PLP_THREAD_NAME("Worker 0", PLP_THREAD_WORKER);
    for (int i = 0; i < 20; ++i)
    {
      PLP_SCOPE("Job");
      Spin(std::chrono::microseconds(100));
    }
  });

  const int frames = 30;
  for (int i = 0; i < frames; ++i)
  {
    ProfileFrame(i);

    if (i == 10)
      PLP_MARKER(PLP_MARKER_SCENE, "Level loaded");
  }

  worker.join();

  plp_stats stats;
  plp_get_stats(&stats);
  CHECK_EQ(plp_shutdown_checked(), 0);

  CHECK(stats.scopes_sent > 0);
  CHECK_EQ(stats.scopes_overflow, 0u);

  std::string error;
  const std::optional<Capture> capture = Capture::Load(path, &error);
  CHECK(capture.has_value());
  if (!capture)
  {
    std::printf("  %s\n", error.c_str());
    return;
  }

  CHECK_EQ(capture->GetHello().appName, "SdkTest");
  CHECK(capture->GetHello().capabilities == 0x1700080ffeull);
  CHECK(capture->HasGoodbye());

  // frame 1 starts at plp_init, then one frame per PLP_FRAME; shutdown sends the pending and the current frame
  CHECK_EQ(capture->GetFrames().size(), static_cast<std::size_t>(frames + 1));

  CHECK_EQ(capture->GetThreads().size(), 2u);
  bool namedWorker = false;
  for (const ThreadEntry& t : capture->GetThreads())
    namedWorker |= capture->GetString(t.nameId) == "Worker 0" && t.kind == ThreadKind::Worker;
  CHECK(namedWorker);

  const std::vector<ScopeStats> scopes = AggregateScopes(*capture);
  const ScopeStats* frame = Find(scopes, "Frame");
  const ScopeStats* update = Find(scopes, "Update");
  const ScopeStats* physics = Find(scopes, "Physics");
  const ScopeStats* job = Find(scopes, "Job");
  CHECK(frame && update && physics && job);
  if (!frame || !update || !physics || !job)
    return;

  CHECK_EQ(frame->calls, static_cast<std::uint64_t>(frames));
  CHECK_EQ(physics->calls, static_cast<std::uint64_t>(frames));
  CHECK_EQ(job->calls, 20u);
  CHECK(physics->totalMs >= frames * 0.3);
  CHECK(update->totalMs >= physics->totalMs);
  CHECK(update->selfMs < update->totalMs); // Physics is nested inside Update
  CHECK(frame->selfMs < frame->totalMs);

  // nesting depths of the first frame with scopes
  for (const FrameRecord& f : capture->GetFrames())
  {
    for (const ScopesPacket& p : f.threadScopes)
    {
      for (const Scope& s : p.scopes)
      {
        const std::string_view name = capture->GetString(s.nameId);
        if (name == "Frame")
          CHECK_EQ(s.depth, 0);
        if (name == "Update" || name == "Render")
          CHECK_EQ(s.depth, 1);
        if (name == "Physics")
          CHECK_EQ(s.depth, 2);
      }
    }
  }

  CHECK_EQ(capture->GetMarkers().size(), 1u);
  if (!capture->GetMarkers().empty())
  {
    CHECK_EQ(capture->GetString(capture->GetMarkers()[0].textId), "Level loaded");
    CHECK(capture->GetMarkers()[0].category == MarkerCategory::Scene);
  }

  // loop iteration i runs in frame i + 2 (frame 1 is the time between plp_init and the first PLP_FRAME)
  const FrameRecord* f7 = capture->FindFrame(7);
  CHECK(f7 != nullptr && f7->counters.size() == 1 && f7->counters[0].value == 5.0);

  std::filesystem::remove(path);
}

TEST(SdkStraddlingScopes)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_straddle_test.plprof");

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  // The frame thread can sample its own open stack at every boundary.
  PLP_SCOPE_BEGIN("Long");
  Spin(std::chrono::microseconds(200));
  for (int i = 0; i < 4; ++i)
  {
    PLP_FRAME();
    Spin(std::chrono::microseconds(200));
  }
  PLP_SCOPE_END();
  PLP_FRAME();
  PLP_FRAME();
  plp_shutdown();

  const std::optional<Capture> capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;

  int found = 0;
  for (const FrameRecord& f : capture->GetFrames())
  {
    for (const ScopesPacket& p : f.threadScopes)
    {
      for (const Scope& s : p.scopes)
      {
        if (capture->GetString(s.nameId) != "Long")
          continue;

        CHECK_EQ(f.frame.frameIndex, static_cast<std::uint64_t>(found + 1));
        CHECK_EQ((s.flags & ScopeFlags::Straddle) != 0, found != 0);
        CHECK_EQ((f.frame.flags & FrameFlags::Straddle) != 0, found != 0);
        if (found != 0)
          CHECK_EQ(s.beginDeltaUs, 0u);
        CHECK(s.beginDeltaUs + s.durationUs <= f.frame.cpuUs);
        ++found;
      }
    }
  }
  CHECK_EQ(found, 5);
  const auto stats = AggregateScopes(*capture);
  const auto* span = Find(stats, "Long");
  CHECK(span && span->calls == 1 && span->frames == 5);
  if (span)
    CHECK_NEAR(span->maxMs, span->totalMs, 1e-6);

  std::filesystem::remove(path);
}

TEST(SdkFrameLocalHitch)
{
  const auto path = TempCapture("plasma_profiler_hitch_slices.plprof");
  const std::string file = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.frame_budget_ms = 0.5;
  config.capture_path = file.c_str();
  CHECK_EQ(plp_init(&config), 0);

  for (int i = 0; i < 6; ++i)
  {
    PLP_SCOPE_BEGIN("Baseline");
    Spin(std::chrono::microseconds(50));
    PLP_SCOPE_END();
    PLP_FRAME();
  }

  const auto first = plp_frame_index();
  PLP_SCOPE_BEGIN("Across");
  Spin(std::chrono::microseconds(1300));
  PLP_SCOPE_BEGIN("Child");
  Spin(std::chrono::microseconds(300));
  PLP_FRAME();
  Spin(std::chrono::microseconds(2400));
  PLP_SCOPE_END();
  Spin(std::chrono::microseconds(300));
  PLP_FRAME();
  Spin(std::chrono::microseconds(1200));
  PLP_SCOPE_END();
  plp_shutdown();

  const auto capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;

  for (std::uint64_t index = first; index <= first + 2; ++index)
  {
    const auto* frame = capture->FindFrame(index);
    const auto& hitches = capture->GetHitches();
    const auto it = std::find_if(hitches.begin(), hitches.end(), [index](const Hitch& h) { return h.frameIndex == index; });
    CHECK(frame && it != hitches.end());
    if (!frame || it == hitches.end())
      continue;

    std::uint32_t outer = 0, child = 0;
    for (const auto& thread : frame->threadScopes)
      for (const auto& scope : thread.scopes)
      {
        CHECK(scope.beginDeltaUs + scope.durationUs <= frame->frame.cpuUs);
        if (capture->GetString(scope.nameId) == "Across")
          outer = scope.durationUs;
        if (capture->GetString(scope.nameId) == "Child")
          child = scope.durationUs;
      }

    CHECK(outer > child);
    CHECK_EQ(child > 0, index != first + 2);
    bool sawParent = false, sawChild = false;
    for (const auto& culprit : it->culprits)
    {
      CHECK(culprit.ms <= it->frameMs + 0.001f);
      if (capture->GetString(culprit.nameId) == "Across")
      {
        CHECK_NEAR(culprit.ms, (outer - child) / 1000.0, 0.001);
        sawParent = true;
      }
      if (capture->GetString(culprit.nameId) == "Child")
      {
        CHECK_NEAR(culprit.ms, child / 1000.0, 0.001);
        sawChild = true;
      }
    }
    CHECK(sawParent);
    CHECK_EQ(sawChild, child > 0);
  }
  const auto stats = AggregateScopes(*capture);
  const auto* outer = Find(stats, "Across");
  const auto* child = Find(stats, "Child");
  CHECK(outer && outer->calls == 1 && outer->frames == 3);
  CHECK(child && child->calls == 1 && child->frames == 2);
  if (outer && child)
    CHECK_NEAR(outer->selfMs, outer->totalMs - child->totalMs, 0.001);
  std::filesystem::remove(path);
}

TEST(SdkLateWorkerSlices)
{
  const auto path = TempCapture("plasma_profiler_worker_slices.plprof");
  const std::string file = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = file.c_str();
  CHECK_EQ(plp_init(&config), 0);

  std::promise<void> started, finish;
  std::thread worker([&] {
    PLP_THREAD_NAME("Late worker", PLP_THREAD_WORKER);
    PLP_SCOPE_BEGIN("Long worker scope");
    started.set_value();
    finish.get_future().wait();
    Spin(std::chrono::microseconds(200));
    PLP_SCOPE_END();
  });
  started.get_future().wait();
  for (int i = 0; i < 3; ++i)
  {
    Spin(std::chrono::microseconds(200));
    PLP_FRAME();
  }
  finish.set_value();
  worker.join();
  plp_shutdown();

  const auto capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;
  const auto stats = AggregateScopes(*capture);
  const auto* span = Find(stats, "Long worker scope");
  // Frames 1 and 2 had already been sent. The pending frame and the final frame still have a valid intersection.
  CHECK(span && span->calls == 1 && span->frames == 2);
  for (const auto& f : capture->GetFrames())
    for (const auto& thread : f.threadScopes)
      for (const auto& scope : thread.scopes)
        if (capture->GetString(scope.nameId) == "Long worker scope")
        {
          CHECK(f.frame.frameIndex == 3 || f.frame.frameIndex == 4);
          CHECK(scope.flags & ScopeFlags::Straddle);
          CHECK_EQ(scope.beginDeltaUs, 0u);
          CHECK(scope.durationUs <= f.frame.cpuUs);
        }
  std::filesystem::remove(path);
}

TEST(SdkScopeSessionRestart)
{
  const auto path = TempCapture("plasma_profiler_session_restart.plprof");
  const std::string file = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.frame_budget_ms = 0.1;
  config.capture_path = file.c_str();
  CHECK_EQ(plp_init(&config), 0);
  PLP_SCOPE_BEGIN("Earlier session");
  PLP_SCOPE_BEGIN("Measured");
  Spin(std::chrono::microseconds(2000));
  PLP_SCOPE_END();
  plp_shutdown();

  CHECK_EQ(plp_init(&config), 0);
  PLP_SCOPE_BEGIN("Measured");
  Spin(std::chrono::microseconds(500));
  PLP_SCOPE_END();
  PLP_SCOPE_END(); // the root belongs to the earlier recording
  plp_shutdown();

  const auto capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;
  const auto stats = AggregateScopes(*capture);
  CHECK_EQ(stats.size(), 1u);
  CHECK(Find(stats, "Measured") != nullptr);
  CHECK(Find(stats, "Earlier session") == nullptr);
  for (const auto& f : capture->GetFrames())
    for (const auto& thread : f.threadScopes)
      for (const auto& scope : thread.scopes)
        CHECK_EQ(scope.depth, 0u);
  const auto& hitches = capture->GetHitches();
  CHECK_EQ(hitches.size(), 1u);
  if (!hitches.empty())
  {
    CHECK_EQ(capture->GetString(hitches.front().culprits[0].nameId), "Measured");
    CHECK_EQ(hitches.front().culprits[0].medianMs, 0.0f);
  }
  std::filesystem::remove(path);
}

// The last frame ends when plp_shutdown is called. Stopping the live server (a thread join) used to be counted in it,
// which made the last frame of every capture look like a hitch.
TEST(SdkLastFrameEndsAtShutdown)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_last_frame_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 18096; // the server must run: its shutdown is what used to stretch the frame
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  for (int i = 0; i < 10; ++i)
    ProfileFrame(i);
  plp_shutdown();

  const std::optional<Capture> capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture || capture->GetFrames().empty())
    return;

  // the last frame holds the "Frame" scope of the last ProfileFrame and almost nothing else
  const FrameRecord& last = capture->GetFrames().back();
  std::uint64_t topLevelUs = 0;
  for (const ScopesPacket& p : last.threadScopes)
  {
    for (const Scope& s : p.scopes)
      topLevelUs += s.depth == 0 ? s.durationUs : 0;
  }

  CHECK(topLevelUs > 0);
  CHECK(last.frame.cpuUs >= topLevelUs);
  CHECK(last.frame.cpuUs - topLevelUs < 1000);
  std::printf("  last frame %u us, its top-level scopes %llu us\n", last.frame.cpuUs, static_cast<unsigned long long>(topLevelUs));

  std::filesystem::remove(path);
}

TEST(SdkStreamsLiveOverTcp)
{
  const std::uint16_t port = 18086;

  plp_config config;
  plp_config_defaults(&config);
  config.app_name = "LiveTest";
  config.listen_port = port;
  CHECK_EQ(plp_init(&config), 0);

#if defined(_WIN32)
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  using Socket = SOCKET;
  const Socket invalid = INVALID_SOCKET;
#else
  using Socket = int;
  const Socket invalid = -1;
#endif

  Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  CHECK(s != invalid);

  // recv gives up after 2 s so a stalled stream fails the test instead of hanging it
#if defined(_WIN32)
  const DWORD timeoutMs = 2000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
  timeval timeout = {2, 0};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

  sockaddr_in address = {};
  address.sin_family = AF_INET;
  plp_stats liveStats{};
  plp_get_stats(&liveStats);
  address.sin_port = htons(liveStats.listen_port);
  inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  CHECK(connect(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);

  // wait until the server thread accepted the connection
  for (int i = 0; i < 200 && !plp_is_connected(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(plp_is_connected());

  // a Bookmark control packet from the viewer becomes a marker
  {
    std::vector<std::uint8_t> control;
    Writer w(control);
    w.Write(Bookmark{"From viewer", MarkerCategory::User});
    send(s, reinterpret_cast<const char*>(control.data()), static_cast<int>(control.size()), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  for (int i = 0; i < 20; ++i)
  {
    ProfileFrame(i);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  Capture capture;
  bool ok = true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (capture.GetFrames().size() < 15 && std::chrono::steady_clock::now() < deadline)
  {
    char buffer[65536];
    const int received = static_cast<int>(recv(s, buffer, sizeof(buffer), 0));
    if (received <= 0)
      break;

    ok &= capture.Feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(received))).Ok();
  }

#if defined(_WIN32)
  closesocket(s);
  WSACleanup();
#else
  close(s);
#endif

  plp_shutdown();

  CHECK(ok);
  CHECK(capture.HasHello());
  CHECK_EQ(capture.GetHello().appName, "LiveTest");
  CHECK(capture.GetHello().capabilities == 0x1700080ffeull);
  CHECK(capture.GetFrames().size() >= 15);
  CHECK(Find(AggregateScopes(capture), "Physics") != nullptr);

  bool bookmark = false;
  for (const Marker& m : capture.GetMarkers())
    bookmark |= capture.GetString(m.textId) == "From viewer";
  CHECK(bookmark);
}

namespace
{
#if defined(_WIN32)
  using Socket = SOCKET;
  const Socket InvalidSocket = INVALID_SOCKET;
  void CloseSocket(Socket s) { closesocket(s); }
#else
  using Socket = int;
  const Socket InvalidSocket = -1;
  void CloseSocket(Socket s) { close(s); }
#endif

  /// Connects to the SDK on 127.0.0.1:port and waits until it accepted. recv gives up after 'timeoutMs'.
  Socket ConnectToSdk(std::uint16_t port, int timeoutMs)
  {
    Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == InvalidSocket)
      return s;

#if defined(_WIN32)
    const DWORD timeout = static_cast<DWORD>(timeoutMs);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval timeout = {timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
      CloseSocket(s);
      return InvalidSocket;
    }

    for (int i = 0; i < 200 && !plp_is_connected(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return s;
  }

  void SendControl(Socket s, const std::vector<std::uint8_t>& packets)
  {
    send(s, reinterpret_cast<const char*>(packets.data()), static_cast<int>(packets.size()), 0);
    // the server thread polls the connection every few milliseconds
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  /// Waits until the server thread has sent everything queued so far, and returns plp_stats.bytes_sent.
  std::uint64_t SettledBytesSent()
  {
    plp_stats stats;
    plp_get_stats(&stats);
    std::uint64_t last = stats.bytes_sent;
    for (int i = 0; i < 40; ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      plp_get_stats(&stats);
      if (stats.bytes_sent == last && i >= 3)
        break;
      last = stats.bytes_sent;
    }
    return stats.bytes_sent;
  }
} // namespace

namespace
{
  Socket ConnectToCurrentSdk()
  {
    plp_stats stats{};
    plp_get_stats(&stats);
    return stats.listen_port ? ConnectToSdk(stats.listen_port, 300) : InvalidSocket;
  }
}

TEST(SdkGroupResyncAndReconnect)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 18136;
  config.capture_path = "groups-live.plprof";
  CHECK_EQ(plp_init(&config), 0);
  const plp_group_desc desc = {"test.lanes", 2, "Queues", "Lane", 1, 1, {"Left"},
    {{"Done", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE}}};
  plp_group handle = 0;
  const auto emit = [&]()
  {
    for (int i = 0; i < 6; ++i)
    {
      const plp_value value{static_cast<std::uint32_t>(plp_frame_index())};
      CHECK(plp_group_sample(handle, &value, 1));
      plp_frame();
    }
    return SettledBytesSent();
  };
  for (int round = 0; round < 2; ++round)
  {
    const Socket s = ConnectToCurrentSdk();
    CHECK(s != InvalidSocket);
    if (s == InvalidSocket)
      break;
    if (!round)
    {
      plp_frame();
      plp_frame(); // live Hello before registration
      handle = plp_register_group(&desc);
    }
    const auto start = emit();
    std::vector<std::uint8_t> bytes;
    Writer(bytes).WriteUnsubscribe();
    SendControl(s, bytes);
    CHECK_EQ(emit(), start);
    bytes.clear();
    Subscribe summary;
    summary.detail = Detail::Summary;
    Writer(bytes).Write(summary);
    SendControl(s, bytes);
    CHECK(emit() > start);
    Capture live;
    for (;;)
    {
      char chunk[257];
      const auto n = recv(s, chunk, sizeof(chunk), 0);
      if (n <= 0)
        break;
      CHECK(live.Feed({reinterpret_cast<const std::uint8_t*>(chunk), static_cast<std::size_t>(n)}).Ok());
    }
    CloseSocket(s);
    for (int i = 0; i < 100 && plp_is_connected(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(live.HasHello());
    CHECK_EQ(live.GetGroups().size(), 1u);
    CHECK_EQ(live.SkippedGroups(), 0u);
    if (!live.GetGroups().empty())
    {
      const auto& g = live.GetGroups()[0];
      CHECK_EQ(g.samples.size(), round ? 12u : 11u);
      CHECK_EQ(live.GetPacketCounts()[19], g.samples.size() + 2); // initial definition and resync
      for (const auto& p : g.samples)
        CHECK_EQ(g.Value(p, 0, 0), static_cast<double>(p.frame));
      std::printf("  connection %d: %zu group samples, two definitions, zero stopped bytes\n", round + 1, g.samples.size());
    }
  }
  plp_shutdown();
  const auto file = Capture::Load(config.capture_path);
  CHECK(file && file->GetGroups().size() == 1 && file->GetGroups()[0].samples.size() == 36);

  config.capture_path = "groups-pressure.plprof";
  config.max_outbox_bytes = 800;
  CHECK_EQ(plp_init(&config), 0);
  const Socket slow = ConnectToCurrentSdk();
  CHECK(slow != InvalidSocket);
  auto wide = desc;
  wide.row_count = 12;
  const char* labels[] = {"Alpha", "Beta", "Gamma", "Delta", "Epsilon", "Zeta", "Eta", "Theta", "Iota", "Kappa", "Lambda", "Mu"};
  for (int i = 0; i < 12; ++i)
    wide.rows[i] = labels[i];
  wide.metric_count = 4;
  for (int i = 1; i < 4; ++i)
  {
    wide.metrics[i] = desc.metrics[0];
    wide.metrics[i].name = labels[i];
  }
  handle = plp_register_group(&wide);
  plp_value values[48]{};
  for (int i = 0; i < 12; ++i)
  {
    CHECK(plp_group_sample(handle, values, 48));
    plp_frame();
  }
  CHECK(plp_group_live_drops() > 0);
  if (slow != InvalidSocket)
    CloseSocket(slow);
  plp_shutdown();
  const auto independent = Capture::Load(config.capture_path);
  CHECK(independent && independent->GetGroups().size() == 1 && independent->GetGroups()[0].samples.size() == 12);
}

// Stop capture in the viewer sends Unsubscribe: the application must stop sending frames until Subscribe, and a
// Subscribe at Summary detail sends frames without scopes. The capture file is not affected.
TEST(SdkHonoursSubscribeOverTcp)
{
  const std::uint16_t port = 18110;
  const std::filesystem::path path = TempCapture("plasma_profiler_subscribe_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.app_name = "SubscribeTest";
  config.listen_port = port;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

#if defined(_WIN32)
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

  const Socket s = ConnectToCurrentSdk();
  CHECK(s != InvalidSocket);
  CHECK(plp_is_connected());

  // frames 1 to 19 are sent (each frame is sent one PLP_FRAME after it closes)
  for (int i = 0; i < 20; ++i)
    ProfileFrame(i);
  const std::uint64_t subscribed = SettledBytesSent();
  CHECK(subscribed > 0);

  // stopped: frames 20 to 49 are not sent
  {
    std::vector<std::uint8_t> control;
    Writer(control).WriteUnsubscribe();
    SendControl(s, control);
  }
  const std::uint64_t stopBefore = SettledBytesSent();
  for (int i = 0; i < 30; ++i)
    ProfileFrame(i);
  PLP_MARKER(PLP_MARKER_USER, "While stopped");
  const std::uint64_t stopAfter = SettledBytesSent();
  CHECK_EQ(stopAfter, stopBefore);

  // started again at Summary detail: frames 50 to 69 are sent, without scopes
  {
    std::vector<std::uint8_t> control;
    Subscribe subscribe;
    subscribe.detail = Detail::Summary;
    Writer(control).Write(subscribe);
    SendControl(s, control);
  }
  for (int i = 0; i < 20; ++i)
    ProfileFrame(i);
  const std::uint64_t restarted = SettledBytesSent();
  CHECK(restarted > stopAfter);
  std::printf("  bytes sent: %llu subscribed, %llu after 30 stopped frames, %llu after restarting\n", static_cast<unsigned long long>(subscribed),
    static_cast<unsigned long long>(stopAfter - stopBefore), static_cast<unsigned long long>(restarted));

  Capture live;
  bool ok = true;
  for (;;)
  {
    char buffer[65536];
    const int received = static_cast<int>(recv(s, buffer, sizeof(buffer), 0));
    if (received <= 0)
      break; // the receive timeout: everything sent has been read
    ok &= live.Feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(received))).Ok();
  }

  CloseSocket(s);
#if defined(_WIN32)
  WSACleanup();
#endif
  plp_shutdown();

  CHECK(ok);
  CHECK(live.HasHello());
  CHECK(live.GetHello().detail == Detail::Full);
  CHECK(live.GetHello().producer.rfind("PlasmaProfilerSdk ", 0) == 0);

  // frame 1 is the time between plp_init and the first PLP_FRAME, so it has no scopes
  std::size_t early = 0, earlyWithScopes = 0, stopped = 0, late = 0, lateWithScopes = 0;
  for (const FrameRecord& f : live.GetFrames())
  {
    const std::uint64_t index = f.frame.frameIndex;
    if (index <= 19)
    {
      ++early;
      earlyWithScopes += f.threadScopes.empty() ? 0 : 1;
    }
    else if (index <= 49)
      ++stopped;
    else
    {
      ++late;
      lateWithScopes += f.threadScopes.empty() ? 0 : 1;
    }
  }
  CHECK_EQ(early, 19u);
  CHECK_EQ(earlyWithScopes, 18u);
  CHECK_EQ(stopped, 0u);
  CHECK_EQ(late, 20u);
  CHECK_EQ(lateWithScopes, 0u);
  CHECK(live.GetMarkers().empty());

  // the file has every frame, with scopes, and the marker
  const std::optional<Capture> file = Capture::Load(path);
  CHECK(file.has_value());
  if (file)
  {
    std::size_t withScopes = 0;
    for (const FrameRecord& f : file->GetFrames())
      withScopes += f.threadScopes.empty() ? 0 : 1;
    CHECK_EQ(file->GetFrames().size(), 71u);
    CHECK(withScopes >= 70u);
    CHECK_EQ(file->GetMarkers().size(), 1u);
  }
  std::filesystem::remove(path);
}

// Frame detail sends the top PLP_FRAME_DETAIL_DEPTH levels of scopes, and the thread mask leaves out other threads.
TEST(SdkDetailGatesScopeDepth)
{
  const std::uint16_t port = 18115;

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = port;
  CHECK_EQ(plp_init(&config), 0);

#if defined(_WIN32)
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

  const Socket s = ConnectToCurrentSdk();
  CHECK(s != InvalidSocket);
  {
    std::vector<std::uint8_t> control;
    Subscribe subscribe;
    subscribe.detail = Detail::Frame;
    subscribe.threadMask = ThreadMask::Main;
    Writer(control).Write(subscribe);
    SendControl(s, control);
  }

  std::thread worker([] {
    PLP_THREAD_NAME("Worker 0", PLP_THREAD_WORKER);
    PLP_SCOPE("Job");
    Spin(std::chrono::microseconds(100));
  });
  worker.join();

  for (int i = 0; i < 5; ++i)
  {
    PLP_FRAME();
    // eight nested levels; Frame detail keeps depths 0 to PLP_FRAME_DETAIL_DEPTH - 1
    for (int d = 0; d < 8; ++d)
      PLP_SCOPE_BEGIN("Nested");
    Spin(std::chrono::microseconds(50));
    for (int d = 0; d < 8; ++d)
      PLP_SCOPE_END();
  }
  SettledBytesSent();

  Capture live;
  for (;;)
  {
    char buffer[65536];
    const int received = static_cast<int>(recv(s, buffer, sizeof(buffer), 0));
    if (received <= 0)
      break;
    live.Feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(received)));
  }
  CloseSocket(s);
#if defined(_WIN32)
  WSACleanup();
#endif
  plp_shutdown();

  int maxDepth = -1;
  std::size_t scopes = 0;
  bool job = false;
  for (const FrameRecord& f : live.GetFrames())
  {
    for (const ScopesPacket& p : f.threadScopes)
    {
      for (const Scope& sc : p.scopes)
      {
        maxDepth = std::max<int>(maxDepth, sc.depth);
        ++scopes;
        job |= live.GetString(sc.nameId) == "Job";
      }
    }
  }
  CHECK(scopes > 0);
  CHECK_EQ(maxDepth, PLP_FRAME_DETAIL_DEPTH - 1);
  CHECK(!job);
}

// A taken port is not fatal: the SDK binds one of the next nine and reports it.
TEST(SdkFallsBackToTheNextPort)
{
  const std::uint16_t port = 18120;

#if defined(_WIN32)
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

  // another program holds the port
  Socket blocker = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(bind(blocker, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  CHECK(listen(blocker, 1) == 0);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = port;
  CHECK_EQ(plp_init(&config), 0);

  plp_stats stats;
  plp_get_stats(&stats);
  CHECK_EQ(stats.listen_port, port + 1);

  const Socket s = ConnectToSdk(stats.listen_port, 300);
  CHECK(s != InvalidSocket);
  CHECK(plp_is_connected());
  if (s != InvalidSocket)
    CloseSocket(s);

  plp_shutdown();
  plp_get_stats(&stats);
  CHECK_EQ(stats.listen_port, 0);

  CloseSocket(blocker);
#if defined(_WIN32)
  WSACleanup();
#endif
}

namespace
{
  /// A fake GPU clock for the tests: 10 ticks per SDK microsecond, 5000 ticks ahead.
  std::uint64_t Ticks(std::uint64_t us) { return us * 10 + 5000; }

  const GpuPass* FindPass(const Capture& capture, const FrameRecord& f, const char* name)
  {
    for (const GpuPacket& p : f.gpu)
    {
      for (const GpuPass& pass : p.passes)
      {
        if (capture.GetString(pass.nameId) == name)
          return &pass;
      }
    }
    return nullptr;
  }
} // namespace

// An engine with its own GPU timer fills the GPU page with plp_gpu_calibrate, plp_gpu_pass and plp_gpu_pass_counts.
// Results arrive two frames late; the frame is sent first as waiting for GPU timing and again with its GPU time.
TEST(SdkGpuPassesFromOwnTimer)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_gpu_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  // without a calibration point a pass cannot be placed in time
  plp_gpu_pass(PLP_GPU_GRAPHICS, "Too early", 0, 10, 0);

  const std::uint64_t base = plp_time_us();
  plp_gpu_calibrate(base, Ticks(base), 10000000);

  struct Recorded
  {
    std::uint64_t frame;
    std::uint64_t us;
  };
  std::vector<Recorded> recorded;
  for (int i = 0; i < 12; ++i)
  {
    PLP_FRAME();
    recorded.push_back({plp_frame_index(), plp_time_us()});
    Spin(std::chrono::microseconds(300));

    if (recorded.size() > 2)
    {
      const Recorded r = recorded[recorded.size() - 3];
      plp_gpu_frame(r.frame);
      plp_gpu_pass(PLP_GPU_GRAPHICS, "Shadows", Ticks(r.us + 100), Ticks(r.us + 600), 0);
      plp_gpu_pass_counts(12, 0, 3);
      plp_gpu_pass(PLP_GPU_GRAPHICS, "Lighting", Ticks(r.us + 600), Ticks(r.us + 1400), 0);
      plp_gpu_pass(PLP_GPU_COMPUTE, "Simulate", Ticks(r.us + 200), Ticks(r.us + 900), 0);
      plp_gpu_pass_counts(0, 8, 1);
      plp_gpu_frame(0);
    }
  }

  // without plp_gpu_frame, a pass belongs to the frame during which it began
  const std::uint64_t current = plp_frame_index();
  const std::uint64_t now = plp_time_us();
  plp_gpu_pass(PLP_GPU_COPY, "Upload", Ticks(now), Ticks(now + 50), 0);

  plp_stats stats;
  plp_get_stats(&stats);
  plp_shutdown();
  plp_get_stats(&stats);

  CHECK_EQ(stats.gpu_passes_dropped, 1u);
  CHECK_EQ(stats.gpu_passes_sent, 10u * 3u + 1u);

  const std::optional<Capture> capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;

  for (std::size_t i = 0; i < recorded.size(); ++i)
  {
    const FrameRecord* f = capture->FindFrame(recorded[i].frame);
    CHECK(f != nullptr);
    if (!f)
      continue;

    if (i + 2 >= recorded.size())
    {
      // its results never arrived; the last frame has the one pass placed by time. The capture is closed, so no frame
      // is left waiting for GPU timing.
      CHECK(FindPass(*capture, *f, "Shadows") == nullptr);
      CHECK_EQ(f->gpu.empty(), recorded[i].frame != current);
      CHECK((f->frame.flags & FrameFlags::GpuPending) == 0);
      continue;
    }

    const std::uint64_t at = recorded[i].us - f->frame.beginUs;
    const GpuPass* shadows = FindPass(*capture, *f, "Shadows");
    const GpuPass* lighting = FindPass(*capture, *f, "Lighting");
    const GpuPass* simulate = FindPass(*capture, *f, "Simulate");
    CHECK(shadows && lighting && simulate);
    if (!shadows || !lighting || !simulate)
      continue;

    CHECK_EQ(shadows->beginDeltaUs, at + 100);
    CHECK_EQ(shadows->durationUs, 500u);
    CHECK_EQ(shadows->draws, 12u);
    CHECK_EQ(shadows->barriers, 3u);
    CHECK(shadows->queue == GpuQueue::Graphics);
    CHECK_EQ(lighting->draws, 0u);
    CHECK(simulate->queue == GpuQueue::Compute);
    CHECK_EQ(simulate->beginDeltaUs, at + 200);
    CHECK_EQ(simulate->durationUs, 700u);
    CHECK_EQ(simulate->dispatches, 8u);

    // GPU time is how long at least one queue was busy: 100 to 1400 us, the compute pass overlapping the graphics ones
    CHECK_EQ(f->frame.gpuUs, 1300u);
    CHECK((f->frame.flags & FrameFlags::GpuPending) == 0);
  }

  const FrameRecord* last = capture->FindFrame(current);
  const GpuPass* upload = last ? FindPass(*capture, *last, "Upload") : nullptr;
  CHECK(upload && upload->queue == GpuQueue::Transfer);

  const std::vector<ScopeStats> gpu = AggregateGpu(*capture);
  CHECK(Find(gpu, "Shadows") && Find(gpu, "Lighting") && Find(gpu, "Simulate") && Find(gpu, "Upload"));
  CHECK(Find(gpu, "Too early") == nullptr);

  std::filesystem::remove(path);
}

TEST(SdkGpuBusyTimeAcrossBatches)
{
  const auto path = TempCapture("plasma_profiler_gpu_batches.plprof");
  const std::string file = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = file.c_str();

  for (int order = 0; order < 3; ++order)
  {
    CHECK_EQ(plp_init(&config), 0);
    const std::uint64_t target = plp_frame_index();
    plp_gpu_calibrate(plp_time_us(), 0, 1000000);
    PLP_FRAME();
    PLP_FRAME(); // the target has already been sent
    plp_gpu_frame(target);

    auto graphics = [] { plp_gpu_pass(PLP_GPU_GRAPHICS, "Repeated", 100, 1100, 0); };
    auto compute = [] { plp_gpu_pass(PLP_GPU_COMPUTE, "Repeated", 600, 1600, 0); };
    if (order == 2)
      compute();
    else
      graphics();
    if (order != 0)
      PLP_FRAME();
    if (order == 2)
      graphics();
    else
      compute();
    PLP_FRAME();

    // Nested and duplicate intervals add no busy time. Views and unavailable timestamps do not contribute.
    plp_gpu_pass(PLP_GPU_COPY, "Nested", 700, 800, 0);
    plp_gpu_pass(PLP_GPU_GRAPHICS, "Repeated", 100, 1100, 0);
    plp_gpu_pass(PLP_GPU_GRAPHICS, "View", 0, 4000, PLP_GPU_PASS_VIEW);
    plp_gpu_pass(PLP_GPU_GRAPHICS, "Unknown", 0, 4000, PLP_GPU_PASS_NO_TIMING);
    plp_gpu_pass(PLP_GPU_GRAPHICS, "Zero", 2300, 2300, 0);
    PLP_FRAME();

    // Reuse the same slot. Late results for the evicted frame must be dropped.
    while (plp_frame_index() < target + 258)
      PLP_FRAME();
    plp_gpu_frame(target);
    plp_gpu_pass(PLP_GPU_GRAPHICS, "Too late", 0, 5000, 0);
    plp_gpu_frame(target + 256);
    plp_gpu_pass(PLP_GPU_COPY, "Repeated", 50, 100, 0);
    plp_gpu_pass(PLP_GPU_COPY, "Gap", 200, 230, 0);
    plp_shutdown();

    plp_stats stats;
    plp_get_stats(&stats);
    CHECK_EQ(stats.gpu_passes_dropped, 1u);
    CHECK_EQ(stats.gpu_passes_sent, 9u);
    const auto capture = Capture::Load(path);
    CHECK(capture.has_value());
    if (!capture)
      return;

    const auto* first = capture->FindFrame(target);
    const auto* reused = capture->FindFrame(target + 256);
    CHECK(first && reused);
    if (!first || !reused)
      return;
    CHECK_EQ(first->frame.gpuUs, 1500u);
    CHECK_EQ(reused->frame.gpuUs, 80u);
    CHECK((first->frame.flags & (FrameFlags::GpuPending | FrameFlags::Truncated)) == 0);
    unsigned occurrences = 0;
    for (const auto& packet : first->gpu)
      for (const auto& pass : packet.passes)
        if (capture->GetString(pass.nameId) == "Repeated")
        {
          CHECK_EQ(pass.occurrence, occurrences);
          ++occurrences;
        }
    CHECK_EQ(occurrences, 3u);
    const auto* pass = FindPass(*capture, *reused, "Repeated");
    CHECK(pass && pass->occurrence == 0);
  }
  std::filesystem::remove(path);
}

TEST(SdkGpuOccurrenceLimit)
{
  const auto path = TempCapture("plasma_profiler_gpu_limit.plprof");
  const std::string file = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = file.c_str();
  CHECK_EQ(plp_init(&config), 0);

  const auto name = plp_string("Repeated pass");
  plp_gpu_calibrate(plp_time_us(), 0, 1000000);
  plp_gpu_frame(plp_frame_index());
  PLP_FRAME();
  PLP_FRAME();
  for (int i = 0; i < 65536; ++i)
    plp_gpu_pass_id(PLP_GPU_GRAPHICS, name, 1, 10, 0);
  PLP_FRAME();
  plp_gpu_pass_id(PLP_GPU_GRAPHICS, name, 1, 100, 0);
  plp_shutdown();

  plp_stats stats;
  plp_get_stats(&stats);
  CHECK_EQ(stats.gpu_passes_dropped, 1u);
  CHECK_EQ(stats.gpu_passes_sent, 65536u);
  const auto capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (capture)
  {
    const auto* f = capture->FindFrame(1);
    CHECK(f && f->frame.gpuUs == 9 && (f->frame.flags & FrameFlags::Truncated));
    if (f && !f->gpu.empty() && !f->gpu[0].passes.empty())
      CHECK_EQ(f->gpu[0].passes.back().occurrence, 65535u);
  }
  std::filesystem::remove(path);
}

// Memory categories form a tree whose parents include their children; allocator hooks count allocations. One Memory
// packet goes out per frame.
TEST(SdkMemoryCategories)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_memory_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  const std::uint32_t renderer = plp_memory_category("Test Renderer", nullptr);
  const std::uint32_t textures = plp_memory_category("Test Textures", "Test Renderer");
  const std::uint32_t meshes = plp_memory_category("Test Meshes", "Test Renderer");
  CHECK(renderer != 0 && textures != 0 && meshes != 0 && textures != meshes);
  CHECK_EQ(plp_memory_category("Test Textures", "Test Renderer"), textures);

  const std::uint32_t pool = plp_memory_category("Test Pool", "Test Renderer");
  CHECK(pool != 0);

  const int frames = 10;
  for (int i = 0; i < frames; ++i)
  {
    PLP_FRAME();
    // an allocator with statistics of its own: 100 bytes more per frame, and a peak of 5000 it reached between frames
    plp_memory_stats(pool, 100u * (i + 1), 5000, 3u * (i + 1), 2u * (i + 1));
    plp_memory_alloc(textures, 1024);
    if (i == 0)
      plp_memory_alloc(meshes, 8192);
    if (i == 5)
      plp_memory_free(meshes, 8192);
    PLP_MEMORY("Test Audio", 4096 * (i + 1));
    PLP_GPU_MEMORY("Test Render targets", 8u << 20);
  }

  plp_stats stats;
  plp_shutdown();
  plp_get_stats(&stats);
  CHECK_EQ(stats.memory_packets_sent, static_cast<std::uint64_t>(frames + 1));

  const std::optional<Capture> capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;

  CHECK_EQ(capture->GetMemory().size(), static_cast<std::size_t>(frames + 1));
  if (capture->GetMemory().empty())
    return;

  const MemoryPacket& m = capture->GetMemory().back();
  CHECK_EQ(m.frameIndex, static_cast<std::uint64_t>(frames + 1));
  const auto find = [&](const char* name) -> const AllocatorSample*
  {
    for (const AllocatorSample& a : m.allocators)
    {
      if (capture->GetString(a.nameId) == name)
        return &a;
    }
    return nullptr;
  };
  const AllocatorSample* r = find("Test Renderer");
  const AllocatorSample* t = find("Test Textures");
  const AllocatorSample* me = find("Test Meshes");
  const AllocatorSample* audio = find("Test Audio");
  const AllocatorSample* po = find("Test Pool");
  CHECK(r && t && me && audio && po);
  if (!r || !t || !me || !audio || !po)
    return;

  CHECK_EQ(po->liveBytes, 1000u);
  CHECK_EQ(po->peakBytes, 5000u);
  CHECK_EQ(po->allocs, 30u);
  CHECK_EQ(po->frees, 20u);
  CHECK_EQ(po->liveAllocations, 10u);
  CHECK_EQ(po->parentAllocatorId, r->allocatorId);

  CHECK_EQ(t->liveBytes, 10u * 1024u);
  CHECK_EQ(t->allocs, 10u);
  CHECK_EQ(t->liveAllocations, 10u);
  CHECK_EQ(t->parentAllocatorId, r->allocatorId);
  CHECK_EQ(t->parentNameId, r->nameId);
  CHECK_EQ(me->liveBytes, 0u);
  CHECK_EQ(me->frees, 1u);
  CHECK_EQ(me->peakBytes, 8192u);
  CHECK_EQ(r->liveBytes, 10u * 1024u + 1000u); // the children's bytes
  CHECK_EQ(r->peakBytes, 6u * 1024u + 8192u + 600u); // in the frame the meshes were freed, just before: peaks are exact
  CHECK_EQ(r->parentAllocatorId, 0u);
  CHECK_EQ(audio->liveBytes, 4096u * 10u);
  CHECK(m.gpu.size() == 1 && capture->GetString(m.gpu[0].categoryId) == "Test Render targets" && m.gpu[0].bytes == (8u << 20));

  const std::string digest = WriteDigest(*capture);
  CHECK(digest.find("## Memory") != std::string::npos);
  CHECK(digest.find("Test Render targets") != std::string::npos);

  std::filesystem::remove(path);
}

TEST(SdkSampledMemoryLifetime)
{
  const auto path = TempCapture("plasma_profiler_sampled_memory.plprof");
  const auto pathString = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  const auto world = plp_memory_category("Sample world", nullptr);
  const auto audio = plp_memory_category("Sample audio", nullptr);
  const auto a = plp_memory_category("Scratch", "Sample world");
  const auto b = plp_memory_category("Scratch", "Sample audio");
  CHECK(a && b && a != b);
  CHECK_EQ(plp_memory_category_under("Scratch", world), a);
  CHECK_EQ(plp_memory_category_under("Scratch", audio), b);
  CHECK_EQ(plp_memory_category_under("Invalid parent", UINT32_MAX), 0u);
  CHECK_EQ(plp_memory_category("Ambiguous", "Scratch"), 0u);
  const auto nested = plp_memory_category_under("Nested", b);
  const auto hook = plp_memory_category_under("Persistent hook", world);
  CHECK(nested && hook);
  plp_memory_alloc(hook, 64);
  plp_memory_stats(a, 4096, 8192, 5, 1);
  plp_memory_stats(b, 0, 0, 0, 0);
  plp_memory_stats(nested, 0, 0, 0, 0);
  plp_memory("Sample total", 1234);
  plp_gpu_memory("Sample GPU", 5678);
  PLP_FRAME();
  plp_memory_unpublish(a);
  plp_memory_unpublish(hook); // a hook remains live even if a producer attempts to withdraw it
  plp_memory_stats(nested, 1024, 1024, 2, 1);
  PLP_FRAME();
  plp_shutdown();

  const auto find = [](const MemoryPacket& sample, std::uint32_t id) -> const AllocatorSample*
  {
    for (const auto& row : sample.allocators)
      if (row.allocatorId == id) return &row;
    return nullptr;
  };

  auto cap = Capture::Load(path);
  CHECK(cap && cap->GetMemory().size() == 3);
  if (!cap || cap->GetMemory().size() != 3)
    return;
  const auto& first = cap->GetMemory()[0];
  const auto& last = cap->GetMemory().back();
  CHECK(find(first, a) && find(first, a)->liveBytes == 4096 && find(first, a)->parentAllocatorId == world);
  CHECK(find(first, world) && find(first, world)->liveBytes == 4160);
  CHECK(!find(last, a));
  CHECK(find(last, hook) && find(last, hook)->liveBytes == 64);
  CHECK(find(last, world) && find(last, world)->liveBytes == 64);
  CHECK(find(last, b) && find(last, b)->liveBytes == 1024 && find(last, b)->parentAllocatorId == audio);
  CHECK(find(last, nested) && find(last, nested)->parentAllocatorId == b);
  CHECK(find(last, audio) && find(last, audio)->liveBytes == 1024);
  CHECK(memory::Heap(*cap, last).valid);
  CHECK(last.gpu.size() == 1 && last.gpu.front().bytes == 5678);

  CHECK_EQ(plp_init(&config), 0);
  PLP_FRAME(); // no external observations yet
  plp_memory_stats(a, 128, 128, 1, 0);
  plp_memory_free(hook, 64);
  PLP_FRAME();
  plp_shutdown();
  auto next = Capture::Load(path);
  CHECK(next && next->GetMemory().size() == 3);
  if (!next || next->GetMemory().size() != 3)
    return;
  const auto& held = next->GetMemory().front();
  CHECK(!find(held, a) && !find(held, b) && !find(held, audio) && !find(held, nested));
  CHECK(held.gpu.empty());
  for (const auto& row : held.allocators)
    CHECK(next->GetString(row.nameId) != "Sample total");
  CHECK(find(held, world) && find(held, world)->liveBytes == 64);
  CHECK(find(held, hook) && find(held, hook)->liveAllocations == 1);
  const auto& fresh = next->GetMemory().back();
  CHECK(find(fresh, hook) && find(fresh, hook)->liveBytes == 0 && find(fresh, hook)->frees == 1);
  CHECK(find(fresh, a) && find(fresh, a)->liveBytes == 128 && find(fresh, a)->peakBytes == 128);
  CHECK(find(fresh, world) && find(fresh, world)->liveBytes == 128);
  std::filesystem::remove(path);
}

TEST(SdkSampledMemorySubtreePeak)
{
  const auto path = TempCapture("plasma_profiler_sampled_peak.plprof");
  const auto pathString = path.string();
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);
  const auto parent = plp_memory_category("Pool owner", nullptr);
  const auto a = plp_memory_category_under("Pool A", parent);
  const auto b = plp_memory_category_under("Pool B", parent);
  plp_memory_stats(a, 0, 0, 0, 0);
  plp_memory_stats(b, 100, 0, 1, 0);
  PLP_FRAME();
  plp_memory_stats(a, 100, 0, 1, 0);
  plp_memory_stats(b, 0, 0, 1, 1);
  PLP_FRAME();
  plp_shutdown();
  auto capture = Capture::Load(path);
  CHECK(capture && capture->GetMemory().size() == 3);
  if (!capture || capture->GetMemory().empty())
    return;
  const auto& rows = capture->GetMemory().back().allocators;
  auto owner = std::find_if(rows.begin(), rows.end(), [&](const auto& row){ return row.allocatorId == parent; });
  CHECK(owner != rows.end() && owner->peakBytes == 100 && owner->liveBytes == 100);
  std::filesystem::remove(path);
}

// A frame longer than twice the budget is sent as a hitch, flagged and named by its culprit; the CLI digest lists the
// same frames the viewer flags.
TEST(SdkSendsHitches)
{
  const std::filesystem::path path = TempCapture("plasma_profiler_hitch_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.frame_budget_ms = 2.0;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

  std::vector<std::uint64_t> stalled;
  for (int i = 0; i < 40; ++i)
  {
    PLP_FRAME();
    PLP_SCOPE("Frame");
    {
      PLP_SCOPE("Work");
      Spin(std::chrono::microseconds(500));
    }
    if (i == 20 || i == 30)
    {
      stalled.push_back(plp_frame_index());
      PLP_SCOPE("Stall");
      Spin(std::chrono::microseconds(6000));
    }
  }
  plp_shutdown();

  const std::optional<Capture> capture = Capture::Load(path);
  CHECK(capture.has_value());
  if (!capture)
    return;

  // the hitches are exactly the frames the viewer would flag: CPU time above twice the budget
  std::vector<std::uint64_t> slow, hitches;
  for (const FrameRecord& f : capture->GetFrames())
  {
    const bool over = f.frame.cpuUs / 1000.0 > capture->GetHello().frameBudgetMs * 2.0;
    if (over)
      slow.push_back(f.frame.frameIndex);
    CHECK_EQ(over, (f.frame.flags & FrameFlags::Hitch) != 0);
  }
  for (const Hitch& h : capture->GetHitches())
    hitches.push_back(h.frameIndex);
  CHECK(slow == hitches);

  for (const std::uint64_t index : stalled)
  {
    const auto it = std::find_if(capture->GetHitches().begin(), capture->GetHitches().end(), [&](const Hitch& h) { return h.frameIndex == index; });
    CHECK(it != capture->GetHitches().end());
    if (it == capture->GetHitches().end())
      continue;
    CHECK_EQ(capture->GetString(it->culprits[0].nameId), "Stall");
    CHECK(it->culprits[0].ms >= 6.0f);
    CHECK(it->frameMs >= 6.0f);
  }

  const std::string digest = WriteDigest(*capture);
  CHECK(digest.find("## Hitches (" + std::to_string(hitches.size()) + ")") != std::string::npos);
  CHECK(digest.find("Stall") != std::string::npos);

  std::filesystem::remove(path);
}

// What a viewer is sent follows its detail level: GPU passes from Frame up, memory from Full up. The file gets both.
TEST(SdkDetailGatesGpuAndMemory)
{
  const std::uint16_t port = 18125;
  const std::filesystem::path path = TempCapture("plasma_profiler_gating_test.plprof");
  std::filesystem::remove(path);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = port;
  const std::string pathString = path.string();
  config.capture_path = pathString.c_str();
  CHECK_EQ(plp_init(&config), 0);

#if defined(_WIN32)
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

  const Socket s = ConnectToCurrentSdk();
  CHECK(s != InvalidSocket);

  const std::uint64_t base = plp_time_us();
  plp_gpu_calibrate(base, Ticks(base), 10000000);
  const std::uint32_t pool = plp_memory_category("Gating pool", nullptr);
  CHECK(plp_memory_stack_period(8));
  CHECK(plp_track_alloc(pool, 908, 128, 0, "Game/Live"));

  struct Phase
  {
    Detail detail;
    std::uint64_t first = 0;
    std::uint64_t last = 0;
  };
  Phase phases[] = {{Detail::Summary}, {Detail::Frame}, {Detail::Full}};
  for (Phase& phase : phases)
  {
    std::vector<std::uint8_t> control;
    Subscribe subscribe;
    subscribe.detail = phase.detail;
    Writer(control).Write(subscribe);
    SendControl(s, control);

    phase.first = plp_frame_index();
    std::uint64_t lateStart = 0;
    for (int i = 0; i < 10; ++i)
    {
      PLP_FRAME();
      const std::uint64_t now = plp_time_us();
      plp_gpu_pass(PLP_GPU_GRAPHICS, "Gated pass", Ticks(now), Ticks(now + 20), 0);
      if (i == 2)
        lateStart = now;
      if (i == 5)
      {
        plp_gpu_frame(phase.first + 3);
        plp_gpu_pass(PLP_GPU_COMPUTE, "Gated pass", Ticks(lateStart + 10), Ticks(lateStart + 30), 0);
        plp_gpu_frame(0);
      }
      plp_memory_alloc(pool, 64);
      Spin(std::chrono::microseconds(100));
    }
    phase.last = plp_frame_index();
    SettledBytesSent();
  }
  PLP_FRAME();
  PLP_FRAME();
  SettledBytesSent();

  Capture live;
  for (;;)
  {
    char buffer[65536];
    const int received = static_cast<int>(recv(s, buffer, sizeof(buffer), 0));
    if (received <= 0)
      break;
    live.Feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(received)));
  }
  CloseSocket(s);
#if defined(_WIN32)
  WSACleanup();
#endif
  plp_shutdown();

  // a change of detail applies from the next frame sent: leave two frames of margin at each end of a phase
  for (const Phase& phase : phases)
  {
    // Summary omits the pass list but still needs the same corrected frame total.
    const auto* corrected = live.FindFrame(phase.first + 3);
    CHECK(corrected && corrected->frame.gpuUs == 30u);
    CHECK(corrected && corrected->gpu.size() == (phase.detail == Detail::Summary ? 0u : 2u));

    std::size_t frames = 0, withGpu = 0, withMemory = 0;
    for (std::uint64_t index = phase.first + 2; index + 2 <= phase.last; ++index)
    {
      const FrameRecord* f = live.FindFrame(index);
      if (!f || !f->hasFramePacket)
        continue;
      ++frames;
      withGpu += f->gpu.empty() ? 0 : 1;
      for (const MemoryPacket& m : live.GetMemory())
        if (m.frameIndex == index)
        {
          ++withMemory;
          CHECK(!m.detail.groups.empty() && m.detail.groups.front().name == "Game/Live");
          CHECK_EQ(m.detail.stackPeriod,8u);
        }
    }
    std::printf("  detail %d: %zu frames, %zu with GPU passes, %zu with memory\n", static_cast<int>(phase.detail), frames, withGpu, withMemory);
    CHECK(frames >= 5);
    CHECK_EQ(withGpu, phase.detail == Detail::Summary ? 0u : frames);
    CHECK_EQ(withMemory, phase.detail == Detail::Full ? frames : 0u);
  }

  const std::optional<Capture> file = Capture::Load(path);
  CHECK(file.has_value());
  if (file)
  {
    CHECK_EQ(file->GetMemory().size(), file->GetFrames().size());
    CHECK(!file->GetMemory().empty() && !file->GetMemory().back().detail.groups.empty() &&
      file->GetMemory().back().detail.groups.front().name == "Game/Live");
    for (const Phase& phase : phases)
    {
      const auto* corrected = file->FindFrame(phase.first + 3);
      CHECK(corrected && corrected->frame.gpuUs == 30u && corrected->gpu.size() == 2);
    }
    memory::Index recorded(file->GetMemory());
    for (const auto& sample : live.GetMemory())
    {
      const auto* matching = recorded.At(sample.frameIndex);
      CHECK(matching && matching->frameIndex == sample.frameIndex);
      if (!matching) continue;
      std::vector<std::uint8_t> networkBytes, fileBytes;
      Writer(networkBytes).Write(sample);
      Writer(fileBytes).Write(*matching);
      CHECK(networkBytes == fileBytes);
    }
    std::size_t withGpu = 0;
    for (const FrameRecord& f : file->GetFrames())
      withGpu += f.gpu.empty() ? 0 : 1;
    CHECK(withGpu >= 30u);
  }
  CHECK(plp_track_free(908));
  CHECK(plp_memory_detail_reset());
  std::filesystem::remove(path);
}

TEST(MemoryAttribution)
{
  using namespace pprf::memory;
  CHECK(Matches("Game", "Game"));
  CHECK(Matches("Game/Inventory/Items", "Game"));
  CHECK(!Matches("Gameplay", "Game"));
  CHECK(!Matches("game", "Game"));
  const float spikes[] = {1, 9, 4, 2};
  CHECK_EQ(Peak(spikes,0,4), 1u);
  std::vector<MemoryPacket> shuffled(2);
  shuffled[0].frameIndex = 12;
  shuffled[1].frameIndex = 5;
  Index index(shuffled);
  CHECK(!index.At(4));
  CHECK(index.At(11) == &shuffled[1]);

  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  const auto example = TempCapture("plprof-attribution-example.plprof").string();
  const auto roundtrip = TempCapture("plprof-attribution-replay.plprof");
  config.capture_path = example.c_str();
  CHECK_EQ(plp_init(&config), 0);
  auto heap = plp_memory_category("Shared heap", nullptr);
  plp_memory_site path[] = {{10,"Game::Tick",nullptr,0},{20,"Scene::Load",nullptr,0},{30,"Pool::Grow","Pool.cpp",93}};
  auto stack = plp_memory_stack(path,3);
  CHECK(stack && stack == plp_memory_stack(path,3));
  path[2].key = 31;
  auto other = plp_memory_stack(path,3);
  CHECK(other != stack);
  constexpr uint64_t M = 1048576;
  CHECK(plp_track_alloc(heap,1,32*M,stack,"Game/Inventory/Items"));
  CHECK(plp_track_alloc(heap,2,192*M,stack,"Engine/ScenePool"));
  CHECK(plp_track_alloc(heap,3,64*M,other,"Gameplay"));
  const auto privateName = std::string(1, 'C') + ':' + '/' + "private/file";
  CHECK(plp_track_alloc(heap,4,16*M,0,privateName.c_str()));
  CHECK(plp_track_alloc(heap,5,32*M,stack,"Game/Inventory"));
  plp_gpu_asset assets[] = {
    {1,6*M,303,4,"quarry/tx-7421","Rock_N.png","Basalt wall","Normal","BC5",8192,8192,2048,2048,2,12},
    {1,6*M,303,4,"quarry/tx-7421","Rock_N.png","Basalt steps","Normal","BC5",8192,8192,2048,2048,2,12},
    {2,6*M,890,3,"quarry/tx-9650","Rock_N.png","Granite","Normal","BC5",2048,2048,2048,2048,0,12},
    {3,22*M,412,1,"quarry/tx-1208","Rock_D.png","Basalt wall","Diffuse","BC7",4096,4096,4096,4096,0,13},
    {4,3*M,413,2,"quarry/tx-1209","Rock_AO.png","Basalt wall","Occlusion","BC4",2048,2048,2048,2048,0,12}};
  CHECK(plp_gpu_assets("Textures",assets,5));
  PLP_FRAME();
  CHECK(plp_track_resize(1,96*M));
  CHECK(plp_track_alloc(heap,6,96*M,stack,"Game/Inventory/Items"));
  CHECK(plp_track_free(6));
  for (int i=0;i<2;++i)
  {
    assets[i].bytes=86*M;
    assets[i].version=6;
    assets[i].streamed_width=assets[i].streamed_height=8192;
    assets[i].first_mip=0; assets[i].mip_count=14;
  }
  CHECK(plp_gpu_assets("Textures",assets,5));
  PLP_FRAME();
  plp_shutdown();
  for (uint64_t id=1;id<=5;++id) CHECK(plp_track_free(id));
  CHECK(plp_memory_detail_reset());
  auto file=Capture::Load(example);
  CHECK(file && file->GetMemory().size() >= 2);
  if (!file || file->GetMemory().size()<2) return;
  for(auto format : {FileFormat::V2,FileFormat::V3,FileFormat::V3Zstd})
  {
    CHECK(file->Save(roundtrip,nullptr,format));
    auto cap=Capture::Load(roundtrip);
    CHECK(cap && cap->GetMemory().size()>=2);
    if (!cap || cap->GetMemory().size()<2) return;
    auto& m=cap->GetMemory()[1];
    CHECK(cap->FindString("Pool::Grow") != 0);
    CHECK(cap->FindString(privateName) == 0);
    auto v=Heap(*cap,m,"Game");
    CHECK(v.valid && v.root.live==128*M);
    CHECK_EQ(Heap(*cap,m,"Game/Inventory/Items").root.live,96*M);
    CHECK_EQ(Heap(*cap,cap->GetMemory()[0],"Game").root.live,64*M);
    CHECK_EQ(v.root.released,96*M);
    CHECK(m.detail.groups.size()==5 && m.detail.groups[3].name.empty());
    auto tree=Heap(*cap,m);
    CHECK(tree.root.children.at(10).children.at(20).children.size()==2);
    auto gpu=Gpu(*cap,m);
    auto& textures=gpu.root.children.at(cap->FindString("Textures"));
    CHECK(gpu.valid && textures.live==117*M && textures.children.size()==4);
    CHECK(textures.children.at(1).copy=="quarry/tx-7421");
    CHECK(textures.children.at(1).info.find("Basalt steps")!=std::string::npos);
    CHECK(textures.children.at(2).copy=="quarry/tx-9650");
  }
  if (!std::getenv("PLP_KEEP_MEMORY_FIXTURE"))
  {
    std::filesystem::remove(example);
    std::filesystem::remove(roundtrip);
  }
}

TEST(MemoryDetailValidation)
{
  // Empty v1 extension on an otherwise unmodified v2 Memory payload.
  const std::vector<std::uint8_t> golden = {9,2,0,64,12,0,0,0, 0,0,0,0,0, 1,1,0,0,0,0,0};
  MemoryPacket m;
  m.detail.epoch = 1;
  std::vector<std::uint8_t> encoded;
  Writer(encoded).Write(m);
  CHECK(encoded == golden);
  Capture decoded;
  CHECK(decoded.Feed(golden).Ok() && decoded.GetMemory().size() == 1);
  m.detail.groups.push_back({1,1,"Bad stack",32,1,32,0});
  auto rejected = [&](){
    std::vector<std::uint8_t> bytes;
    Writer(bytes).Write(m);
    Capture c;
    return !c.Feed(bytes).Ok() && c.GetMemory().empty();
  };
  CHECK(rejected());
  m.detail.groups.front().stack = 0;
  m.detail.groups.front().name.assign(97,'a');
  CHECK(rejected());
  m.detail.groups.front().name.clear();
  m.detail.groups.front().released = 1;
  CHECK(rejected());
  m.detail.groups.resize(257);
  CHECK(rejected());
  auto pool = plp_memory_category("Failure checks",nullptr);
  CHECK(plp_track_alloc(pool,1,10,0,nullptr));
  CHECK(!plp_track_alloc(pool,1,12,0,nullptr));
  CHECK(!plp_memory_detail_reset());
  CHECK(plp_track_free(1));
  CHECK(!plp_track_free(1));
  CHECK(plp_memory_detail_reset());
  plp_gpu_asset repeated[2]{};
  repeated[0].resource_id = repeated[1].resource_id = 1;
  repeated[0].backing_id = repeated[1].backing_id = 2;
  repeated[0].bytes = 42;
  CHECK(!plp_gpu_assets("Rejected", repeated, 2));
  repeated[1].bytes = 42;
  CHECK(plp_gpu_assets("Aliases",repeated,2));
  CHECK(!plp_gpu_assets("Overlapping",repeated,1));
  CHECK(plp_memory_detail_reset());
}
