#include "TestMain.h"

#include <pprf/Capture.h>
#include <pprf/Codec.h>

#include <algorithm>
#include <fstream>

using namespace pprf;

namespace
{
  // Golden vectors: byte-exact encodings worked out by hand from Spec/PPRF.md.
  // Any PPRF implementation must produce and accept exactly these bytes.

  // Hello { processId 42, appName "A", platform "W", qpcFrequency 1000000, frameBudgetMs 16, discardThresholdMs 0.5,
  //         firstFrameIndex 1, gpuCount 1, detail Frame }
  const std::vector<std::uint8_t> GoldenHello = {
    0x01, 0x02, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00,                // header, payload 23 bytes
    0x2A, 0x01, 0x41, 0x01, 0x57, 0xC0, 0x84, 0x3D,                // 42, "A", "W", var 1000000
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x40,                // f64 16.0
    0x00, 0x00, 0x00, 0x3F, 0x01, 0x01, 0x01};                     // f32 0.5, 1, 1, 1

  // Strings { 1 "Main", 300 "\xC3\xA9" }
  const std::vector<std::uint8_t> GoldenStrings = {
    0x03, 0x02, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00,
    0x02, 0x01, 0x04, 0x4D, 0x61, 0x69, 0x6E, 0xAC, 0x02, 0x02, 0xC3, 0xA9};

  // Frame { frameIndex 1, beginUs 1000, cpuUs 16667, gpuUs 0, waitUs 0, flags Hitch }
  const std::vector<std::uint8_t> GoldenFrame = {
    0x05, 0x02, 0x04, 0x00, 0x08, 0x00, 0x00, 0x00,
    0x01, 0xE8, 0x07, 0x9B, 0x82, 0x01, 0x00, 0x00};

  // Scopes { frameIndex 1, threadId 0x1234, [ {1, 0, 500, depth 0}, {2, 10, 200, depth 1, Deep, objectId 7} ] }
  const std::vector<std::uint8_t> GoldenScopes = {
    0x06, 0x02, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00,
    0x01, 0xB4, 0x24, 0x02,
    0x01, 0x00, 0xF4, 0x03, 0x00, 0x00,
    0x02, 0x0A, 0xC8, 0x01, 0x01, 0x02, 0x07};

  // Counters { frameIndex 1, [ {3, 1.5} ] }
  const std::vector<std::uint8_t> GoldenCounters = {
    0x08, 0x02, 0x00, 0x00, 0x0B, 0x00, 0x00, 0x00,
    0x01, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x3F};

  // Gpu { frameIndex 2, gpuIndex 0, [ {name 1, occurrence 0, Graphics, begin 100, duration 500, cpuRecord 0, draws 3,
  //       dispatches 0, barriers 2}, {name 2, occurrence 0, Compute, begin 200, duration 300, dispatches 4, barriers 1} ] }
  const std::vector<std::uint8_t> GoldenGpu = {
    0x07, 0x02, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x02,
    0x01, 0x00, 0x00, 0x64, 0xF4, 0x03, 0x00, 0x03, 0x00, 0x02, 0x00,
    0x02, 0x00, 0x01, 0xC8, 0x01, 0xAC, 0x02, 0x00, 0x00, 0x04, 0x01, 0x00};

  // Memory { timeUs 5000, frameIndex 2, generation 0,
  //          allocators [ {name 3, parent name 0, live 1000, peak 1500, allocs 10, frees 4, live allocations 6, id 1, parent 0},
  //                       {name 4, parent name 3, live 300, peak 300, allocs 2, frees 0, live allocations 2, id 2, parent 1} ],
  //          gpu [ {category 5, 65536 bytes} ] }
  const std::vector<std::uint8_t> GoldenMemory = {
    0x09, 0x02, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00,
    0x88, 0x27, 0x02, 0x00, 0x02,
    0x03, 0x00, 0xE8, 0x07, 0xDC, 0x0B, 0x0A, 0x04, 0x06, 0x01, 0x00,
    0x04, 0x03, 0xAC, 0x02, 0xAC, 0x02, 0x02, 0x00, 0x02, 0x02, 0x01,
    0x01, 0x05, 0x80, 0x80, 0x04};

  // Hitch { frameIndex 2, frameMs 40, culprits [ {6, 30 ms, median 2 ms}, none, none ], stallStackId 0 }
  const std::vector<std::uint8_t> GoldenHitch = {
    0x0B, 0x02, 0x00, 0x00, 0x21, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x20, 0x42,
    0x06, 0x00, 0x00, 0xF0, 0x41, 0x00, 0x00, 0x00, 0x40,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00};

  GpuPacket MakeGoldenGpu()
  {
    GpuPacket p;
    p.frameIndex = 2;
    GpuPass a;
    a.nameId = 1;
    a.queue = GpuQueue::Graphics;
    a.beginDeltaUs = 100;
    a.durationUs = 500;
    a.draws = 3;
    a.barriers = 2;
    GpuPass b;
    b.nameId = 2;
    b.queue = GpuQueue::Compute;
    b.beginDeltaUs = 200;
    b.durationUs = 300;
    b.dispatches = 4;
    b.barriers = 1;
    p.passes = {a, b};
    return p;
  }

  MemoryPacket MakeGoldenMemory()
  {
    MemoryPacket p;
    p.timeUs = 5000;
    p.frameIndex = 2;
    p.allocators.push_back({3, 0, 1000, 1500, 10, 4, 6, 1, 0});
    p.allocators.push_back({4, 3, 300, 300, 2, 0, 2, 2, 1});
    p.gpu.push_back({5, 65536});
    return p;
  }

  Hitch MakeGoldenHitch()
  {
    Hitch h;
    h.frameIndex = 2;
    h.frameMs = 40.0f;
    h.culprits[0] = {6, 30.0f, 2.0f};
    return h;
  }

  std::vector<std::uint8_t> Concat(std::initializer_list<const std::vector<std::uint8_t>*> parts)
  {
    std::vector<std::uint8_t> out;
    for (const auto* p : parts)
      out.insert(out.end(), p->begin(), p->end());
    return out;
  }

  Hello MakeGoldenHello()
  {
    Hello h;
    h.processId = 42;
    h.appName = "A";
    h.platform = "W";
    h.qpcFrequency = 1000000;
    h.frameBudgetMs = 16.0;
    h.discardThresholdMs = 0.5f;
    h.firstFrameIndex = 1;
    h.gpuCount = 1;
    h.detail = Detail::Frame;
    return h;
  }

  ScopesPacket MakeGoldenScopes()
  {
    ScopesPacket p;
    p.frameIndex = 1;
    p.threadId = 0x1234;
    p.scopes.push_back({1, 0, 500, 0, 0, 0});
    p.scopes.push_back({2, 10, 200, 1, ScopeFlags::Deep, 7});
    return p;
  }

  /// Records which packet types arrived and keeps the last value of a few of them.
  struct RecordingSink : Sink
  {
    std::vector<std::uint8_t> types;

    void OnHello(const Hello&) override { types.push_back(1); }
    void OnGoodbye() override { types.push_back(2); }
    void OnStrings(std::span<const StringEntry>) override { types.push_back(3); }
    void OnThreads(std::span<const ThreadEntry>) override { types.push_back(4); }
    void OnFrame(const Frame&) override { types.push_back(5); }
    void OnScopes(const ScopesPacket&) override { types.push_back(6); }
    void OnGpu(const GpuPacket&) override { types.push_back(7); }
    void OnCounters(const CountersPacket&) override { types.push_back(8); }
    void OnMemory(const MemoryPacket&) override { types.push_back(9); }
    void OnMarker(const Marker&) override { types.push_back(10); }
    void OnHitch(const Hitch&) override { types.push_back(11); }
    void OnStacks(std::span<const StackEntry>) override { types.push_back(12); }
    void OnSamples(const SamplesPacket&) override { types.push_back(13); }
    void OnModules(std::span<const Module>) override { types.push_back(14); }
    void OnSymbols(std::span<const Symbol>) override { types.push_back(15); }
    void OnObjects(std::span<const Object>) override { types.push_back(16); }
    void OnLeakReport(const LeakReport& p) override
    {
      types.push_back(17);
      leak = p;
    }
    void OnDeepStatus(const DeepStatus&) override { types.push_back(18); }
    void OnSubscribe(const Subscribe& p) override
    {
      types.push_back(64);
      subscribe = p;
    }
    void OnUnsubscribe() override { types.push_back(65); }
    void OnSetThreshold(const SetThreshold& p) override
    {
      types.push_back(66);
      threshold = p;
    }
    void OnRequestRange(const RequestRange&) override { types.push_back(67); }
    void OnBookmark(const Bookmark& p) override
    {
      types.push_back(68);
      bookmark = p;
    }
    void OnSetDeep(const SetDeep&) override { types.push_back(69); }
    void OnResolve(const Resolve& p) override
    {
      types.push_back(70);
      resolve = p;
    }
    void OnResolveObjects(const ResolveObjects&) override { types.push_back(71); }
    void OnLeakMark(const LeakMark&) override { types.push_back(72); }
    void OnLeakCycle(const LeakCycle& p) override
    {
      types.push_back(73);
      cycle = p;
    }
    void OnUnknownPacket(const PacketHeader& h, std::span<const std::uint8_t> payload) override
    {
      types.push_back(h.type);
      unknownPayload.assign(payload.begin(), payload.end());
    }

    LeakReport leak;
    Subscribe subscribe;
    SetThreshold threshold;
    Bookmark bookmark;
    Resolve resolve;
    LeakCycle cycle;
    std::vector<std::uint8_t> unknownPayload;
  };
} // namespace

TEST(GoldenVectorsEncode)
{
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);

  w.Write(MakeGoldenHello());
  CHECK(bytes == GoldenHello);

  bytes.clear();
  const StringEntry strings[] = {{1, "Main"}, {300, "\xC3\xA9"}};
  w.Write(std::span<const StringEntry>(strings));
  CHECK(bytes == GoldenStrings);

  bytes.clear();
  Frame frame;
  frame.frameIndex = 1;
  frame.beginUs = 1000;
  frame.cpuUs = 16667;
  frame.flags = FrameFlags::Hitch;
  w.Write(frame);
  CHECK(bytes == GoldenFrame);

  bytes.clear();
  w.Write(MakeGoldenScopes());
  CHECK(bytes == GoldenScopes);

  bytes.clear();
  CountersPacket counters;
  counters.frameIndex = 1;
  counters.values.push_back({3, 1.5});
  w.Write(counters);
  CHECK(bytes == GoldenCounters);
}

// Hello's producer is an optional trailing string: without it the packet is the golden vector, with it the string
// follows the detail byte and reads back.
TEST(HelloProducerIsOptional)
{
  Capture without;
  CHECK(without.Feed(GoldenHello).Ok());
  CHECK(without.GetHello().producer.empty());

  Hello hello = MakeGoldenHello();
  hello.producer = "PlasmaProfilerSdk 0.2.0";
  std::vector<std::uint8_t> bytes;
  Writer(bytes).Write(hello);
  CHECK_EQ(bytes.size(), GoldenHello.size() + 1 + hello.producer.size());
  CHECK(std::equal(GoldenHello.begin() + 8, GoldenHello.end(), bytes.begin() + 8)); // same fields, longer payload

  Capture with;
  CHECK(with.Feed(bytes).Ok());
  CHECK_EQ(with.GetHello().producer, "PlasmaProfilerSdk 0.2.0");
  CHECK(with.GetHello().detail == Detail::Frame);
}

TEST(GoldenCapabilities)
{
  // Header flag 1, empty producer, Frame + Gpu + Subscribe + Bookmark, little endian.
  auto golden = GoldenHello;
  golden[2] = 1;
  golden[4] = 32;
  golden.insert(golden.end(), {0, 0xa0, 0, 0, 0, 0x11, 0, 0, 0});
  Hello hello = MakeGoldenHello();
  hello.capabilities = Capability(PacketType::Frame) | Capability(PacketType::Gpu)
    | Capability(PacketType::Subscribe) | Capability(PacketType::Bookmark);
  std::vector<std::uint8_t> bytes;
  Writer(bytes).Write(hello);
  CHECK(bytes == golden);
  Capture c;
  CHECK(c.Feed(GoldenHello).Ok());
  CHECK(!c.GetHello().capabilities);
  CHECK(c.Feed(golden).Ok());
  CHECK(c.GetHello().capabilities == hello.capabilities);
  bytes.clear();
  hello.capabilities = 0;
  Writer(bytes).Write(hello);
  CHECK(c.Feed(bytes).Ok());
  CHECK(c.GetHello().capabilities == 0);
  golden.pop_back();
  --golden[4];
  CHECK(c.Feed(golden).error == DecodeError::Malformed);
}

TEST(GoldenFileEnvelopes)
{
  const std::vector<std::uint8_t> v2 = {'P','P','R','F', 2,0,0,0};
  const std::vector<std::uint8_t> v3 = {'P','P','R','F', 3,0,0,0, 0,0,0,0, 47,0,0,0};
  const auto path = std::filesystem::temp_directory_path() / "pprf-golden.plprof";
  // Fixed zstd frame with one raw block and a content checksum. Readers must
  // accept it even if a newer encoder chooses a different block representation.
  const std::vector<std::uint8_t> zstd = {'P','P','R','F',3,0,0,0,1,0,0,0,47,0,0,0,40,181,47,253,36,47,121,1,0};
  const std::vector<std::uint8_t> checksum = {141,106,221,121};
  const auto compressed = Concat({&zstd, &GoldenHello, &GoldenFrame, &checksum});
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(compressed.data()), compressed.size());
  auto legacy = Capture::Load(path);
  CHECK(legacy && legacy->FindFrame(1) && legacy->FindFrame(1)->frame.cpuUs == 16667);
  for (auto header : {v2, v3})
  {
    const auto golden = Concat({&header, &GoldenHello, &GoldenFrame});
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(golden.data()), golden.size());
    auto c = Capture::Load(path);
    CHECK(c && c->FindFrame(1) && c->FindFrame(1)->frame.cpuUs == 16667);
    if (!c)
      continue;
    CHECK(c->Save(path, nullptr, header == v2 ? FileFormat::V2 : FileFormat::V3));
    std::ifstream file(path, std::ios::binary);
    const std::vector<std::uint8_t> actual(std::istreambuf_iterator<char>(file), {});
    CHECK(actual == golden);
  }
  std::filesystem::remove(path);
}

TEST(CompressedCaptureRoundTrip)
{
  const auto folder = std::filesystem::temp_directory_path();
  const auto path = folder / "pprf-compressed.plprof";
  const auto copy = folder / "pprf-restored.plprof";
  Capture c;
  c.OnHello(MakeGoldenHello());
  const StringEntry sparse[] = {{0xffffffffu, "Sparse ID"}, {1, "Shared"}};
  c.OnStrings(sparse);
  c.OnFrame(Frame{2, 100, 3000});
  auto gpu = MakeGoldenGpu();
  gpu.passes.push_back({1, 0, GpuQueue::Transfer, 300, 10});
  c.OnGpu(gpu);
  std::string error;
  CHECK(c.Save(path, &error, FileFormat::V3Zstd));
  CHECK(Capture::Repack(path, copy, FileFormat::V3, &error));
  for (const auto& file : {path, copy})
  {
    auto opened = Capture::Load(file, &error);
    CHECK(opened && opened->FindFrame(2));
    if (!opened)
      continue;
    CHECK_EQ(opened->GetString(0xffffffffu), "Sparse ID");
    std::vector<std::uint8_t> before, after;
    c.Encode(before);
    opened->Encode(after);
    CHECK(before == after);
  }
  CHECK(!Capture::Repack(path, path, FileFormat::V2, &error));
  std::ifstream file(path, std::ios::binary);
  const std::vector<std::uint8_t> valid(std::istreambuf_iterator<char>(file), {});
  file.close();
  CHECK(valid.size() > 21);
  if (valid.size() <= 21)
    return;
  const std::vector<std::uint8_t> prefix = {'P','P','R','F',3,0,0,0,1,0,0,0};
  CHECK(std::equal(prefix.begin(), prefix.end(), valid.begin()));
  const auto reject = [&](std::vector<std::uint8_t> bytes) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    error.clear();
    CHECK(!Capture::Load(path, &error));
    CHECK(!error.empty());
  };
  for (auto offset : {0u, 4u, 8u, 12u, 15u, 16u, 20u})
  {
    auto bad = valid;
    bad[offset] ^= offset == 15 ? 0x80 : 4;
    reject(bad);
  }
  auto bad = valid;
  bad.back() ^= 1;
  reject(bad);
  bad.pop_back();
  reject(bad);
  bad = valid;
  bad.push_back(0);
  reject(bad);
  bad = valid;
  bad.insert(bad.end(), valid.begin() + 16, valid.end());
  reject(bad);
  reject({valid.begin(), valid.begin() + 15});
  std::filesystem::remove(path);
  std::filesystem::remove(copy);
}

TEST(RepackPreservesUnknownPacketsAndRejectsMalformedInput)
{
  const auto dir = std::filesystem::temp_directory_path();
  const auto path = dir / "pprf-extension.plprof";
  const auto packed = dir / "pprf-extension-packed.plprof";
  const auto restored = dir / "pprf-extension-restored.plprof";
  const std::vector<std::uint8_t> header = {'P','P','R','F',2,0,0,0};
  const std::vector<std::uint8_t> extension = {53,2,0,0,2,0,0,0,123,234};
  auto raw = Concat({&header, &GoldenHello, &extension, &GoldenFrame});
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(raw.data()), raw.size());
  CHECK(Capture::Repack(path, packed, FileFormat::V3Zstd));
  CHECK(Capture::Repack(packed, restored, FileFormat::V2));
  raw.pop_back();
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(raw.data()), raw.size());
  std::string error;
  CHECK(!Capture::Repack(path, restored, FileFormat::V3, &error));
  CHECK(!error.empty());
  std::ifstream file(restored, std::ios::binary);
  const std::vector<std::uint8_t> actual(std::istreambuf_iterator<char>(file), {});
  file.close();
  CHECK(actual == Concat({&header, &GoldenHello, &extension, &GoldenFrame}));
  for (const auto& p : {path, packed, restored})
    std::filesystem::remove(p);
}

TEST(GoldenVectorsDecode)
{
  const std::vector<std::uint8_t> stream = Concat({&GoldenHello, &GoldenStrings, &GoldenFrame, &GoldenScopes, &GoldenCounters});

  Capture capture;
  const DecodeResult result = Decode(stream, capture);
  CHECK(result.Ok());
  CHECK_EQ(result.consumed, stream.size());

  CHECK_EQ(capture.GetHello().processId, 42u);
  CHECK_EQ(capture.GetHello().appName, "A");
  CHECK_EQ(capture.GetHello().qpcFrequency, 1000000u);
  CHECK_NEAR(capture.GetHello().frameBudgetMs, 16.0, 0);
  CHECK_NEAR(capture.GetHello().discardThresholdMs, 0.5, 0);

  CHECK_EQ(capture.GetString(1), "Main");
  CHECK_EQ(capture.GetString(300), "\xC3\xA9");
  CHECK_EQ(capture.GetString(2), "");

  CHECK_EQ(capture.GetFrames().size(), 1u);
  const FrameRecord& f = capture.GetFrames()[0];
  CHECK(f.hasFramePacket);
  CHECK_EQ(f.frame.beginUs, 1000u);
  CHECK_EQ(f.frame.cpuUs, 16667u);
  CHECK_EQ(f.frame.flags, FrameFlags::Hitch);

  CHECK_EQ(f.threadScopes.size(), 1u);
  CHECK_EQ(f.threadScopes[0].threadId, 0x1234u);
  CHECK_EQ(f.threadScopes[0].scopes.size(), 2u);
  CHECK_EQ(f.threadScopes[0].scopes[0].durationUs, 500u);
  CHECK_EQ(f.threadScopes[0].scopes[1].depth, 1);
  CHECK_EQ(f.threadScopes[0].scopes[1].objectId, 7u);

  CHECK_EQ(f.counters.size(), 1u);
  CHECK_NEAR(f.counters[0].value, 1.5, 0);
}

TEST(EveryPacketTypeRoundTrips)
{
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);

  w.Write(MakeGoldenHello());
  w.WriteGoodbye();
  const StringEntry strings[] = {{1, "x"}};
  w.Write(std::span<const StringEntry>(strings));
  const ThreadEntry threads[] = {{77, 1, ThreadKind::Worker, true}};
  w.Write(std::span<const ThreadEntry>(threads));
  w.Write(Frame{5, 100, 200, 300, 4, FrameFlags::GpuPending});
  w.Write(MakeGoldenScopes());

  GpuPacket gpu;
  gpu.frameIndex = 5;
  gpu.passes.push_back({1, 2, GpuQueue::Compute, 3, 4, 5, 6, 7, 8, GpuPassFlags::ViewScope});
  w.Write(gpu);

  CountersPacket counters;
  counters.frameIndex = 5;
  counters.values.push_back({1, -2.25});
  w.Write(counters);

  MemoryPacket memory;
  memory.timeUs = 9;
  memory.allocators.push_back({1, 0, 1ull << 40, 2, 3, 4, 5, 6, 0});
  memory.gpu.push_back({1, 123456789});
  w.Write(memory);

  w.Write(Marker{5, 10, MarkerCategory::Asset, 1});

  Hitch hitch;
  hitch.frameIndex = 5;
  hitch.frameMs = 50;
  hitch.culprits[0] = {1, 30, 2};
  w.Write(hitch);

  const StackEntry stacks[] = {{1, {0x7FF000001000ull, 0x7FF000002000ull}}};
  w.Write(std::span<const StackEntry>(stacks));

  SamplesPacket samples;
  samples.frameIndex = 5;
  samples.threadId = 77;
  samples.samples.push_back({1, 1, 1});
  w.Write(samples);

  const Module modules[] = {{1, 0x140000000ull, 0x10000, {1, 2}, 3, 1}};
  w.Write(std::span<const Module>(modules));
  const Symbol symbols[] = {{0x7FF000001000ull, 1, 1, 42}};
  w.Write(std::span<const Symbol>(symbols));
  const Object objects[] = {{9, 1, {3, 4}}};
  w.Write(std::span<const Object>(objects));

  LeakReport leak;
  leak.cycles = 3;
  leak.rows.push_back({LeakKind::Resource, 1, 0, 1, {1, 2, 3}, {10, 20, 30}, LeakVerdict::Leak});
  w.Write(leak);

  w.Write(DeepStatus{true, 4000, 10, 0.25f});
  w.Write(Subscribe{Detail::Full, ThreadMask::Main, 128, "GPU*"});
  w.WriteUnsubscribe();
  w.Write(SetThreshold{0.05f});
  w.Write(RequestRange{1, 2});
  w.Write(Bookmark{"here", MarkerCategory::Play});
  w.Write(SetDeep{true, 8000, ThreadMask::All, 60});
  w.Write(Resolve{{1, 1ull << 63}});
  w.Write(ResolveObjects{{1, 2, 3}});
  w.Write(LeakMark{"mark"});
  w.Write(LeakCycle{LeakCycleAction::Custom, 4, 1000, false, "cmd"});

  RecordingSink sink;
  const DecodeResult result = Decode(bytes, sink);
  CHECK(result.Ok());
  CHECK_EQ(result.consumed, bytes.size());

  const std::vector<std::uint8_t> expected = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73};
  CHECK(sink.types == expected);

  CHECK_EQ(sink.leak.rows.size(), 1u);
  CHECK(sink.leak.rows[0].bytes == (std::vector<std::uint64_t>{10, 20, 30}));
  CHECK_EQ(sink.subscribe.counterFilter, "GPU*");
  CHECK_NEAR(sink.threshold.ms, 0.05, 1e-7);
  CHECK_EQ(sink.bookmark.text, "here");
  CHECK_EQ(sink.resolve.addresses[1], 1ull << 63);
  CHECK_EQ(sink.cycle.settleFrames, 1000);
  CHECK_EQ(sink.cycle.custom, "cmd");
}

TEST(CaptureEncodeIsStable)
{
  // decode -> encode -> decode -> encode must give the same bytes the second time
  const std::vector<std::uint8_t> stream = Concat({&GoldenHello, &GoldenStrings, &GoldenFrame, &GoldenScopes, &GoldenCounters});

  Capture first;
  CHECK(Decode(stream, first).Ok());

  std::vector<std::uint8_t> once;
  first.Encode(once);

  Capture second;
  CHECK(Decode(once, second).Ok());

  std::vector<std::uint8_t> twice;
  second.Encode(twice);

  CHECK(once == twice);
  CHECK_EQ(second.GetFrames().size(), 1u);
  CHECK_EQ(second.GetString(300), "\xC3\xA9");
}

TEST(PartialPacketsWaitForMoreBytes)
{
  const std::vector<std::uint8_t> stream = Concat({&GoldenHello, &GoldenStrings, &GoldenFrame, &GoldenScopes, &GoldenCounters});

  // feeding the stream split at every position gives the same capture as feeding it at once
  for (std::size_t split = 0; split <= stream.size(); ++split)
  {
    Capture capture;
    const DecodeResult a = capture.Feed(std::span<const std::uint8_t>(stream.data(), split));
    const DecodeResult b = capture.Feed(std::span<const std::uint8_t>(stream.data() + split, stream.size() - split));

    CHECK(a.Ok());
    CHECK(b.Ok());
    CHECK_EQ(capture.GetFrames().size(), 1u);
    CHECK_EQ(capture.GetString(1), "Main");

    if (!capture.GetFrames().empty())
      CHECK_EQ(capture.GetFrames()[0].threadScopes.size(), 1u);
  }

  // a header alone consumes nothing
  Sink ignore;
  const DecodeResult partial = Decode(std::span<const std::uint8_t>(GoldenFrame.data(), 10), ignore);
  CHECK(partial.Ok());
  CHECK_EQ(partial.consumed, 0u);
}

TEST(MalformedInputIsRejected)
{
  Sink ignore;

  // wrong version
  std::vector<std::uint8_t> wrongVersion = GoldenFrame;
  wrongVersion[1] = 3;
  CHECK(Decode(wrongVersion, ignore).error == DecodeError::WrongVersion);

  // payload shorter than its fields: Frame with a 1 byte payload
  const std::vector<std::uint8_t> shortFrame = {0x05, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01};
  CHECK(Decode(shortFrame, ignore).error == DecodeError::Malformed);

  // element count larger than the payload can hold
  const std::vector<std::uint8_t> hugeCount = {0x03, 0x02, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
  CHECK(Decode(hugeCount, ignore).error == DecodeError::Malformed);

  // var32 field that overflows 32 bits: Frame.cpuUs = 2^35
  const std::vector<std::uint8_t> overflow = {0x05, 0x02, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01, 0x00, 0x00};
  CHECK(Decode(overflow, ignore).error == DecodeError::Malformed);

  // the packets before a bad one are still consumed
  const std::vector<std::uint8_t> goodThenBad = Concat({&GoldenFrame, &shortFrame});
  const DecodeResult result = Decode(goodThenBad, ignore);
  CHECK(result.error == DecodeError::Malformed);
  CHECK_EQ(result.consumed, GoldenFrame.size());
}

TEST(UnknownPacketsAreSkipped)
{
  const std::vector<std::uint8_t> unknown = {0x30, 0x02, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0xAA, 0xBB, 0xCC};
  const std::vector<std::uint8_t> stream = Concat({&unknown, &GoldenFrame});

  RecordingSink sink;
  const DecodeResult result = Decode(stream, sink);
  CHECK(result.Ok());
  CHECK_EQ(result.consumed, stream.size());
  CHECK(sink.types == (std::vector<std::uint8_t>{0x30, 5}));
  CHECK(sink.unknownPayload == (std::vector<std::uint8_t>{0xAA, 0xBB, 0xCC}));
}

// The packets the SDK sends since 0.3.0: GPU passes, memory categories and hitches.
TEST(GoldenVectorsGpuMemoryHitch)
{
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);

  w.Write(MakeGoldenGpu());
  CHECK(bytes == GoldenGpu);

  bytes.clear();
  w.Write(MakeGoldenMemory());
  CHECK(bytes == GoldenMemory);

  bytes.clear();
  w.Write(MakeGoldenHitch());
  CHECK(bytes == GoldenHitch);

  const std::vector<std::uint8_t> stream = Concat({&GoldenHello, &GoldenFrame, &GoldenGpu, &GoldenMemory, &GoldenHitch});
  Capture capture;
  const DecodeResult result = Decode(stream, capture);
  CHECK(result.Ok());
  CHECK_EQ(result.consumed, stream.size());

  const FrameRecord* f = capture.FindFrame(2);
  CHECK(f != nullptr && f->gpu.size() == 1 && f->gpu[0].passes.size() == 2);
  if (f && f->gpu.size() == 1 && f->gpu[0].passes.size() == 2)
  {
    const GpuPass& b = f->gpu[0].passes[1];
    CHECK(b.queue == GpuQueue::Compute);
    CHECK_EQ(b.beginDeltaUs, 200u);
    CHECK_EQ(b.durationUs, 300u);
    CHECK_EQ(b.dispatches, 4u);
    CHECK_EQ(f->gpu[0].passes[0].draws, 3u);
  }

  CHECK_EQ(capture.GetMemory().size(), 1u);
  if (!capture.GetMemory().empty())
  {
    const MemoryPacket& m = capture.GetMemory()[0];
    CHECK_EQ(m.timeUs, 5000u);
    CHECK_EQ(m.allocators.size(), 2u);
    CHECK(m.allocators.size() == 2 && m.allocators[1].parentAllocatorId == 1 && m.allocators[1].parentNameId == 3);
    CHECK(m.allocators.size() == 2 && m.allocators[0].peakBytes == 1500 && m.allocators[0].liveAllocations == 6);
    CHECK(m.gpu.size() == 1 && m.gpu[0].bytes == 65536);
  }

  CHECK_EQ(capture.GetHitches().size(), 1u);
  if (!capture.GetHitches().empty())
  {
    const Hitch& h = capture.GetHitches()[0];
    CHECK_EQ(h.frameIndex, 2u);
    CHECK_NEAR(h.frameMs, 40.0, 0);
    CHECK_EQ(h.culprits[0].nameId, 6u);
    CHECK_NEAR(h.culprits[0].medianMs, 2.0, 0);
    CHECK_EQ(h.culprits[1].nameId, 0u);
  }
}
