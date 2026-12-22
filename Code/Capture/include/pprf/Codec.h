#pragma once

// Encoding and decoding of PPRF packet streams (Spec/PPRF.md).

#include <pprf/Packets.h>

#include <cstddef>
#include <span>
#include <string_view>

namespace pprf
{
  /// Appends packets to a byte vector.
  class Writer
  {
  public:
    explicit Writer(std::vector<std::uint8_t>& buffer);

    void BeginPacket(PacketType type, std::uint16_t flags = 0);
    /// Patches the payload size of the packet started by BeginPacket.
    void EndPacket();

    void U8(std::uint8_t v);
    void U16(std::uint16_t v);
    void U32(std::uint32_t v);
    void U64(std::uint64_t v);
    void F32(float v);
    void F64(double v);
    void Var(std::uint64_t v);
    void String(std::string_view s);
    void WriteUuid(const Uuid& g);
    void Bytes(std::span<const std::uint8_t> bytes);

    // One whole packet per call.
    void Write(const Hello& p);
    void Write(std::span<const StringEntry> entries);
    void Write(std::span<const ThreadEntry> entries);
    void Write(const Frame& p);
    void Write(const ScopesPacket& p);
    void Write(const GpuPacket& p);
    void Write(const CountersPacket& p);
    void Write(const MemoryPacket& p);
    void Write(const Marker& p);
    void Write(const Hitch& p);
    void Write(std::span<const StackEntry> entries);
    void Write(const SamplesPacket& p);
    void Write(std::span<const Module> entries);
    void Write(std::span<const Symbol> entries);
    void Write(std::span<const Object> entries);
    void Write(const LeakReport& p);
    void Write(const DeepStatus& p);
    void Write(const Subscribe& p);
    void Write(const SetThreshold& p);
    void Write(const RequestRange& p);
    void Write(const Bookmark& p);
    void Write(const SetDeep& p);
    void Write(const Resolve& p);
    void Write(const ResolveObjects& p);
    void Write(const LeakMark& p);
    void Write(const LeakCycle& p);
    void WriteGoodbye();
    void WriteUnsubscribe();

  private:
    std::vector<std::uint8_t>& m_buffer;
    std::size_t m_packetStart = static_cast<std::size_t>(-1);
  };

  /// Receives decoded packets. Every handler ignores the packet by default.
  class Sink
  {
  public:
    virtual ~Sink() = default;

    virtual void OnHello(const Hello&) {}
    virtual void OnGroup(std::span<const std::uint8_t> /*payload*/) {}
    virtual void OnGoodbye() {}
    virtual void OnStrings(std::span<const StringEntry>) {}
    virtual void OnThreads(std::span<const ThreadEntry>) {}
    virtual void OnFrame(const Frame&) {}
    virtual void OnScopes(const ScopesPacket&) {}
    virtual void OnGpu(const GpuPacket&) {}
    virtual void OnCounters(const CountersPacket&) {}
    virtual void OnMemory(const MemoryPacket&) {}
    virtual void OnMarker(const Marker&) {}
    virtual void OnHitch(const Hitch&) {}
    virtual void OnStacks(std::span<const StackEntry>) {}
    virtual void OnSamples(const SamplesPacket&) {}
    virtual void OnModules(std::span<const Module>) {}
    virtual void OnSymbols(std::span<const Symbol>) {}
    virtual void OnObjects(std::span<const Object>) {}
    virtual void OnLeakReport(const LeakReport&) {}
    virtual void OnDeepStatus(const DeepStatus&) {}
    virtual void OnSubscribe(const Subscribe&) {}
    virtual void OnUnsubscribe() {}
    virtual void OnSetThreshold(const SetThreshold&) {}
    virtual void OnRequestRange(const RequestRange&) {}
    virtual void OnBookmark(const Bookmark&) {}
    virtual void OnSetDeep(const SetDeep&) {}
    virtual void OnResolve(const Resolve&) {}
    virtual void OnResolveObjects(const ResolveObjects&) {}
    virtual void OnLeakMark(const LeakMark&) {}
    virtual void OnLeakCycle(const LeakCycle&) {}
    virtual void OnUnknownPacket(const PacketHeader&, std::span<const std::uint8_t> /*payload*/) {}
  };

  enum class DecodeError
  {
    None,
    WrongVersion, ///< a packet header carries a version other than PacketVersion
    Malformed,    ///< a payload is shorter than its fields or has an impossible element count
  };

  struct DecodeResult
  {
    DecodeError error = DecodeError::None;
    std::size_t consumed = 0; ///< bytes of complete packets decoded; a trailing partial packet is not consumed

    bool Ok() const { return error == DecodeError::None; }
  };

  /// Decodes every complete packet in 'bytes' into 'sink' and stops at the first error.
  DecodeResult Decode(std::span<const std::uint8_t> bytes, Sink& sink);

  /// Stream variant. Drain oversized optional packets without retaining their
  /// body. Carry discardRemaining across reads and require zero at file EOF.
  DecodeResult DecodeChunk(std::span<const std::uint8_t> bytes, Sink& sink, std::size_t& discardRemaining);

  /// Reads a packet header; false when fewer than HeaderSize bytes are given.
  bool ReadHeader(std::span<const std::uint8_t> bytes, PacketHeader& out);

  const char* ToString(PacketType type);
  const char* ToString(ThreadKind kind);
  const char* ToString(MarkerCategory category);
  const char* ToString(GpuQueue queue);
  const char* ToString(LeakVerdict verdict);
} // namespace pprf
