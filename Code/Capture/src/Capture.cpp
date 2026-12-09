#include <pprf/Capture.h>

#include <algorithm>
#include <fstream>
#include <iterator>

namespace pprf
{
  namespace
  {
    template <typename Key, typename Value>
    std::vector<Value> SortedValues(const std::unordered_map<Key, Value>& map)
    {
      std::vector<std::pair<Key, const Value*>> keyed;
      keyed.reserve(map.size());
      for (const auto& [key, value] : map)
        keyed.emplace_back(key, &value);

      std::sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

      std::vector<Value> values;
      values.reserve(keyed.size());
      for (const auto& [key, value] : keyed)
        values.push_back(*value);
      return values;
    }

    void SetError(std::string* out_error, std::string text)
    {
      if (out_error)
        *out_error = std::move(text);
    }
  } // namespace

  std::optional<Capture> Capture::Load(const std::filesystem::path& path, std::string* out_error)
  {
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
      SetError(out_error, "cannot open '" + path.string() + "'");
      return std::nullopt;
    }

    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    if (bytes.size() < 8)
    {
      SetError(out_error, "'" + path.string() + "' is too short to be a .plprof file");
      return std::nullopt;
    }

    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    for (int i = 0; i < 4; ++i)
    {
      magic |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
      version |= static_cast<std::uint32_t>(bytes[4 + i]) << (8 * i);
    }

    if (magic != FileMagic)
    {
      SetError(out_error, "'" + path.string() + "' is not a .plprof file");
      return std::nullopt;
    }

    if (version != PacketVersion)
    {
      SetError(out_error, "'" + path.string() + "' has version " + std::to_string(version) + ", this build reads version " + std::to_string(PacketVersion));
      return std::nullopt;
    }

    Capture capture;
    const std::span<const std::uint8_t> packets(bytes.data() + 8, bytes.size() - 8);
    const DecodeResult result = Decode(packets, capture);

    if (result.error == DecodeError::WrongVersion)
    {
      SetError(out_error, "a packet at byte " + std::to_string(8 + result.consumed) + " has the wrong version");
      return std::nullopt;
    }

    if (result.error == DecodeError::Malformed)
    {
      SetError(out_error, "the packet at byte " + std::to_string(8 + result.consumed) + " is malformed");
      return std::nullopt;
    }

    if (result.consumed != packets.size())
    {
      SetError(out_error, "the file ends inside a packet (" + std::to_string(packets.size() - result.consumed) + " trailing bytes)");
      return std::nullopt;
    }

    if (!capture.HasHello())
    {
      SetError(out_error, "the capture has no Hello packet");
      return std::nullopt;
    }

    return capture;
  }

  bool Capture::Save(const std::filesystem::path& path, std::string* out_error) const
  {
    std::vector<std::uint8_t> bytes;
    for (int i = 0; i < 4; ++i)
      bytes.push_back(static_cast<std::uint8_t>(FileMagic >> (8 * i)));
    for (int i = 0; i < 4; ++i)
      bytes.push_back(static_cast<std::uint8_t>(std::uint32_t(PacketVersion) >> (8 * i)));

    Encode(bytes);

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
    {
      SetError(out_error, "cannot open '" + path.string() + "' for writing");
      return false;
    }

    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!file)
    {
      SetError(out_error, "cannot write '" + path.string() + "'");
      return false;
    }

    return true;
  }

  void Capture::Encode(std::vector<std::uint8_t>& out_packets) const
  {
    Writer writer(out_packets);

    Hello hello = m_hello;
    if (!m_frames.empty())
      hello.firstFrameIndex = m_frames.front().frame.frameIndex;
    writer.Write(hello);

    std::vector<StringEntry> strings;
    for (std::uint32_t id = 1; id < m_strings.size(); ++id)
    {
      if (!m_strings[id].empty())
        strings.push_back({id, m_strings[id]});
    }
    if (!strings.empty())
      writer.Write(std::span<const StringEntry>(strings));

    if (!m_threads.empty())
      writer.Write(std::span<const ThreadEntry>(m_threads));

    if (!m_modules.empty())
      writer.Write(std::span<const Module>(m_modules));

    if (!m_stacks.empty())
    {
      const std::vector<StackEntry> stacks = SortedValues(m_stacks);
      writer.Write(std::span<const StackEntry>(stacks));
    }

    if (!m_symbols.empty())
    {
      const std::vector<Symbol> symbols = SortedValues(m_symbols);
      writer.Write(std::span<const Symbol>(symbols));
    }

    if (!m_objects.empty())
    {
      const std::vector<Object> objects = SortedValues(m_objects);
      writer.Write(std::span<const Object>(objects));
    }

    for (const FrameRecord& f : m_frames)
    {
      if (f.hasFramePacket)
        writer.Write(f.frame);

      for (const ScopesPacket& p : f.threadScopes)
        writer.Write(p);

      for (const GpuPacket& p : f.gpu)
        writer.Write(p);

      if (!f.counters.empty())
      {
        CountersPacket counters;
        counters.frameIndex = f.frame.frameIndex;
        counters.values = f.counters;
        writer.Write(counters);
      }

      for (const SamplesPacket& p : f.samples)
        writer.Write(p);
    }

    for (const Marker& m : m_markers)
      writer.Write(m);

    for (const Hitch& h : m_hitches)
      writer.Write(h);

    for (const MemoryPacket& m : m_memory)
      writer.Write(m);

    for (const LeakReport& r : m_leakReports)
      writer.Write(r);

    if (m_hasDeepStatus)
      writer.Write(m_deepStatus);

    if (m_hasGoodbye)
      writer.WriteGoodbye();
  }

  DecodeResult Capture::Feed(std::span<const std::uint8_t> bytes)
  {
    if (m_pending.empty())
    {
      DecodeResult result = Decode(bytes, *this);
      if (result.Ok())
        m_pending.assign(bytes.begin() + result.consumed, bytes.end());
      return result;
    }

    m_pending.insert(m_pending.end(), bytes.begin(), bytes.end());

    DecodeResult result = Decode(m_pending, *this);
    if (result.Ok())
      m_pending.erase(m_pending.begin(), m_pending.begin() + result.consumed);
    return result;
  }

  std::string_view Capture::GetString(std::uint32_t id) const
  {
    return id < m_strings.size() ? std::string_view(m_strings[id]) : std::string_view();
  }

  std::uint32_t Capture::FindString(std::string_view text) const
  {
    const auto it = m_stringLookup.find(std::string(text));
    return it != m_stringLookup.end() ? it->second : 0;
  }

  const ThreadEntry* Capture::FindThread(std::uint64_t threadId) const
  {
    for (const ThreadEntry& t : m_threads)
    {
      if (t.threadId == threadId)
        return &t;
    }
    return nullptr;
  }

  std::string Capture::GetThreadName(std::uint64_t threadId) const
  {
    if (const ThreadEntry* t = FindThread(threadId); t != nullptr && !GetString(t->nameId).empty())
      return std::string(GetString(t->nameId));

    return "Thread " + std::to_string(threadId);
  }

  const FrameRecord* Capture::FindFrame(std::uint64_t frameIndex) const
  {
    const auto it = m_frameLookup.find(frameIndex);
    return it != m_frameLookup.end() ? &m_frames[it->second] : nullptr;
  }

  const StackEntry* Capture::FindStack(std::uint32_t id) const
  {
    const auto it = m_stacks.find(id);
    return it != m_stacks.end() ? &it->second : nullptr;
  }

  const Symbol* Capture::FindSymbol(std::uint64_t address) const
  {
    const auto it = m_symbols.find(address);
    return it != m_symbols.end() ? &it->second : nullptr;
  }

  const Object* Capture::FindObject(std::uint32_t objectId) const
  {
    const auto it = m_objects.find(objectId);
    return it != m_objects.end() ? &it->second : nullptr;
  }

  FrameRecord& Capture::GetOrAddFrame(std::uint64_t frameIndex)
  {
    if (const auto it = m_frameLookup.find(frameIndex); it != m_frameLookup.end())
      return m_frames[it->second];

    // frames nearly always arrive in order, so the common case appends
    if (m_frames.empty() || m_frames.back().frame.frameIndex < frameIndex)
    {
      m_frameLookup[frameIndex] = m_frames.size();
      FrameRecord& f = m_frames.emplace_back();
      f.frame.frameIndex = frameIndex;
      return f;
    }

    const auto pos = std::lower_bound(m_frames.begin(), m_frames.end(), frameIndex, [](const FrameRecord& f, std::uint64_t index) { return f.frame.frameIndex < index; });
    const std::size_t insertAt = static_cast<std::size_t>(pos - m_frames.begin());

    FrameRecord inserted;
    inserted.frame.frameIndex = frameIndex;
    m_frames.insert(pos, std::move(inserted));

    for (std::size_t i = insertAt; i < m_frames.size(); ++i)
      m_frameLookup[m_frames[i].frame.frameIndex] = i;

    return m_frames[insertAt];
  }

  void Capture::OnHello(const Hello& p)
  {
    Count(PacketType::Hello);
    m_hello = p;
    m_hasHello = true;
  }

  void Capture::OnGoodbye()
  {
    Count(PacketType::Goodbye);
    m_hasGoodbye = true;
  }

  void Capture::OnStrings(std::span<const StringEntry> entries)
  {
    Count(PacketType::Strings);

    for (const StringEntry& e : entries)
    {
      if (e.id == 0)
        continue;

      if (m_strings.size() <= e.id)
        m_strings.resize(static_cast<std::size_t>(e.id) + 1);

      m_strings[e.id] = e.text;
      m_stringLookup.emplace(e.text, e.id);
    }
  }

  void Capture::OnThreads(std::span<const ThreadEntry> entries)
  {
    Count(PacketType::Threads);

    for (const ThreadEntry& e : entries)
    {
      auto it = std::find_if(m_threads.begin(), m_threads.end(), [&](const ThreadEntry& t) { return t.threadId == e.threadId; });
      if (it != m_threads.end())
        *it = e;
      else
        m_threads.push_back(e);
    }
  }

  void Capture::OnFrame(const Frame& p)
  {
    Count(PacketType::Frame);

    FrameRecord& f = GetOrAddFrame(p.frameIndex);
    f.frame = p;
    f.hasFramePacket = true;
  }

  void Capture::OnScopes(const ScopesPacket& p)
  {
    Count(PacketType::Scopes);
    GetOrAddFrame(p.frameIndex).threadScopes.push_back(p);
  }

  void Capture::OnGpu(const GpuPacket& p)
  {
    Count(PacketType::Gpu);
    GetOrAddFrame(p.frameIndex).gpu.push_back(p);
  }

  void Capture::OnCounters(const CountersPacket& p)
  {
    Count(PacketType::Counters);

    std::vector<CounterValue>& counters = GetOrAddFrame(p.frameIndex).counters;
    for (const CounterValue& v : p.values)
    {
      auto it = std::find_if(counters.begin(), counters.end(), [&](const CounterValue& c) { return c.counterId == v.counterId; });
      if (it != counters.end())
        it->value = v.value;
      else
        counters.push_back(v);
    }
  }

  void Capture::OnMemory(const MemoryPacket& p)
  {
    Count(PacketType::Memory);
    m_memory.push_back(p);
  }

  void Capture::OnMarker(const Marker& p)
  {
    Count(PacketType::Marker);
    m_markers.push_back(p);
  }

  void Capture::OnHitch(const Hitch& p)
  {
    Count(PacketType::Hitch);
    m_hitches.push_back(p);
  }

  void Capture::OnStacks(std::span<const StackEntry> entries)
  {
    Count(PacketType::Stacks);
    for (const StackEntry& e : entries)
      m_stacks[e.id] = e;
  }

  void Capture::OnSamples(const SamplesPacket& p)
  {
    Count(PacketType::Samples);
    GetOrAddFrame(p.frameIndex).samples.push_back(p);
  }

  void Capture::OnModules(std::span<const Module> entries)
  {
    Count(PacketType::Modules);

    for (const Module& e : entries)
    {
      auto it = std::find_if(m_modules.begin(), m_modules.end(), [&](const Module& m) { return m.base == e.base; });
      if (it != m_modules.end())
        *it = e;
      else
        m_modules.push_back(e);
    }
  }

  void Capture::OnSymbols(std::span<const Symbol> entries)
  {
    Count(PacketType::Symbols);
    for (const Symbol& e : entries)
      m_symbols[e.address] = e;
  }

  void Capture::OnObjects(std::span<const Object> entries)
  {
    Count(PacketType::Objects);
    for (const Object& e : entries)
      m_objects[e.objectId] = e;
  }

  void Capture::OnLeakReport(const LeakReport& p)
  {
    Count(PacketType::LeakReport);
    m_leakReports.push_back(p);
  }

  void Capture::OnDeepStatus(const DeepStatus& p)
  {
    Count(PacketType::DeepStatus);
    m_deepStatus = p;
    m_hasDeepStatus = true;
  }

  void Capture::OnUnknownPacket(const PacketHeader& header, std::span<const std::uint8_t>)
  {
    ++m_packetCounts[header.type];
  }
} // namespace pprf
