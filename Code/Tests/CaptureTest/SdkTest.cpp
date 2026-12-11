#include "TestMain.h"

#include <plasma_profiler.h>
#include <pprf/Analysis.h>
#include <pprf/Capture.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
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
  plp_shutdown();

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

  // "Long" spans three frame boundaries; it is sent with the frame it ends in, clipped and flagged Straddle
  PLP_SCOPE_BEGIN("Long");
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

        ++found;
        CHECK(s.flags & ScopeFlags::Straddle);
        CHECK_EQ(s.beginDeltaUs, 0u);
        CHECK(f.frame.flags & FrameFlags::Straddle);
      }
    }
  }
  CHECK_EQ(found, 1);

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
  address.sin_port = htons(port);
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

  const Socket s = ConnectToSdk(port, 300);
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

  const Socket s = ConnectToSdk(port, 300);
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
  address.sin_addr.s_addr = htonl(INADDR_ANY);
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
