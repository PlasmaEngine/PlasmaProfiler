#pragma once

// Decoded PPRF payloads. Field order and meaning follow Spec/PPRF.md.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pprf
{
  constexpr std::uint8_t PacketVersion = 2;
  constexpr std::uint32_t FileMagic = 0x46525050; // the bytes 'PPRF'
  constexpr std::uint32_t HeaderSize = 8;

  enum class PacketType : std::uint8_t
  {
    Invalid = 0,

    // producer -> viewer
    Hello = 1,
    Goodbye,
    Strings,
    Threads,
    Frame,
    Scopes,
    Gpu,
    Counters,
    Memory,
    Marker,
    Hitch,
    Stacks,
    Samples,
    Modules,
    Symbols,
    Objects,
    LeakReport,
    DeepStatus,
    Group = 19, // optional declarative views, capability bit 19

    // viewer -> producer
    Subscribe = 64,
    Unsubscribe,
    SetThreshold,
    RequestRange,
    Bookmark,
    SetDeep,
    Resolve,
    ResolveObjects,
    LeakMark,
    LeakCycle,
  };

  // Packet IDs 1..31 use their ID as a bit index. Control IDs 64..95 start at bit 32.
  constexpr std::uint64_t Capability(PacketType type)
  {
    const auto id = static_cast<unsigned>(type);
    if (id >= 64 && id < 96)
      return 1ull << (id - 32);
    return id > 0 && id < 32 ? 1ull << id : 0;
  }

  constexpr std::uint16_t HelloHasCapabilities = 1;

  enum class Detail : std::uint8_t { Summary, Frame, Full, Deep };
  enum class ThreadKind : std::uint8_t { Main, Worker, Loading, Other, Editor, Gpu };
  enum class GpuQueue : std::uint8_t { Graphics, Compute, Transfer };
  enum class MarkerCategory : std::uint8_t { User, Scene, Play, Asset, Shader, HotReload, GC, Stream, Leak };
  enum class LeakKind : std::uint8_t { Heap, Resource, GpuObject, WorldObject, Managed, Exit };
  enum class LeakVerdict : std::uint8_t { Leak, Cache, Init, Transient, Suppressed };
  enum class LeakCycleAction : std::uint8_t { PlayStop, ReopenScene, StreamLevel, Custom };

  namespace ThreadMask
  {
    enum : std::uint8_t { Main = 1, Workers = 2, Loading = 4, Other = 8, All = 0xFF };
  }

  namespace FrameFlags
  {
    enum : std::uint16_t { None = 0, Straddle = 1, GpuPending = 2, Hitch = 4, LostScopes = 8, Truncated = 16, DeepData = 32 };
  }

  namespace ScopeFlags
  {
    enum : std::uint8_t { None = 0, Straddle = 1, Deep = 2, ListSection = 4 };
  }

  namespace GpuPassFlags
  {
    enum : std::uint8_t { None = 0, NoGpuTiming = 1, ViewScope = 2 };
  }

  struct PacketHeader
  {
    std::uint8_t type = 0;
    std::uint8_t version = PacketVersion;
    std::uint16_t flags = 0;
    std::uint32_t payloadSize = 0;
  };

  struct Uuid
  {
    std::uint64_t low = 0;
    std::uint64_t high = 0;

    bool operator==(const Uuid&) const = default;
  };

  // ---- producer -> viewer ----

  struct Hello
  {
    std::uint32_t processId = 0;
    std::string appName;
    std::string platform;
    std::uint64_t qpcFrequency = 0;
    double frameBudgetMs = 16.67;
    float discardThresholdMs = 0.1f;
    std::uint64_t firstFrameIndex = 0;
    std::uint8_t gpuCount = 1;
    Detail detail = Detail::Frame;
    /// Optional trailing field: what produced the stream and its version, e.g. "PlasmaProfilerSdk 0.2.0". Empty when
    /// the producer did not send it. Older readers skip the extensions.
    std::string producer;
    std::optional<std::uint64_t> capabilities; // absent = legacy, zero = explicitly none
  };

  struct StringEntry
  {
    std::uint32_t id = 0;
    std::string text;
  };

  struct ThreadEntry
  {
    std::uint64_t threadId = 0;
    std::uint32_t nameId = 0;
    ThreadKind kind = ThreadKind::Other;
    bool alive = true;
  };

  struct Frame
  {
    std::uint64_t frameIndex = 0;
    std::uint64_t beginUs = 0;
    std::uint32_t cpuUs = 0;
    std::uint32_t gpuUs = 0;
    std::uint32_t waitUs = 0;
    std::uint16_t flags = 0; // FrameFlags, carried in the packet header
  };

  struct Scope
  {
    std::uint32_t nameId = 0;
    std::uint32_t beginDeltaUs = 0;
    std::uint32_t durationUs = 0;
    std::uint8_t depth = 0;
    std::uint8_t flags = 0;    // ScopeFlags
    std::uint32_t objectId = 0; // only on the wire with ScopeFlags::Deep
  };

  struct ScopesPacket
  {
    std::uint64_t frameIndex = 0;
    std::uint64_t threadId = 0;
    std::vector<Scope> scopes;
  };

  struct GpuPass
  {
    std::uint32_t nameId = 0;
    std::uint16_t occurrence = 0;
    GpuQueue queue = GpuQueue::Graphics;
    std::uint32_t beginDeltaUs = 0;
    std::uint32_t durationUs = 0;
    std::uint32_t cpuRecordUs = 0;
    std::uint32_t draws = 0;
    std::uint32_t dispatches = 0;
    std::uint32_t barriers = 0;
    std::uint8_t flags = 0; // GpuPassFlags
  };

  struct GpuPacket
  {
    std::uint64_t frameIndex = 0;
    std::uint8_t gpuIndex = 0;
    std::vector<GpuPass> passes;
  };

  struct CounterValue
  {
    std::uint32_t counterId = 0;
    double value = 0.0;
  };

  struct CountersPacket
  {
    std::uint64_t frameIndex = 0;
    std::vector<CounterValue> values;
  };

  struct AllocatorSample
  {
    std::uint32_t nameId = 0;
    std::uint32_t parentNameId = 0;
    std::uint64_t liveBytes = 0;
    std::uint64_t peakBytes = 0;
    std::uint64_t allocs = 0;
    std::uint64_t frees = 0;
    std::uint64_t liveAllocations = 0;
    std::uint32_t allocatorId = 0;
    std::uint32_t parentAllocatorId = 0;
  };

  struct GpuMemorySample
  {
    std::uint32_t categoryId = 0;
    std::uint64_t bytes = 0;
  };

  constexpr std::uint16_t MemoryHasDetail = 0x4000;
  struct MemorySite
  {
    std::uint64_t key;
    std::uint32_t function, file, line;
  };
  struct AllocationGroup
  {
    std::uint32_t allocator, stack;
    std::string name;
    std::uint64_t bytes, count, acquired, released;
  };
  struct GpuAsset
  {
    std::uint32_t category;
    std::uint64_t backing, bytes, resource;
    std::uint32_t version, key, label, material, slot, format, width, height, streamedWidth, streamedHeight, firstMip, mipCount;
  };
  struct MemoryDetail
  {
    std::uint32_t epoch = 0, dropped = 0, stackPeriod = 0;
    std::vector<std::vector<MemorySite>> stacks;
    std::vector<AllocationGroup> groups;
    std::vector<GpuAsset> assets;
  };
  struct MemoryPacket
  {
    std::uint64_t timeUs = 0;
    std::uint64_t frameIndex = 0;
    std::uint32_t generation = 0;
    std::vector<AllocatorSample> allocators;
    std::vector<GpuMemorySample> gpu;
    MemoryDetail detail;
  };

  struct Marker
  {
    std::uint64_t frameIndex = 0;
    std::uint64_t timeUs = 0;
    MarkerCategory category = MarkerCategory::User;
    std::uint32_t textId = 0;
  };

  struct HitchCulprit
  {
    std::uint32_t nameId = 0;
    float ms = 0;
    float medianMs = 0;
  };

  struct Hitch
  {
    std::uint64_t frameIndex = 0;
    float frameMs = 0;
    std::array<HitchCulprit, 3> culprits = {};
    std::uint32_t stallStackId = 0;
  };

  struct StackEntry
  {
    std::uint32_t id = 0;
    std::vector<std::uint64_t> addresses;
  };

  struct Sample
  {
    std::uint32_t timeDeltaUs = 0;
    std::uint32_t activeScopeNameId = 0;
    std::uint32_t stackId = 0;
  };

  struct SamplesPacket
  {
    std::uint64_t frameIndex = 0;
    std::uint64_t threadId = 0;
    std::vector<Sample> samples;
  };

  struct Module
  {
    std::uint32_t nameId = 0;
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    Uuid pdbGuid;
    std::uint32_t pdbAge = 0;
    std::uint32_t pdbNameId = 0;
  };

  struct Symbol
  {
    std::uint64_t address = 0;
    std::uint32_t functionId = 0;
    std::uint32_t fileId = 0;
    std::uint32_t line = 0;
  };

  struct Object
  {
    std::uint32_t objectId = 0;
    std::uint32_t nameId = 0;
    Uuid guid;
  };

  struct LeakRow
  {
    LeakKind kind = LeakKind::Heap;
    std::uint32_t nameId = 0;
    std::uint32_t allocatorNameId = 0;
    std::uint32_t stackId = 0;
    std::vector<std::uint32_t> counts;
    std::vector<std::uint64_t> bytes;
    LeakVerdict verdict = LeakVerdict::Transient;
  };

  struct LeakReport
  {
    std::uint32_t sessionId = 0;
    std::uint32_t firstGeneration = 0;
    std::uint32_t lastGeneration = 0;
    std::uint8_t cycles = 0;
    std::vector<LeakRow> rows;
  };

  struct DeepStatus
  {
    bool scopes = false;
    std::uint32_t sampleRateHz = 0;
    std::uint32_t framesLeft = 0;
    float measuredCostMs = 0;
  };

  // ---- viewer -> producer ----

  struct Subscribe
  {
    Detail detail = Detail::Frame;
    std::uint8_t threadMask = ThreadMask::All;
    std::uint32_t maxKBPerFrame = 64;
    std::string counterFilter;
  };

  struct SetThreshold
  {
    float ms = 0.1f;
  };

  struct RequestRange
  {
    std::uint64_t firstFrame = 0;
    std::uint64_t lastFrame = 0;
  };

  struct Bookmark
  {
    std::string text;
    MarkerCategory category = MarkerCategory::User;
  };

  struct SetDeep
  {
    bool scopes = false;
    std::uint32_t sampleRateHz = 4000;
    std::uint8_t threadMask = ThreadMask::Main | ThreadMask::Workers;
    std::uint32_t frames = 0;
  };

  struct Resolve
  {
    std::vector<std::uint64_t> addresses;
  };

  struct ResolveObjects
  {
    std::vector<std::uint32_t> objectIds;
  };

  struct LeakMark
  {
    std::string label;
  };

  struct LeakCycle
  {
    LeakCycleAction action = LeakCycleAction::PlayStop;
    std::uint8_t cycles = 5;
    std::uint16_t settleFrames = 30;
    bool captureStacks = true;
    std::string custom;
  };
} // namespace pprf
