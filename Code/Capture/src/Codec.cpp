#include <pprf/Codec.h>

#include <algorithm>
#include <cstring>

namespace pprf
{
  //////////////////////////////////////////////////////////////////////////
  // Writer

  Writer::Writer(std::vector<std::uint8_t>& buffer)
    : m_buffer(buffer)
  {
  }

  void Writer::BeginPacket(PacketType type, std::uint16_t flags)
  {
    m_packetStart = m_buffer.size();
    U8(static_cast<std::uint8_t>(type));
    U8(PacketVersion);
    U16(flags);
    U32(0);
  }

  void Writer::EndPacket()
  {
    const std::uint32_t payload = static_cast<std::uint32_t>(m_buffer.size() - m_packetStart - HeaderSize);
    std::uint8_t* size = m_buffer.data() + m_packetStart + 4;
    size[0] = static_cast<std::uint8_t>(payload);
    size[1] = static_cast<std::uint8_t>(payload >> 8);
    size[2] = static_cast<std::uint8_t>(payload >> 16);
    size[3] = static_cast<std::uint8_t>(payload >> 24);

    m_packetStart = static_cast<std::size_t>(-1);
  }

  void Writer::U8(std::uint8_t v)
  {
    m_buffer.push_back(v);
  }

  void Writer::U16(std::uint16_t v)
  {
    m_buffer.push_back(static_cast<std::uint8_t>(v));
    m_buffer.push_back(static_cast<std::uint8_t>(v >> 8));
  }

  void Writer::U32(std::uint32_t v)
  {
    for (int i = 0; i < 4; ++i)
      m_buffer.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
  }

  void Writer::U64(std::uint64_t v)
  {
    U32(static_cast<std::uint32_t>(v));
    U32(static_cast<std::uint32_t>(v >> 32));
  }

  void Writer::F32(float v)
  {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    U32(u);
  }

  void Writer::F64(double v)
  {
    std::uint64_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    U64(u);
  }

  void Writer::Var(std::uint64_t v)
  {
    while (v >= 0x80)
    {
      m_buffer.push_back(static_cast<std::uint8_t>(v | 0x80));
      v >>= 7;
    }
    m_buffer.push_back(static_cast<std::uint8_t>(v));
  }

  void Writer::String(std::string_view s)
  {
    Var(s.size());
    m_buffer.insert(m_buffer.end(), s.begin(), s.end());
  }

  void Writer::WriteUuid(const Uuid& g)
  {
    U64(g.low);
    U64(g.high);
  }

  void Writer::Bytes(std::span<const std::uint8_t> bytes)
  {
    m_buffer.insert(m_buffer.end(), bytes.begin(), bytes.end());
  }

  void Writer::Write(const Hello& p)
  {
    BeginPacket(PacketType::Hello, p.capabilities ? HelloHasCapabilities : 0);
    Var(p.processId);
    String(p.appName);
    String(p.platform);
    Var(p.qpcFrequency);
    F64(p.frameBudgetMs);
    F32(p.discardThresholdMs);
    Var(p.firstFrameIndex);
    U8(p.gpuCount);
    U8(static_cast<std::uint8_t>(p.detail));
    if (!p.producer.empty() || p.capabilities)
      String(p.producer);
    if (p.capabilities)
      U64(*p.capabilities);
    EndPacket();
  }

  void Writer::Write(std::span<const StringEntry> entries)
  {
    BeginPacket(PacketType::Strings);
    Var(entries.size());
    for (const StringEntry& e : entries)
    {
      Var(e.id);
      String(e.text);
    }
    EndPacket();
  }

  void Writer::Write(std::span<const ThreadEntry> entries)
  {
    BeginPacket(PacketType::Threads);
    Var(entries.size());
    for (const ThreadEntry& e : entries)
    {
      Var(e.threadId);
      Var(e.nameId);
      U8(static_cast<std::uint8_t>(e.kind));
      U8(e.alive ? 1 : 0);
    }
    EndPacket();
  }

  void Writer::Write(const Frame& p)
  {
    BeginPacket(PacketType::Frame, p.flags);
    Var(p.frameIndex);
    Var(p.beginUs);
    Var(p.cpuUs);
    Var(p.gpuUs);
    Var(p.waitUs);
    EndPacket();
  }

  void Writer::Write(const ScopesPacket& p)
  {
    BeginPacket(PacketType::Scopes);
    Var(p.frameIndex);
    Var(p.threadId);
    Var(p.scopes.size());
    for (const Scope& s : p.scopes)
    {
      Var(s.nameId);
      Var(s.beginDeltaUs);
      Var(s.durationUs);
      U8(s.depth);
      U8(s.flags);

      if (s.flags & ScopeFlags::Deep)
        Var(s.objectId);
    }
    EndPacket();
  }

  void Writer::Write(const GpuPacket& p)
  {
    BeginPacket(PacketType::Gpu);
    Var(p.frameIndex);
    U8(p.gpuIndex);
    Var(p.passes.size());
    for (const GpuPass& e : p.passes)
    {
      Var(e.nameId);
      Var(e.occurrence);
      U8(static_cast<std::uint8_t>(e.queue));
      Var(e.beginDeltaUs);
      Var(e.durationUs);
      Var(e.cpuRecordUs);
      Var(e.draws);
      Var(e.dispatches);
      Var(e.barriers);
      U8(e.flags);
    }
    EndPacket();
  }

  void Writer::Write(const CountersPacket& p)
  {
    BeginPacket(PacketType::Counters);
    Var(p.frameIndex);
    Var(p.values.size());
    for (const CounterValue& e : p.values)
    {
      Var(e.counterId);
      F64(e.value);
    }
    EndPacket();
  }

  void Writer::Write(const MemoryPacket& p)
  {
    BeginPacket(PacketType::Memory, p.detail.epoch ? MemoryHasDetail : 0);
    Var(p.timeUs);
    Var(p.frameIndex);
    Var(p.generation);
    Var(p.allocators.size());
    for (const AllocatorSample& e : p.allocators)
    {
      Var(e.nameId);
      Var(e.parentNameId);
      Var(e.liveBytes);
      Var(e.peakBytes);
      Var(e.allocs);
      Var(e.frees);
      Var(e.liveAllocations);
      Var(e.allocatorId);
      Var(e.parentAllocatorId);
    }

    Var(p.gpu.size());
    for (const GpuMemorySample& e : p.gpu)
    {
      Var(e.categoryId);
      Var(e.bytes);
    }
    const auto& d = p.detail;
    if (d.epoch)
    {
      U8(1);
      Var(d.epoch); Var(d.dropped); Var(d.stackPeriod);
      Var(d.stacks.size());
      for (const auto& stack : d.stacks)
      {
        Var(stack.size());
        for (const auto& f : stack)
        {
          Var(f.key); Var(f.function); Var(f.file); Var(f.line);
        }
      }
      Var(d.groups.size());
      for (const auto& a : d.groups)
      {
        Var(a.allocator); Var(a.stack); String(a.name);
        Var(a.bytes); Var(a.count); Var(a.acquired); Var(a.released);
      }
      Var(d.assets.size());
      for (const auto& a : d.assets)
      {
        Var(a.category); Var(a.backing); Var(a.bytes); Var(a.resource);
        Var(a.version); Var(a.key); Var(a.label); Var(a.material); Var(a.slot); Var(a.format);
        Var(a.width); Var(a.height); Var(a.streamedWidth); Var(a.streamedHeight); Var(a.firstMip); Var(a.mipCount);
      }
    }
    EndPacket();
  }

  void Writer::Write(const Marker& p)
  {
    BeginPacket(PacketType::Marker);
    Var(p.frameIndex);
    Var(p.timeUs);
    U8(static_cast<std::uint8_t>(p.category));
    Var(p.textId);
    EndPacket();
  }

  void Writer::Write(const Hitch& p)
  {
    BeginPacket(PacketType::Hitch);
    Var(p.frameIndex);
    F32(p.frameMs);
    for (const HitchCulprit& c : p.culprits)
    {
      Var(c.nameId);
      F32(c.ms);
      F32(c.medianMs);
    }
    Var(p.stallStackId);
    EndPacket();
  }

  void Writer::Write(std::span<const StackEntry> entries)
  {
    BeginPacket(PacketType::Stacks);
    Var(entries.size());
    for (const StackEntry& e : entries)
    {
      Var(e.id);
      Var(e.addresses.size());
      for (std::uint64_t address : e.addresses)
        Var(address);
    }
    EndPacket();
  }

  void Writer::Write(const SamplesPacket& p)
  {
    BeginPacket(PacketType::Samples);
    Var(p.frameIndex);
    Var(p.threadId);
    Var(p.samples.size());
    for (const Sample& e : p.samples)
    {
      Var(e.timeDeltaUs);
      Var(e.activeScopeNameId);
      Var(e.stackId);
    }
    EndPacket();
  }

  void Writer::Write(std::span<const Module> entries)
  {
    BeginPacket(PacketType::Modules);
    Var(entries.size());
    for (const Module& e : entries)
    {
      Var(e.nameId);
      Var(e.base);
      Var(e.size);
      WriteUuid(e.pdbGuid);
      Var(e.pdbAge);
      Var(e.pdbNameId);
    }
    EndPacket();
  }

  void Writer::Write(std::span<const Symbol> entries)
  {
    BeginPacket(PacketType::Symbols);
    Var(entries.size());
    for (const Symbol& e : entries)
    {
      Var(e.address);
      Var(e.functionId);
      Var(e.fileId);
      Var(e.line);
    }
    EndPacket();
  }

  void Writer::Write(std::span<const Object> entries)
  {
    BeginPacket(PacketType::Objects);
    Var(entries.size());
    for (const Object& e : entries)
    {
      Var(e.objectId);
      Var(e.nameId);
      WriteUuid(e.guid);
    }
    EndPacket();
  }

  void Writer::Write(const LeakReport& p)
  {
    BeginPacket(PacketType::LeakReport);
    Var(p.sessionId);
    Var(p.firstGeneration);
    Var(p.lastGeneration);
    U8(p.cycles);
    Var(p.rows.size());
    for (const LeakRow& r : p.rows)
    {
      U8(static_cast<std::uint8_t>(r.kind));
      Var(r.nameId);
      Var(r.allocatorNameId);
      Var(r.stackId);

      Var(r.counts.size());
      for (std::uint32_t c : r.counts)
        Var(c);

      Var(r.bytes.size());
      for (std::uint64_t b : r.bytes)
        Var(b);

      U8(static_cast<std::uint8_t>(r.verdict));
    }
    EndPacket();
  }

  void Writer::Write(const DeepStatus& p)
  {
    BeginPacket(PacketType::DeepStatus);
    U8(p.scopes ? 1 : 0);
    Var(p.sampleRateHz);
    Var(p.framesLeft);
    F32(p.measuredCostMs);
    EndPacket();
  }

  void Writer::Write(const Subscribe& p)
  {
    BeginPacket(PacketType::Subscribe);
    U8(static_cast<std::uint8_t>(p.detail));
    U8(p.threadMask);
    Var(p.maxKBPerFrame);
    String(p.counterFilter);
    EndPacket();
  }

  void Writer::Write(const SetThreshold& p)
  {
    BeginPacket(PacketType::SetThreshold);
    F32(p.ms);
    EndPacket();
  }

  void Writer::Write(const RequestRange& p)
  {
    BeginPacket(PacketType::RequestRange);
    Var(p.firstFrame);
    Var(p.lastFrame);
    EndPacket();
  }

  void Writer::Write(const Bookmark& p)
  {
    BeginPacket(PacketType::Bookmark);
    String(p.text);
    U8(static_cast<std::uint8_t>(p.category));
    EndPacket();
  }

  void Writer::Write(const SetDeep& p)
  {
    BeginPacket(PacketType::SetDeep);
    U8(p.scopes ? 1 : 0);
    Var(p.sampleRateHz);
    U8(p.threadMask);
    Var(p.frames);
    EndPacket();
  }

  void Writer::Write(const Resolve& p)
  {
    BeginPacket(PacketType::Resolve);
    Var(p.addresses.size());
    for (std::uint64_t a : p.addresses)
      Var(a);
    EndPacket();
  }

  void Writer::Write(const ResolveObjects& p)
  {
    BeginPacket(PacketType::ResolveObjects);
    Var(p.objectIds.size());
    for (std::uint32_t id : p.objectIds)
      Var(id);
    EndPacket();
  }

  void Writer::Write(const LeakMark& p)
  {
    BeginPacket(PacketType::LeakMark);
    String(p.label);
    EndPacket();
  }

  void Writer::Write(const LeakCycle& p)
  {
    BeginPacket(PacketType::LeakCycle);
    U8(static_cast<std::uint8_t>(p.action));
    U8(p.cycles);
    Var(p.settleFrames);
    U8(p.captureStacks ? 1 : 0);
    String(p.custom);
    EndPacket();
  }

  void Writer::WriteGoodbye()
  {
    BeginPacket(PacketType::Goodbye);
    EndPacket();
  }

  void Writer::WriteUnsubscribe()
  {
    BeginPacket(PacketType::Unsubscribe);
    EndPacket();
  }

  //////////////////////////////////////////////////////////////////////////
  // Decoding

  namespace
  {
    /// Bounds-checked payload reader. A read past the end sets 'error' and returns zero.
    struct Reader
    {
      const std::uint8_t* cur = nullptr;
      const std::uint8_t* end = nullptr;
      bool error = false;

      std::size_t Remaining() const { return static_cast<std::size_t>(end - cur); }

      bool Need(std::size_t bytes)
      {
        if (error || Remaining() < bytes)
        {
          error = true;
          return false;
        }
        return true;
      }

      std::uint8_t U8()
      {
        if (!Need(1))
          return 0;
        return *cur++;
      }

      std::uint32_t U32()
      {
        if (!Need(4))
          return 0;
        const std::uint32_t v = static_cast<std::uint32_t>(cur[0]) | (static_cast<std::uint32_t>(cur[1]) << 8) | (static_cast<std::uint32_t>(cur[2]) << 16) | (static_cast<std::uint32_t>(cur[3]) << 24);
        cur += 4;
        return v;
      }

      std::uint64_t U64()
      {
        const std::uint64_t low = U32();
        const std::uint64_t high = U32();
        return low | (high << 32);
      }

      float F32()
      {
        const std::uint32_t u = U32();
        float f = 0;
        std::memcpy(&f, &u, sizeof(f));
        return f;
      }

      double F64()
      {
        const std::uint64_t u = U64();
        double f = 0;
        std::memcpy(&f, &u, sizeof(f));
        return f;
      }

      std::uint64_t Var()
      {
        std::uint64_t v = 0;
        for (unsigned shift = 0; shift < 64; shift += 7)
        {
          if (!Need(1))
            return 0;

          const std::uint8_t b = *cur++;
          v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
          if ((b & 0x80) == 0)
            return v;
        }

        error = true;
        return 0;
      }

      std::uint32_t Var32()
      {
        const std::uint64_t v = Var();
        if (v > 0xFFFFFFFFu)
        {
          error = true;
          return 0;
        }
        return static_cast<std::uint32_t>(v);
      }

      /// Reads an element count and rejects counts that cannot fit into the rest of the payload.
      std::size_t Count(std::size_t minRecordBytes)
      {
        const std::uint64_t v = Var();
        if (v > Remaining() / std::max<std::size_t>(1, minRecordBytes))
        {
          error = true;
          return 0;
        }
        return static_cast<std::size_t>(v);
      }

      void ReadString(std::string& out)
      {
        const std::size_t len = Count(1);
        if (error)
          return;

        out.assign(reinterpret_cast<const char*>(cur), len);
        cur += len;
      }

      Uuid ReadUuid()
      {
        Uuid g;
        g.low = U64();
        g.high = U64();
        return g;
      }
    };

    bool DecodePayload(const PacketHeader& header, std::span<const std::uint8_t> payload, Sink& sink)
    {
      Reader r;
      r.cur = payload.data();
      r.end = payload.data() + payload.size();

      switch (static_cast<PacketType>(header.type))
      {
        case PacketType::Hello:
        {
          Hello p;
          p.processId = r.Var32();
          r.ReadString(p.appName);
          r.ReadString(p.platform);
          p.qpcFrequency = r.Var();
          p.frameBudgetMs = r.F64();
          p.discardThresholdMs = r.F32();
          p.firstFrameIndex = r.Var();
          p.gpuCount = r.U8();
          p.detail = static_cast<Detail>(r.U8());
          if (!r.error && r.Remaining() > 0)
            r.ReadString(p.producer);
          if (header.flags & HelloHasCapabilities)
            p.capabilities = r.U64();
          if (r.error)
            return false;
          sink.OnHello(p);
          return true;
        }

        case PacketType::Group:
          // Only the outer framing is mandatory. An unsupported optional
          // schema or invalid body must never fail the following frame.
          if (!header.flags)
            sink.OnGroup(payload);
          return true;

        case PacketType::Goodbye:
          sink.OnGoodbye();
          return true;

        case PacketType::Strings:
        {
          std::vector<StringEntry> entries(r.Count(2));
          for (StringEntry& e : entries)
          {
            e.id = r.Var32();
            r.ReadString(e.text);
          }
          if (r.error)
            return false;
          sink.OnStrings(entries);
          return true;
        }

        case PacketType::Threads:
        {
          std::vector<ThreadEntry> entries(r.Count(4));
          for (ThreadEntry& e : entries)
          {
            e.threadId = r.Var();
            e.nameId = r.Var32();
            e.kind = static_cast<ThreadKind>(r.U8());
            e.alive = r.U8() != 0;
          }
          if (r.error)
            return false;
          sink.OnThreads(entries);
          return true;
        }

        case PacketType::Frame:
        {
          Frame p;
          p.frameIndex = r.Var();
          p.beginUs = r.Var();
          p.cpuUs = r.Var32();
          p.gpuUs = r.Var32();
          p.waitUs = r.Var32();
          p.flags = header.flags;
          if (r.error)
            return false;
          sink.OnFrame(p);
          return true;
        }

        case PacketType::Scopes:
        {
          ScopesPacket p;
          p.frameIndex = r.Var();
          p.threadId = r.Var();
          p.scopes.resize(r.Count(5));
          for (Scope& s : p.scopes)
          {
            s.nameId = r.Var32();
            s.beginDeltaUs = r.Var32();
            s.durationUs = r.Var32();
            s.depth = r.U8();
            s.flags = r.U8();
            s.objectId = (s.flags & ScopeFlags::Deep) ? r.Var32() : 0;
          }
          if (r.error)
            return false;
          sink.OnScopes(p);
          return true;
        }

        case PacketType::Gpu:
        {
          GpuPacket p;
          p.frameIndex = r.Var();
          p.gpuIndex = r.U8();
          p.passes.resize(r.Count(6));
          for (GpuPass& e : p.passes)
          {
            e.nameId = r.Var32();
            e.occurrence = static_cast<std::uint16_t>(r.Var32());
            e.queue = static_cast<GpuQueue>(r.U8());
            e.beginDeltaUs = r.Var32();
            e.durationUs = r.Var32();
            e.cpuRecordUs = r.Var32();
            e.draws = r.Var32();
            e.dispatches = r.Var32();
            e.barriers = r.Var32();
            e.flags = r.U8();
          }
          if (r.error)
            return false;
          sink.OnGpu(p);
          return true;
        }

        case PacketType::Counters:
        {
          CountersPacket p;
          p.frameIndex = r.Var();
          p.values.resize(r.Count(9));
          for (CounterValue& e : p.values)
          {
            e.counterId = r.Var32();
            e.value = r.F64();
          }
          if (r.error)
            return false;
          sink.OnCounters(p);
          return true;
        }

        case PacketType::Memory:
        {
          MemoryPacket p;
          p.timeUs = r.Var();
          p.frameIndex = r.Var();
          p.generation = r.Var32();
          p.allocators.resize(r.Count(9));
          for (AllocatorSample& e : p.allocators)
          {
            e.nameId = r.Var32();
            e.parentNameId = r.Var32();
            e.liveBytes = r.Var();
            e.peakBytes = r.Var();
            e.allocs = r.Var();
            e.frees = r.Var();
            e.liveAllocations = r.Var();
            e.allocatorId = r.Var32();
            e.parentAllocatorId = r.Var32();
          }

          p.gpu.resize(r.Count(2));
          for (GpuMemorySample& e : p.gpu)
          {
            e.categoryId = r.Var32();
            e.bytes = r.Var();
          }
          if (r.error)
            return false;
          if ((header.flags & MemoryHasDetail) != 0)
          {
            auto& d = p.detail;
            if (r.Remaining() > 131072 || r.U8() != 1) return false;
            d.epoch = r.Var32();
            d.dropped = r.Var32();
            d.stackPeriod = r.Var32();
            const auto stacks = r.Count(1);
            if (!d.epoch || stacks > 128) return false;
            d.stacks.resize(stacks);
            for (auto& stack : d.stacks)
            {
              const auto depth = r.Count(4);
              if (!depth || depth > 16) return false;
              stack.resize(depth);
              for (auto& f : stack)
              {
                f = {r.Var(), r.Var32(), r.Var32(), r.Var32()};
                if (!f.key) return false;
              }
            }
            const auto groups = r.Count(7);
            if (groups > 256) return false;
            d.groups.resize(groups);
            for (auto& a : d.groups)
            {
              a.allocator = r.Var32(); a.stack = r.Var32(); r.ReadString(a.name);
              if (!a.allocator || a.stack > stacks || a.name.size() > 96) return false;
              a.bytes = r.Var(); a.count = r.Var(); a.acquired = r.Var(); a.released = r.Var();
              if (a.released > a.acquired || a.acquired - a.released != a.bytes) return false;
            }
            const auto assets = r.Count(16);
            if (assets > 256) return false;
            d.assets.resize(assets);
            for (auto& a : d.assets)
            {
              a = {r.Var32(), r.Var(), r.Var(), r.Var(), r.Var32(), r.Var32(), r.Var32(), r.Var32(),
                r.Var32(), r.Var32(), r.Var32(), r.Var32(), r.Var32(), r.Var32(), r.Var32(), r.Var32()};
              if (!a.category || !a.backing || !a.resource) return false;
            }
            if (r.error || r.Remaining()) return false;
          }
          sink.OnMemory(p);
          return true;
        }

        case PacketType::Marker:
        {
          Marker p;
          p.frameIndex = r.Var();
          p.timeUs = r.Var();
          p.category = static_cast<MarkerCategory>(r.U8());
          p.textId = r.Var32();
          if (r.error)
            return false;
          sink.OnMarker(p);
          return true;
        }

        case PacketType::Hitch:
        {
          Hitch p;
          p.frameIndex = r.Var();
          p.frameMs = r.F32();
          for (HitchCulprit& c : p.culprits)
          {
            c.nameId = r.Var32();
            c.ms = r.F32();
            c.medianMs = r.F32();
          }
          p.stallStackId = r.Var32();
          if (r.error)
            return false;
          sink.OnHitch(p);
          return true;
        }

        case PacketType::Stacks:
        {
          std::vector<StackEntry> entries(r.Count(2));
          for (StackEntry& e : entries)
          {
            e.id = r.Var32();
            e.addresses.resize(r.Count(1));
            for (std::uint64_t& a : e.addresses)
              a = r.Var();
          }
          if (r.error)
            return false;
          sink.OnStacks(entries);
          return true;
        }

        case PacketType::Samples:
        {
          SamplesPacket p;
          p.frameIndex = r.Var();
          p.threadId = r.Var();
          p.samples.resize(r.Count(3));
          for (Sample& e : p.samples)
          {
            e.timeDeltaUs = r.Var32();
            e.activeScopeNameId = r.Var32();
            e.stackId = r.Var32();
          }
          if (r.error)
            return false;
          sink.OnSamples(p);
          return true;
        }

        case PacketType::Modules:
        {
          std::vector<Module> entries(r.Count(21));
          for (Module& e : entries)
          {
            e.nameId = r.Var32();
            e.base = r.Var();
            e.size = r.Var();
            e.pdbGuid = r.ReadUuid();
            e.pdbAge = r.Var32();
            e.pdbNameId = r.Var32();
          }
          if (r.error)
            return false;
          sink.OnModules(entries);
          return true;
        }

        case PacketType::Symbols:
        {
          std::vector<Symbol> entries(r.Count(4));
          for (Symbol& e : entries)
          {
            e.address = r.Var();
            e.functionId = r.Var32();
            e.fileId = r.Var32();
            e.line = r.Var32();
          }
          if (r.error)
            return false;
          sink.OnSymbols(entries);
          return true;
        }

        case PacketType::Objects:
        {
          std::vector<Object> entries(r.Count(18));
          for (Object& e : entries)
          {
            e.objectId = r.Var32();
            e.nameId = r.Var32();
            e.guid = r.ReadUuid();
          }
          if (r.error)
            return false;
          sink.OnObjects(entries);
          return true;
        }

        case PacketType::LeakReport:
        {
          LeakReport p;
          p.sessionId = r.Var32();
          p.firstGeneration = r.Var32();
          p.lastGeneration = r.Var32();
          p.cycles = r.U8();
          p.rows.resize(r.Count(7));
          for (LeakRow& row : p.rows)
          {
            row.kind = static_cast<LeakKind>(r.U8());
            row.nameId = r.Var32();
            row.allocatorNameId = r.Var32();
            row.stackId = r.Var32();

            row.counts.resize(r.Count(1));
            for (std::uint32_t& c : row.counts)
              c = r.Var32();

            row.bytes.resize(r.Count(1));
            for (std::uint64_t& b : row.bytes)
              b = r.Var();

            row.verdict = static_cast<LeakVerdict>(r.U8());
          }
          if (r.error)
            return false;
          sink.OnLeakReport(p);
          return true;
        }

        case PacketType::DeepStatus:
        {
          DeepStatus p;
          p.scopes = r.U8() != 0;
          p.sampleRateHz = r.Var32();
          p.framesLeft = r.Var32();
          p.measuredCostMs = r.F32();
          if (r.error)
            return false;
          sink.OnDeepStatus(p);
          return true;
        }

        case PacketType::Subscribe:
        {
          Subscribe p;
          p.detail = static_cast<Detail>(r.U8());
          p.threadMask = r.U8();
          p.maxKBPerFrame = r.Var32();
          r.ReadString(p.counterFilter);
          if (r.error)
            return false;
          sink.OnSubscribe(p);
          return true;
        }

        case PacketType::Unsubscribe:
          sink.OnUnsubscribe();
          return true;

        case PacketType::SetThreshold:
        {
          SetThreshold p;
          p.ms = r.F32();
          if (r.error)
            return false;
          sink.OnSetThreshold(p);
          return true;
        }

        case PacketType::RequestRange:
        {
          RequestRange p;
          p.firstFrame = r.Var();
          p.lastFrame = r.Var();
          if (r.error)
            return false;
          sink.OnRequestRange(p);
          return true;
        }

        case PacketType::Bookmark:
        {
          Bookmark p;
          r.ReadString(p.text);
          p.category = static_cast<MarkerCategory>(r.U8());
          if (r.error)
            return false;
          sink.OnBookmark(p);
          return true;
        }

        case PacketType::SetDeep:
        {
          SetDeep p;
          p.scopes = r.U8() != 0;
          p.sampleRateHz = r.Var32();
          p.threadMask = r.U8();
          p.frames = r.Var32();
          if (r.error)
            return false;
          sink.OnSetDeep(p);
          return true;
        }

        case PacketType::Resolve:
        {
          Resolve p;
          p.addresses.resize(r.Count(1));
          for (std::uint64_t& a : p.addresses)
            a = r.Var();
          if (r.error)
            return false;
          sink.OnResolve(p);
          return true;
        }

        case PacketType::ResolveObjects:
        {
          ResolveObjects p;
          p.objectIds.resize(r.Count(1));
          for (std::uint32_t& id : p.objectIds)
            id = r.Var32();
          if (r.error)
            return false;
          sink.OnResolveObjects(p);
          return true;
        }

        case PacketType::LeakMark:
        {
          LeakMark p;
          r.ReadString(p.label);
          if (r.error)
            return false;
          sink.OnLeakMark(p);
          return true;
        }

        case PacketType::LeakCycle:
        {
          LeakCycle p;
          p.action = static_cast<LeakCycleAction>(r.U8());
          p.cycles = r.U8();
          p.settleFrames = static_cast<std::uint16_t>(r.Var32());
          p.captureStacks = r.U8() != 0;
          r.ReadString(p.custom);
          if (r.error)
            return false;
          sink.OnLeakCycle(p);
          return true;
        }

        default:
          sink.OnUnknownPacket(header, payload);
          return true;
      }
    }
  } // namespace

  bool ReadHeader(std::span<const std::uint8_t> bytes, PacketHeader& out)
  {
    if (bytes.size() < HeaderSize)
      return false;

    const std::uint8_t* p = bytes.data();
    out.type = p[0];
    out.version = p[1];
    out.flags = static_cast<std::uint16_t>(p[2] | (p[3] << 8));
    out.payloadSize = static_cast<std::uint32_t>(p[4]) | (static_cast<std::uint32_t>(p[5]) << 8) | (static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 24);
    return true;
  }

  DecodeResult Decode(std::span<const std::uint8_t> bytes, Sink& sink)
  {
    DecodeResult result;

    while (true)
    {
      const std::span<const std::uint8_t> rest = bytes.subspan(result.consumed);

      PacketHeader header;
      if (!ReadHeader(rest, header))
        return result; // partial header

      if (header.version != PacketVersion)
      {
        result.error = DecodeError::WrongVersion;
        return result;
      }

      if (rest.size() - HeaderSize < header.payloadSize)
        return result; // partial payload

      if (!DecodePayload(header, rest.subspan(HeaderSize, header.payloadSize), sink))
      {
        result.error = DecodeError::Malformed;
        return result;
      }

      result.consumed += static_cast<std::size_t>(HeaderSize) + header.payloadSize;
    }
  }

  DecodeResult DecodeChunk(std::span<const std::uint8_t> bytes, Sink& sink, std::size_t& discardRemaining)
  {
    const auto skip = std::min(discardRemaining, bytes.size());
    discardRemaining -= skip;
    auto result = Decode(bytes.subspan(skip), sink);
    result.consumed += skip;
    const auto tail = bytes.subspan(result.consumed);
    PacketHeader header;
    if (!result.Ok() || !ReadHeader(tail, header))
      return result;
    const auto type = static_cast<PacketType>(header.type);
    if ((type == PacketType::Group && header.payloadSize > 2061) ||
        (type > PacketType::Group && (type < PacketType::Subscribe || type > PacketType::LeakCycle) && header.payloadSize > 1024))
    {
      discardRemaining = header.payloadSize - (tail.size() - HeaderSize);
      result.consumed = bytes.size();
      if (type == PacketType::Group)
        sink.OnGroup({});
      else
        sink.OnUnknownPacket(header, {});
    }
    return result;
  }

  const char* ToString(PacketType type)
  {
    switch (type)
    {
      case PacketType::Hello: return "Hello";
      case PacketType::Group: return "Group";
      case PacketType::Goodbye: return "Goodbye";
      case PacketType::Strings: return "Strings";
      case PacketType::Threads: return "Threads";
      case PacketType::Frame: return "Frame";
      case PacketType::Scopes: return "Scopes";
      case PacketType::Gpu: return "Gpu";
      case PacketType::Counters: return "Counters";
      case PacketType::Memory: return "Memory";
      case PacketType::Marker: return "Marker";
      case PacketType::Hitch: return "Hitch";
      case PacketType::Stacks: return "Stacks";
      case PacketType::Samples: return "Samples";
      case PacketType::Modules: return "Modules";
      case PacketType::Symbols: return "Symbols";
      case PacketType::Objects: return "Objects";
      case PacketType::LeakReport: return "LeakReport";
      case PacketType::DeepStatus: return "DeepStatus";
      case PacketType::Subscribe: return "Subscribe";
      case PacketType::Unsubscribe: return "Unsubscribe";
      case PacketType::SetThreshold: return "SetThreshold";
      case PacketType::RequestRange: return "RequestRange";
      case PacketType::Bookmark: return "Bookmark";
      case PacketType::SetDeep: return "SetDeep";
      case PacketType::Resolve: return "Resolve";
      case PacketType::ResolveObjects: return "ResolveObjects";
      case PacketType::LeakMark: return "LeakMark";
      case PacketType::LeakCycle: return "LeakCycle";
      default: return "Unknown";
    }
  }

  const char* ToString(ThreadKind kind)
  {
    switch (kind)
    {
      case ThreadKind::Main: return "Main";
      case ThreadKind::Worker: return "Worker";
      case ThreadKind::Loading: return "Loading";
      case ThreadKind::Other: return "Other";
      case ThreadKind::Editor: return "Editor";
      case ThreadKind::Gpu: return "Gpu";
      default: return "Unknown";
    }
  }

  const char* ToString(MarkerCategory category)
  {
    switch (category)
    {
      case MarkerCategory::User: return "User";
      case MarkerCategory::Scene: return "Scene";
      case MarkerCategory::Play: return "Play";
      case MarkerCategory::Asset: return "Asset";
      case MarkerCategory::Shader: return "Shader";
      case MarkerCategory::HotReload: return "HotReload";
      case MarkerCategory::GC: return "GC";
      case MarkerCategory::Stream: return "Stream";
      case MarkerCategory::Leak: return "Leak";
      default: return "Unknown";
    }
  }

  const char* ToString(GpuQueue queue)
  {
    switch (queue)
    {
      case GpuQueue::Graphics: return "Graphics";
      case GpuQueue::Compute: return "Compute";
      case GpuQueue::Transfer: return "Copy";
      default: return "Unknown";
    }
  }

  const char* ToString(LeakVerdict verdict)
  {
    switch (verdict)
    {
      case LeakVerdict::Leak: return "Leak";
      case LeakVerdict::Cache: return "Cache";
      case LeakVerdict::Init: return "Init";
      case LeakVerdict::Transient: return "Transient";
      case LeakVerdict::Suppressed: return "Suppressed";
      default: return "Unknown";
    }
  }
} // namespace pprf
