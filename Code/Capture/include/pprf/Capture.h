#pragma once

// In-memory model of one PPRF capture: everything a .plprof file or a live stream contains, indexed by frame.

#include <pprf/Codec.h>
#include <pprf/Groups.h>

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace pprf
{
  // Only the file envelope changes. All three store version 2 packets.
  enum class FileFormat { V2, V3, V3Zstd };

  struct FrameRecord
  {
    Frame frame;
    bool hasFramePacket = false; ///< false while only scopes, GPU passes or samples of this frame have arrived
    std::vector<ScopesPacket> threadScopes;
    std::vector<GpuPacket> gpu;
    std::vector<CounterValue> counters;
    std::vector<SamplesPacket> samples;
  };

  /// Collects decoded packets. Frames are kept sorted by frame index; a repeated Frame packet replaces the earlier one,
  /// repeated Strings, Threads, Modules, Symbols, Stacks and Objects entries update by id.
  class Capture : public Sink
  {
  public:
    /// Reads a .plprof file. On failure returns nothing and describes the problem in 'out_error'.
    static std::optional<Capture> Load(const std::filesystem::path& path, std::string* out_error = nullptr);

    /// Writes the .plprof header and Encode() to 'path'.
    bool Save(const std::filesystem::path& path, std::string* out_error = nullptr, FileFormat format = FileFormat::V2) const;

    /// Validate and rewrap the original packets, including unknown extensions, without re-encoding the model.
    static bool Repack(const std::filesystem::path& source, const std::filesystem::path& destination,
      FileFormat format, std::string* out_error = nullptr);

    /// Encodes the whole capture as a packet stream that starts with Hello.
    void Encode(std::vector<std::uint8_t>& out_packets) const;

    /// Decodes a stream chunk. A trailing partial packet is kept and completed by the next call.
    DecodeResult Feed(std::span<const std::uint8_t> bytes);
    bool HasPartialPacket() const { return !m_pending.empty() || m_discardRemaining != 0; }

    const Hello& GetHello() const { return m_hello; }
    bool HasHello() const { return m_hasHello; }
    bool HasGoodbye() const { return m_hasGoodbye; }

    /// Text of a string id; empty for id 0 and unknown ids.
    std::string_view GetString(std::uint32_t id) const;
    /// Id of a text, or 0 when the capture does not contain it.
    std::uint32_t FindString(std::string_view text) const;

    const std::vector<ThreadEntry>& GetThreads() const { return m_threads; }
    const ThreadEntry* FindThread(std::uint64_t threadId) const;
    /// Thread name, or "Thread <id>" when the producer never named it.
    std::string GetThreadName(std::uint64_t threadId) const;

    const std::vector<FrameRecord>& GetFrames() const { return m_frames; }
    const FrameRecord* FindFrame(std::uint64_t frameIndex) const;
    const std::vector<Group>& GetGroups() const { return m_groups; }
    std::uint64_t SkippedGroups() const { return m_skippedGroups; }
    std::optional<GroupSelection> groupSelection; // local file hint, never applied from live input
    std::array<std::optional<GroupSelection>, 8> groupViews{}; // last metric/row per visited slot

    const std::vector<Marker>& GetMarkers() const { return m_markers; }
    const std::vector<Hitch>& GetHitches() const { return m_hitches; }
    const std::vector<MemoryPacket>& GetMemory() const { return m_memory; }
    const std::vector<LeakReport>& GetLeakReports() const { return m_leakReports; }
    const std::vector<Module>& GetModules() const { return m_modules; }
    const DeepStatus& GetDeepStatus() const { return m_deepStatus; }
    const StackEntry* FindStack(std::uint32_t id) const;
    const Symbol* FindSymbol(std::uint64_t address) const;
    const Object* FindObject(std::uint32_t objectId) const;

    std::size_t GetStackCount() const { return m_stacks.size(); }
    std::size_t GetSymbolCount() const { return m_symbols.size(); }
    std::size_t GetObjectCount() const { return m_objects.size(); }

    /// Number of decoded packets per packet type value.
    const std::array<std::uint64_t, 256>& GetPacketCounts() const { return m_packetCounts; }

    // Sink
    void OnHello(const Hello& p) override;
    void OnGroup(std::span<const std::uint8_t> payload) override;
    void OnGoodbye() override;
    void OnStrings(std::span<const StringEntry> entries) override;
    void OnThreads(std::span<const ThreadEntry> entries) override;
    void OnFrame(const Frame& p) override;
    void OnScopes(const ScopesPacket& p) override;
    void OnGpu(const GpuPacket& p) override;
    void OnCounters(const CountersPacket& p) override;
    void OnMemory(const MemoryPacket& p) override;
    void OnMarker(const Marker& p) override;
    void OnHitch(const Hitch& p) override;
    void OnStacks(std::span<const StackEntry> entries) override;
    void OnSamples(const SamplesPacket& p) override;
    void OnModules(std::span<const Module> entries) override;
    void OnSymbols(std::span<const Symbol> entries) override;
    void OnObjects(std::span<const Object> entries) override;
    void OnLeakReport(const LeakReport& p) override;
    void OnDeepStatus(const DeepStatus& p) override;
    void OnUnknownPacket(const PacketHeader& header, std::span<const std::uint8_t> payload) override;

  private:
    FrameRecord& GetOrAddFrame(std::uint64_t frameIndex);
    void Count(PacketType type) { ++m_packetCounts[static_cast<std::uint8_t>(type)]; }

    Hello m_hello;
    void EncodeGroups(Writer& writer) const;
    bool ReadGroup(std::span<const std::uint8_t> payload);
    std::vector<Group> m_groups;
    std::uint64_t m_skippedGroups = 0;
    bool m_hasHello = false;
    bool m_hasGoodbye = false;

    std::unordered_map<std::uint32_t, std::string> m_strings; // producer IDs can be sparse
    std::unordered_map<std::string, std::uint32_t> m_stringLookup;

    std::vector<ThreadEntry> m_threads;
    std::vector<FrameRecord> m_frames;
    std::unordered_map<std::uint64_t, std::size_t> m_frameLookup;

    std::vector<Marker> m_markers;
    std::vector<Hitch> m_hitches;
    std::vector<MemoryPacket> m_memory;
    std::vector<LeakReport> m_leakReports;
    std::vector<Module> m_modules;
    DeepStatus m_deepStatus;
    bool m_hasDeepStatus = false;

    std::unordered_map<std::uint32_t, StackEntry> m_stacks;
    std::unordered_map<std::uint64_t, Symbol> m_symbols;
    std::unordered_map<std::uint32_t, Object> m_objects;

    std::array<std::uint64_t, 256> m_packetCounts = {};
    std::vector<std::uint8_t> m_pending; // partial packet carried over between Feed calls
    std::size_t m_discardRemaining = 0;
  };
} // namespace pprf
