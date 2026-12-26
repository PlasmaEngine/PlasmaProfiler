#include <Viewer/LiveClient.h>
#include <Viewer/Session.h>
#include <pprf/ScopeCalls.h>

#include <algorithm>
#include <charconv>
#include <cmath>

namespace ppv
{
  namespace
  {
    constexpr std::size_t kMedianSampleFrames = 240;
    constexpr std::size_t kMaxDerivedHitches = 500;
    constexpr double kLiveRecomputeSeconds = 1.0;

    /// What sent the stream, as far as Hello tells.
    struct Producer
    {
      bool sdk = false;    ///< the Plasma Profiler SDK
      int version[3] = {}; ///< the SDK's version; 0.0.0 for SDKs that predate the producer field
      std::string name;    ///< for messages, e.g. "the Plasma Profiler SDK 0.2.0"
    };

    Producer IdentifyProducer(const pprf::Hello& hello)
    {
      constexpr std::string_view kSdk = "PlasmaProfilerSdk ";
      Producer p;
      const std::string_view producer = hello.producer;
      if (producer.substr(0, kSdk.size()) == kSdk)
      {
        p.sdk = true;
        const char* cur = producer.data() + kSdk.size();
        const char* const end = producer.data() + producer.size();
        for (int& part : p.version)
        {
          cur = std::from_chars(cur, end, part).ptr;
          if (cur == end || *cur != '.')
            break;
          ++cur;
        }
        p.name = "the Plasma Profiler SDK " + std::string(producer.substr(kSdk.size()));
      }
      else if (producer.empty() && hello.qpcFrequency == 1'000'000 && hello.gpuCount == 0)
      {
        // SDKs before 0.2.0 named nobody, counted in microseconds and had no GPU support
        p.sdk = true;
        p.name = "a Plasma Profiler SDK older than 0.2.0";
      }
      return p;
    }

    bool AtLeast(const Producer& p, int major, int minor)
    {
      return p.version[0] > major || (p.version[0] == major && p.version[1] >= minor);
    }

    /// Forwards a decoded stream to the capture. While the capture is stopped, frame data is dropped and only the tables
    /// that later packets refer to (strings, threads, modules, symbols, stacks, objects) are kept.
    class StreamSink : public pprf::Sink
    {
    public:
      StreamSink(pprf::Capture& cap, bool keepFrames)
        : m_cap(cap)
        , m_keep(keepFrames)
      {
      }

      void OnHello(const pprf::Hello& p) override { m_cap.OnHello(p); }
      void OnGroup(std::span<const std::uint8_t> bytes) override
      {
        // Keep definitions even while stopped. Ignore file-only selection hints.
        if (!m_keep && (bytes.size() < 2 || bytes[1] != 1))
        {
          return;
        }
        if (bytes.size() >= 2 && (bytes[1] == 3 || bytes[1] == 4))
        {
          return;
        }
        m_cap.OnGroup(bytes);
      }
      void OnGoodbye() override { m_cap.OnGoodbye(); }
      void OnStrings(std::span<const pprf::StringEntry> e) override { m_cap.OnStrings(e); }
      void OnThreads(std::span<const pprf::ThreadEntry> e) override { m_cap.OnThreads(e); }
      void OnStacks(std::span<const pprf::StackEntry> e) override { m_cap.OnStacks(e); }
      void OnModules(std::span<const pprf::Module> e) override { m_cap.OnModules(e); }
      void OnSymbols(std::span<const pprf::Symbol> e) override { m_cap.OnSymbols(e); }
      void OnObjects(std::span<const pprf::Object> e) override { m_cap.OnObjects(e); }
      void OnDeepStatus(const pprf::DeepStatus& p) override { m_cap.OnDeepStatus(p); }
      void OnLeakReport(const pprf::LeakReport& p) override { m_cap.OnLeakReport(p); }

      void OnFrame(const pprf::Frame& p) override { if (m_keep) m_cap.OnFrame(p); }
      void OnScopes(const pprf::ScopesPacket& p) override { if (m_keep) m_cap.OnScopes(p); }
      void OnGpu(const pprf::GpuPacket& p) override { if (m_keep) m_cap.OnGpu(p); }
      void OnCounters(const pprf::CountersPacket& p) override { if (m_keep) m_cap.OnCounters(p); }
      void OnMemory(const pprf::MemoryPacket& p) override { if (m_keep) m_cap.OnMemory(p); }
      void OnMarker(const pprf::Marker& p) override { if (m_keep) m_cap.OnMarker(p); }
      void OnHitch(const pprf::Hitch& p) override { if (m_keep) m_cap.OnHitch(p); }
      void OnSamples(const pprf::SamplesPacket& p) override { if (m_keep) m_cap.OnSamples(p); }

    private:
      pprf::Capture& m_cap;
      bool m_keep;
    };

    double Percentile(const std::vector<double>& sorted, double p)
    {
      if (sorted.empty())
        return 0;
      const double pos = p * static_cast<double>(sorted.size() - 1);
      const std::size_t lo = static_cast<std::size_t>(pos);
      const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
      return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - static_cast<double>(lo));
    }
  } // namespace

  void ComputeSelfUs(const pprf::ScopesPacket& packet, std::vector<std::uint32_t>& out_selfUs, std::vector<std::int32_t>* out_parents)
  {
    const std::size_t n = packet.scopes.size();
    out_selfUs.resize(n);
    if (out_parents != nullptr)
      out_parents->resize(n);

    std::int32_t stack[256];
    int top = 0;
    for (std::size_t i = 0; i < n; ++i)
    {
      const pprf::Scope& s = packet.scopes[i];
      out_selfUs[i] = s.durationUs;

      while (top > 0 && packet.scopes[stack[top - 1]].depth >= s.depth)
        --top;

      const std::int32_t parent = top > 0 && packet.scopes[stack[top - 1]].depth + 1 == s.depth ? stack[top - 1] : -1;
      if (out_parents != nullptr)
        (*out_parents)[i] = parent;
      if (parent >= 0)
        out_selfUs[parent] = out_selfUs[parent] > s.durationUs ? out_selfUs[parent] - s.durationUs : 0;

      if (top < 256)
        stack[top++] = static_cast<std::int32_t>(i);
    }
  }

  Session::Session() = default;
  Session::~Session() = default;

  std::unique_ptr<Session> Session::Open(const std::filesystem::path& path, std::string* out_error)
  {
    std::optional<pprf::Capture> loaded = pprf::Capture::Load(path, out_error);
    if (!loaded)
      return nullptr;

    auto s = std::make_unique<Session>();
    s->cap = std::move(*loaded);
    s->path = path;
    const auto title = path.filename().u8string();
    s->title.assign(title.begin(), title.end());
    s->follow = false;
    if (s->cap.HasHello())
      s->detail = s->cap.GetHello().detail;

    std::error_code ec;
    s->m_keptBytes = std::filesystem::file_size(path, ec);
    s->SelectSlowest();
    if (const auto& hint = s->cap.groupSelection)
      s->Select(s->SlotOfFrame(hint->first), s->SlotOfFrame(hint->last));
    return s;
  }

  std::unique_ptr<Session> Session::Connect(const std::string& host, std::uint16_t port, std::function<void()> wake)
  {
    auto s = std::make_unique<Session>();
    s->title = host + ":" + std::to_string(port);
    s->capturing = true;
    s->follow = true;
    s->m_client = std::make_unique<LiveClient>(host, port, std::move(wake));
    return s;
  }

  bool Session::Pump()
  {
    if (!m_client)
      return false;

    bool changed = false;
    const std::size_t buffered = m_stream.size();
    if (m_client->Take(m_stream))
    {
      m_receivedBytes += m_stream.size() - buffered;
      StreamSink sink(cap, capturing);
      const pprf::DecodeResult result = pprf::DecodeChunk(m_stream, sink, m_discardRemaining);
      if (capturing)
        m_keptBytes += result.consumed;
      m_stream.erase(m_stream.begin(), m_stream.begin() + static_cast<std::ptrdiff_t>(result.consumed));

      if (!result.Ok() || m_stream.size() > 32u * 1024 * 1024)
      {
        m_liveError = result.error == pprf::DecodeError::WrongVersion ? "The application speaks a different PPRF version than this viewer." : "The stream from the application is damaged.";
        m_stream.clear();
        capturing = false;
        m_client.reset();
        return true;
      }

      if (result.consumed > 0)
      {
        ++version;
        changed = true;
        unsaved = true;
      }
    }

    if (!m_sawHello && cap.HasHello())
    {
      m_sawHello = true;
      if (!cap.GetHello().appName.empty())
        title = cap.GetHello().appName;
      detail = cap.GetHello().detail;
      changed = true;
    }

    const LiveClient::State state = m_client->GetState();
    if ((state == LiveClient::State::Closed || state == LiveClient::State::Failed) && capturing)
    {
      capturing = false;
      if (m_liveError.empty())
        m_liveError = m_client->GetError();
      changed = true;
    }

    if (changed && follow)
      SelectLatest();
    return changed;
  }

  LiveState Session::State() const
  {
    if (!m_client)
      return m_liveError.empty() ? LiveState::None : LiveState::Failed;
    switch (m_client->GetState())
    {
      case LiveClient::State::Connecting: return LiveState::Connecting;
      case LiveClient::State::Connected: return LiveState::Connected;
      case LiveClient::State::Failed: return LiveState::Failed;
      default: return LiveState::Closed;
    }
  }

  void Session::Send(const std::vector<std::uint8_t>& packets)
  {
    if (m_client)
      m_client->Send(packets.data(), packets.size());
  }

  void Session::StopCapture()
  {
    if (!m_client || !capturing)
      return;
    std::vector<std::uint8_t> buffer;
    pprf::Writer(buffer).WriteUnsubscribe();
    Send(buffer);
    capturing = false;
    m_resumeFollow = follow;
    follow = false;
  }

  void Session::StartCapture()
  {
    if (!m_client || capturing || State() != LiveState::Connected)
      return;
    std::vector<std::uint8_t> buffer;
    pprf::Subscribe subscribe;
    subscribe.detail = detail;
    pprf::Writer(buffer).Write(subscribe);
    Send(buffer);
    capturing = true;
    follow = m_resumeFollow;
  }

  void Session::Bookmark(const std::string& text)
  {
    std::vector<std::uint8_t> buffer;
    pprf::Bookmark bookmark;
    bookmark.text = text;
    pprf::Writer(buffer).Write(bookmark);
    Send(buffer);
  }

  void Session::LeakMark(const std::string& label)
  {
    std::vector<std::uint8_t> buffer;
    pprf::LeakMark mark;
    mark.label = label;
    pprf::Writer(buffer).Write(mark);
    Send(buffer);
  }

  void Session::LeakCycle(std::uint8_t cycles)
  {
    std::vector<std::uint8_t> buffer;
    pprf::LeakCycle cycle;
    cycle.cycles = cycles;
    pprf::Writer(buffer).Write(cycle);
    Send(buffer);
  }

  std::string Session::WhyUnsupported(LiveControl control) const
  {
    if (!m_client)
      return {};
    if (!cap.HasHello())
      return "Waiting for the application's Hello packet.";
    if (const auto mask = cap.GetHello().capabilities)
    {
      using enum pprf::PacketType;
      const auto has = [&](pprf::PacketType type) { return (*mask & Capability(type)) != 0; };
      switch (control)
      {
        case LiveControl::Capture:
          return has(Subscribe) && has(Unsubscribe) ? "" : "This application cannot stop and resume a live capture.";
        case LiveControl::Detail:
          return has(Subscribe) ? "" : "This application cannot change capture detail.";
        case LiveControl::DeepDetail:
          return has(Subscribe) && (has(DeepStatus) || has(Samples)) ? "" : "This application does not provide Deep data.";
        case LiveControl::Bookmark:
          return has(Bookmark) ? "" : "This application does not accept bookmarks.";
        case LiveControl::LeakMark:
          return has(LeakMark) ? "" : "This application does not accept leak marks.";
        case LiveControl::LeakCycle:
          return has(LeakCycle) && has(LeakReport) ? "" : "This application cannot run and report leak cycles.";
      }
    }
    const Producer producer = IdentifyProducer(cap.GetHello());
    if (!producer.sdk)
      return {};

    const auto& counts = cap.GetPacketCounts();
    switch (control)
    {
      case LiveControl::Capture:
        if (!AtLeast(producer, 0, 2))
          return "This application uses " + producer.name + ", which keeps sending after Stop capture. Update its SDK to stop it from here.";
        return {};
      case LiveControl::Detail:
        if (!AtLeast(producer, 0, 2))
          return "This application uses " + producer.name + ", which ignores the detail level and always sends every scope. Update its SDK to change it from here.";
        return {};
      case LiveControl::DeepDetail:
        if (counts[static_cast<std::uint8_t>(pprf::PacketType::DeepStatus)] == 0 && counts[static_cast<std::uint8_t>(pprf::PacketType::Samples)] == 0)
          return "This application uses " + producer.name + ", which has no Deep level yet. It sends the same as Full.";
        return {};
      case LiveControl::Bookmark:
        return {};
      case LiveControl::LeakMark:
      case LiveControl::LeakCycle:
        if (counts[static_cast<std::uint8_t>(pprf::PacketType::LeakReport)] == 0)
          return "This application uses " + producer.name + ", which does not track allocations yet, so it cannot mark them or run leak cycles.";
        return {};
    }
    return {};
  }

  void Session::SetDetail(pprf::Detail newDetail)
  {
    detail = newDetail;
    // a stopped capture stays stopped: the level is sent with the next Start capture
    if (!m_client || !capturing || State() != LiveState::Connected)
      return;
    std::vector<std::uint8_t> buffer;
    pprf::Subscribe subscribe;
    subscribe.detail = detail;
    pprf::Writer(buffer).Write(subscribe);
    Send(buffer);
  }

  std::uint64_t Session::FrameSpanUs(std::size_t slot) const
  {
    const auto& frames = Frames();
    if (slot + 1 < frames.size() && frames[slot + 1].frame.beginUs > frames[slot].frame.beginUs)
      return frames[slot + 1].frame.beginUs - frames[slot].frame.beginUs;
    return std::max<std::uint32_t>(frames[slot].frame.cpuUs, 1);
  }

  std::size_t Session::SlotOfFrame(std::uint64_t frameIndex) const
  {
    const pprf::FrameRecord* f = cap.FindFrame(frameIndex);
    return f == nullptr ? static_cast<std::size_t>(-1) : static_cast<std::size_t>(f - Frames().data());
  }

  std::uint64_t Session::MainThread() const
  {
    for (const pprf::ThreadEntry& t : cap.GetThreads())
    {
      if (t.kind == pprf::ThreadKind::Main)
        return t.threadId;
    }
    for (const pprf::FrameRecord& f : Frames())
    {
      if (!f.threadScopes.empty())
        return f.threadScopes[0].threadId;
    }
    return 0;
  }

  void Session::Select(std::size_t first, std::size_t last)
  {
    const std::size_t n = FrameCount();
    if (n == 0)
    {
      selFirst = selLast = 0;
      return;
    }
    if (first > last)
      std::swap(first, last);
    selFirst = std::min(first, n - 1);
    selLast = std::min(last, n - 1);
  }

  void Session::SelectSlowest()
  {
    // the slowest frame is the usual reason to open a capture; frames without scopes only win when no frame has any
    const auto& frames = Frames();
    std::size_t best = static_cast<std::size_t>(-1);
    bool bestHasScopes = false;
    for (std::size_t slot = 0; slot < frames.size(); ++slot)
    {
      const bool hasScopes = !frames[slot].threadScopes.empty();
      if (best == static_cast<std::size_t>(-1) || (hasScopes && !bestHasScopes) || (hasScopes == bestHasScopes && FrameMs(slot) > FrameMs(best)))
      {
        best = slot;
        bestHasScopes = hasScopes;
      }
    }
    if (best != static_cast<std::size_t>(-1))
      Select(best, best);
  }

  void Session::SelectLatest()
  {
    const auto& frames = Frames();
    std::size_t slot = frames.size();
    while (slot > 0 && !frames[slot - 1].hasFramePacket)
      --slot;
    if (slot > 0)
      Select(slot - 1, slot - 1);
  }

  bool Session::Throttled(std::chrono::steady_clock::time_point& stamp, double seconds) const
  {
    if (!m_client || !capturing)
      return false;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - stamp).count() < seconds)
      return true;
    stamp = now;
    return false;
  }

  const RangeStats& Session::Selection()
  {
    if (!m_selection.valid || m_selection.version != version || m_selection.first != selFirst || m_selection.last != selLast)
      Compute(m_selection, selFirst, selLast);
    return m_selection;
  }

  const RangeStats& Session::Whole()
  {
    const std::size_t last = FrameCount() == 0 ? 0 : FrameCount() - 1;
    if (!m_whole.valid || (m_whole.version != version && !Throttled(m_wholeStamp, kLiveRecomputeSeconds)))
      Compute(m_whole, 0, last);
    return m_whole;
  }

  void Session::Compute(RangeStats& out, std::size_t first, std::size_t last)
  {
    out = RangeStats();
    out.first = first;
    out.last = last;
    out.version = version;
    out.valid = true;
    out.tree.emplace_back(); // root

    const auto& frames = Frames();
    if (frames.empty())
      return;
    last = std::min(last, frames.size() - 1);

    const std::uint64_t mainThread = MainThread();
    std::unordered_map<std::uint32_t, std::uint32_t> rowOfName; // sparse producer ID -> row + 1
    std::vector<std::size_t> rowSeenSlot;   // row -> last slot + 1 it was counted in
    std::unordered_map<std::uint64_t, std::uint32_t> gpuOfName; // (queue, name) -> row + 1
    std::vector<std::vector<float>> gpuPerFrame;
    std::vector<std::size_t> gpuSeenSlot;
    std::unordered_map<std::uint32_t, std::uint32_t> ledgerOfName;
    std::unordered_map<std::uint64_t, std::uint32_t> threadNode;
    std::vector<std::uint32_t> selfUs;
    std::vector<std::int32_t> parents;
    std::vector<std::uint32_t> nodeOf;
    pprf::ScopeCalls calls;

    std::size_t timedFrames = 0;
    std::size_t gpuFrames = 0;
    for (std::size_t slot = first; slot <= last; ++slot)
    {
      const pprf::FrameRecord& f = frames[slot];
      if (f.hasFramePacket)
      {
        out.cpuMs += f.frame.cpuUs / 1000.0;
        ++timedFrames;
        if (f.frame.gpuUs > 0)
        {
          out.gpuMs += f.frame.gpuUs / 1000.0;
          ++gpuFrames;
        }
      }

      for (const pprf::ScopesPacket& p : f.threadScopes)
      {
        std::uint32_t tn;
        const auto it = threadNode.find(p.threadId);
        if (it == threadNode.end())
        {
          tn = static_cast<std::uint32_t>(out.tree.size());
          TreeNode node;
          node.isThread = true;
          node.threadId = p.threadId;
          node.parent = 0;
          const pprf::ThreadEntry* entry = cap.FindThread(p.threadId);
          node.nameId = entry != nullptr ? entry->nameId : 0;
          out.tree.push_back(node);
          out.tree[0].children.push_back(tn);
          threadNode.emplace(p.threadId, tn);
        }
        else
          tn = it->second;

        ComputeSelfUs(p, selfUs, &parents);
        const std::size_t n = p.scopes.size();
        nodeOf.resize(n);

        const bool isMain = p.threadId == mainThread;
        std::uint8_t ledgerDepth = 0;
        if (isMain)
        {
          std::size_t roots = 0;
          for (const pprf::Scope& s : p.scopes)
            roots += s.depth == 0 ? 1 : 0;
          ledgerDepth = roots == 1 && n > 1 ? 1 : 0;
        }

        for (std::size_t i = 0; i < n; ++i)
        {
          const pprf::Scope& s = p.scopes[i];
          const double ms = s.durationUs / 1000.0;
          const double selfMs = selfUs[i] / 1000.0;

          std::uint32_t& rowRef = rowOfName[s.nameId];
          if (rowRef == 0)
          {
            out.rows.emplace_back();
            out.rows.back().nameId = s.nameId;
            rowSeenSlot.push_back(0);
            rowRef = static_cast<std::uint32_t>(out.rows.size());
          }
          ScopeRow& row = out.rows[rowRef - 1];
          const std::uint64_t previousUs = calls.PreviousUs(f.frame, p.threadId, s);
          if (previousUs == 0)
            ++row.calls;
          row.totalMs += ms;
          row.selfMs += selfMs;
          row.maxMs = std::max(row.maxMs, previousUs / 1000.0 + ms);
          if (rowSeenSlot[rowRef - 1] != slot + 1)
          {
            rowSeenSlot[rowRef - 1] = slot + 1;
            ++row.frames;
          }

          const std::uint32_t parentNode = parents[i] < 0 ? tn : nodeOf[parents[i]];
          std::uint32_t node = 0;
          for (const std::uint32_t child : out.tree[parentNode].children)
          {
            if (out.tree[child].nameId == s.nameId)
            {
              node = child;
              break;
            }
          }
          if (node == 0)
          {
            node = static_cast<std::uint32_t>(out.tree.size());
            TreeNode created;
            created.nameId = s.nameId;
            created.parent = static_cast<std::int32_t>(parentNode);
            out.tree.push_back(created);
            out.tree[parentNode].children.push_back(node);
          }
          TreeNode& tree = out.tree[node];
          if (previousUs == 0)
            ++tree.calls;
          tree.totalMs += ms;
          tree.selfMs += selfMs;
          nodeOf[i] = node;

          if (parents[i] < 0)
          {
            out.tree[tn].totalMs += ms;
            if (previousUs == 0)
              ++out.tree[tn].calls;
          }

          if (isMain && s.depth == ledgerDepth)
          {
            std::uint32_t& ledgerRef = ledgerOfName[s.nameId];
            if (ledgerRef == 0)
            {
              out.ledger.push_back({s.nameId, 0});
              ledgerRef = static_cast<std::uint32_t>(out.ledger.size());
            }
            out.ledger[ledgerRef - 1].ms += ms;
          }
        }
      }

      for (const pprf::GpuPacket& p : f.gpu)
      {
        for (const pprf::GpuPass& pass : p.passes)
        {
          if ((pass.flags & (pprf::GpuPassFlags::ViewScope | pprf::GpuPassFlags::NoGpuTiming)) != 0)
            continue;

          const auto key = (static_cast<std::uint64_t>(pass.queue) << 32) | pass.nameId;
          std::uint32_t& ref = gpuOfName[key];
          if (ref == 0)
          {
            out.gpu.emplace_back();
            out.gpu.back().nameId = pass.nameId;
            out.gpu.back().queue = pass.queue;
            gpuPerFrame.emplace_back();
            gpuSeenSlot.push_back(0);
            ref = static_cast<std::uint32_t>(out.gpu.size());
          }
          GpuRow& row = out.gpu[ref - 1];
          const double ms = pass.durationUs / 1000.0;
          ++row.calls;
          row.totalMs += ms;
          row.maxMs = std::max(row.maxMs, ms);
          row.cpuRecordMs += pass.cpuRecordUs / 1000.0;
          row.draws += pass.draws;
          row.dispatches += pass.dispatches;
          row.barriers += pass.barriers;

          if (gpuSeenSlot[ref - 1] != slot + 1)
          {
            gpuSeenSlot[ref - 1] = slot + 1;
            gpuPerFrame[ref - 1].push_back(0.0f);
          }
          gpuPerFrame[ref - 1].back() += static_cast<float>(ms);
        }
      }
    }

    out.frames = last - first + 1;
    if (timedFrames > 0)
      out.cpuMs /= static_cast<double>(timedFrames);
    if (gpuFrames > 0)
      out.gpuMs /= static_cast<double>(gpuFrames);
    for (LedgerBlock& b : out.ledger)
      b.ms /= static_cast<double>(out.frames);

    for (std::size_t i = 0; i < out.gpu.size(); ++i)
    {
      std::vector<float>& values = gpuPerFrame[i];
      std::sort(values.begin(), values.end());
      if (!values.empty())
        out.gpu[i].p95Ms = values[static_cast<std::size_t>(0.95 * static_cast<double>(values.size() - 1))];
    }

    std::sort(out.rows.begin(), out.rows.end(), [](const ScopeRow& a, const ScopeRow& b) { return a.totalMs > b.totalMs; });
    for (std::size_t i = 0; i < out.rows.size(); ++i)
      out.rowIndex.emplace(out.rows[i].nameId, static_cast<std::uint32_t>(i));
    std::sort(out.gpu.begin(), out.gpu.end(), [](const GpuRow& a, const GpuRow& b) { return a.totalMs > b.totalMs; });

    for (TreeNode& node : out.tree)
    {
      std::sort(node.children.begin(), node.children.end(), [&out](std::uint32_t a, std::uint32_t b) { return out.tree[a].totalMs > out.tree[b].totalMs; });
    }
  }

  const FrameSummary& Session::Summary()
  {
    const double budget = BudgetMs();
    if (m_summaryVersion == version && m_summaryBudget == budget)
      return m_summary;
    if (m_summaryVersion != 0 && m_summaryBudget == budget && Throttled(m_summaryStamp, 0.25))
      return m_summary;

    m_summaryVersion = version;
    m_summaryBudget = budget;
    m_summary = FrameSummary();

    std::vector<double> times;
    times.reserve(FrameCount());
    for (const pprf::FrameRecord& f : Frames())
    {
      if (!f.hasFramePacket)
        continue;
      const double ms = f.frame.cpuUs / 1000.0;
      times.push_back(ms);
      m_summary.avgMs += ms;
      m_summary.overBudget += ms > budget ? 1 : 0;
    }
    m_summary.frames = times.size();
    if (times.empty())
      return m_summary;

    std::sort(times.begin(), times.end());
    m_summary.avgMs /= static_cast<double>(times.size());
    m_summary.medianMs = Percentile(times, 0.5);
    m_summary.p95Ms = Percentile(times, 0.95);
    m_summary.p99Ms = Percentile(times, 0.99);
    m_summary.maxMs = times.back();
    m_summary.hitches = Hitches().size();
    return m_summary;
  }

  void Session::ComputeMedians()
  {
    m_medianVersion = version;
    m_medians.clear();

    const auto& frames = Frames();
    if (frames.empty())
      return;

    std::unordered_map<std::uint32_t, std::vector<float>> samples;
    std::vector<std::uint32_t> selfUs;
    const std::size_t step = std::max<std::size_t>(1, frames.size() / kMedianSampleFrames);
    for (std::size_t slot = 0; slot < frames.size(); slot += step)
    {
      for (const pprf::ScopesPacket& p : frames[slot].threadScopes)
      {
        ComputeSelfUs(p, selfUs);
        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          if ((p.scopes[i].flags & pprf::ScopeFlags::Straddle) != 0)
            continue;
          std::vector<float>& v = samples[p.scopes[i].nameId];
          if (v.size() < 2048)
            v.push_back(selfUs[i] / 1000.0f);
        }
      }
    }

    for (auto& [nameId, values] : samples)
    {
      std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2), values.end());
      m_medians[nameId] = values[values.size() / 2];
    }
  }

  float Session::MedianSelfMs(std::uint32_t nameId)
  {
    if (m_medianVersion != version && (m_medianVersion == 0 || !Throttled(m_medianStamp, 2.0)))
      ComputeMedians();
    const auto it = m_medians.find(nameId);
    return it == m_medians.end() ? 0.0f : it->second;
  }

  const std::vector<HitchRow>& Session::Hitches()
  {
    const double budget = BudgetMs();
    if (m_hitchVersion == version && m_hitchBudget == budget)
      return m_hitches;
    m_hitchVersion = version;
    m_hitchBudget = budget;
    m_hitches.clear();

    const auto& frames = Frames();
    for (const pprf::Hitch& h : cap.GetHitches())
    {
      HitchRow row;
      row.slot = SlotOfFrame(h.frameIndex);
      if (row.slot == static_cast<std::size_t>(-1))
        continue;
      row.frameIndex = h.frameIndex;
      row.frameMs = h.frameMs;
      row.stallStackId = h.stallStackId;
      for (int i = 0; i < 3; ++i)
        row.culprits[i] = {h.culprits[i].nameId, h.culprits[i].ms, h.culprits[i].medianMs};
      m_hitches.push_back(row);
    }

    // An application that reports no hitches still has them: every frame that took more than twice the budget.
    if (m_hitches.empty())
    {
      for (std::size_t slot = 0; slot < frames.size() && m_hitches.size() < kMaxDerivedHitches; ++slot)
      {
        const pprf::FrameRecord& f = frames[slot];
        if (!f.hasFramePacket)
          continue;
        const double ms = f.frame.cpuUs / 1000.0;
        if ((f.frame.flags & pprf::FrameFlags::Hitch) == 0 && ms <= budget * 2.0)
          continue;
        HitchRow row;
        row.slot = slot;
        row.frameIndex = f.frame.frameIndex;
        row.frameMs = static_cast<float>(ms);
        m_hitches.push_back(row);
      }
    }

    // Fill in missing culprits: the main thread's scopes with the most self time above their usual time.
    const std::uint64_t mainThread = MainThread();
    std::vector<std::uint32_t> selfUs;
    for (HitchRow& row : m_hitches)
    {
      if (row.culprits[0].nameId != 0)
        continue;

      std::unordered_map<std::uint32_t, std::pair<float, std::uint32_t>> perName; // self ms, calls
      for (const pprf::ScopesPacket& p : frames[row.slot].threadScopes)
      {
        if (p.threadId != mainThread)
          continue;
        ComputeSelfUs(p, selfUs);
        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          auto& entry = perName[p.scopes[i].nameId];
          entry.first += selfUs[i] / 1000.0f;
          ++entry.second;
        }
      }

      std::vector<HitchCulprit> found;
      for (const auto& [nameId, entry] : perName)
      {
        const float usual = MedianSelfMs(nameId) * static_cast<float>(entry.second);
        if (entry.first > usual)
          found.push_back({nameId, entry.first, usual});
      }
      std::sort(found.begin(), found.end(), [](const HitchCulprit& a, const HitchCulprit& b) { return a.ms - a.medianMs > b.ms - b.medianMs; });
      for (std::size_t i = 0; i < found.size() && i < 3; ++i)
        row.culprits[i] = found[i];
    }

    std::sort(m_hitches.begin(), m_hitches.end(), [](const HitchRow& a, const HitchRow& b) { return a.slot < b.slot; });
    return m_hitches;
  }
} // namespace ppv
