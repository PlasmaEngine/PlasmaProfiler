#include <sampling/Events.h>

#include <algorithm>
#include <cstring>
#include <tuple>
#include <utility>

namespace sampling
{
  namespace
  {
    using Bytes = std::span<const unsigned char>;
    template<class T> T Read(Bytes bytes, size_t offset)
    {
      T result{};
      std::memcpy(&result, bytes.data() + offset, sizeof(T));
      return result;
    }

    // These strings are labels only. Discard directory names and control characters.
    std::string Name(Bytes bytes)
    {
      std::string result;
      for (size_t i = 0; i + 1 < bytes.size(); i += 2)
      {
        const auto ch = Read<std::uint16_t>(bytes, i);
        if (ch == 0) break;
        if (ch == '/' || ch == '\\') result.clear();
        else if (result.size() < 256) result += ch >= 32 && ch < 127 ? char(ch) : '?';
      }
      return result;
    }

    template<class T>
    void Sort(std::vector<T>& v)
    {
      std::stable_sort(v.begin(), v.end(), [](const T& a, const T& b) { return a.time < b.time; });
    }
  }

  // Layouts: Microsoft PerfView KernelTraceEventParser and SymbolTraceEventParser.
  // Only the fields consumed below are required. Never cast an unaligned ETW payload.
  void Events::Add(Provider provider, unsigned op, unsigned version, Tick t, Bytes b)
  {
    if (full) return;
    if (targetPid)
    {
      if (provider != Provider::Perf && provider != Provider::Walk) return;
      if (provider == Provider::Walk && (op != 32 || b.size() < 16 || Read<Id>(b, 8) != targetPid)) return;
      // Perf lacks a PID. Bound temporary timestamp/TID/IP joins separately.
      if (samples.size() >= 500000 || walks.size() >= 100000 || addresses >= 1000000)
      {
        full = true;
        return;
      }
    }
    if (samples.size() >= 1000000 || walks.size() >= 1000000 || addresses >= 8000000 ||
        processes.size() + threads.size() + images.size() + debug.size() >= 500000)
    {
      full = true;
      return;
    }
    switch (provider)
    {
      case Provider::Perf:
        if (op != 46) return; // SampledProfile only, never CSwitch/ReadyThread
        if (b.size() < 16 || t == UINT64_MAX) break;
        if (!Read<Id>(b, 8) || !Read<Tick>(b, 0) || (b[14] & 3) || (Read<Tick>(b, 0) >> 63))
          ++trace.skipped; // idle, DPC/ISR or kernel leaf
        else
          samples.push_back({t, Read<Tick>(b, 0), Read<Id>(b, 8)});
        return;

      case Provider::Walk:
      {
        if (op != 32) { ++trace.unsupported; return; } // compressed/keyed stack
        if (b.size() < 24 || b.size() % 8 || b.size() > 16 + 192 * 8) break;
        auto [it, fresh] = walks.try_emplace(Key{Read<Tick>(b, 0), Read<Id>(b, 12)});
        Walk& w = it->second;
        if (!fresh)
        {
          // More than one event or a split stack at the same key. Never guess a join.
          w = {};
          ++trace.unsupported;
          return;
        }
        w.pid = Read<Id>(b, 8);
        w.frames.resize((b.size() - 16) / 8);
        addresses += w.frames.size();
        std::memcpy(w.frames.data(), b.data() + 16, b.size() - 16);
        return;
      }
      case Provider::Process:
      case Provider::Thread:
      {
        if (op < 1 || op > 4) return;
        if (version < 1) { ++trace.unsupported; return; }
        const bool process = provider == Provider::Process;
        if (b.size() < (process ? 12u : 8u)) break;
        (process ? processes : threads).push_back({t, Read<Id>(b, process ? 8 : 0), process ? 0u : Read<Id>(b, 4), op});
        return;
      }
      case Provider::Image:
      {
        if (op != 10 && op != 2 && op != 3 && op != 4) return;
        if (version < 2) { ++trace.unsupported; return; }
        if (b.size() < 56) break;
        Image image;
        image.base = Read<Tick>(b, 0);
        image.size = Read<Tick>(b, 8);
        image.start = t;
        image.name = Name(b.subspan(56));
        images.push_back({Read<Id>(b, 16), op, std::move(image)});
        return;
      }
      case Provider::Debug: // ImageID / DbgID_RSDS
      {
        if (op != 0x24) return;
        if (b.size() < 32) break;
        Build build{Read<std::array<unsigned char, 16>>(b, 12), Read<Id>(b, 28)};
        if (build.Valid()) debug.push_back({Read<Id>(b, 8), Read<Tick>(b, 0), t, build});
        return;
      }
    }
    ++trace.malformed;
  }

  Trace Events::Finish(Tick frequency, Tick lost)
  {
    trace.frequency = frequency;
    trace.lost = lost;
    if (full || !frequency || samples.empty())
    {
      trace.error = full ? "ETL exceeds the offline import limit. Use a shorter trace." :
        !frequency ? "Unsupported trace clock." : "No native user CPU samples. Check the SampledProfile keyword and x64 event format.";
      return std::move(trace);
    }
    Sort(samples);
    Sort(processes);
    Sort(threads);
    trace.begin = samples.front().time;
    trace.end = samples.back().time + 1;

    // Lifetime lookups precede all attribution. Rundown at the start describes an
    // already running process. End rundown never manufactures a new process.
    using IndexKey = std::pair<Id, Tick>; // full-width timestamp, load base or RVA
    std::map<IndexKey, Id> instances;
    auto create = [&](Id pid, Tick start) {
      const Id index = static_cast<Id>(trace.processes.size());
      instances[{pid, start}] = index;
      Process& p = trace.processes.emplace_back();
      p.pid = pid;
      p.start = start;
      return index;
    };
    for (const auto& e : processes)
    {
      auto last = instances.upper_bound({e.pid, UINT64_MAX});
      const bool has = last != instances.begin() && std::prev(last)->first.first == e.pid;
      if (has && e.opcode == 3) continue;
      if (has)
        trace.processes[std::prev(last)->second].end = std::min(trace.processes[std::prev(last)->second].end, e.time);
      if (e.opcode == 1 || (e.opcode == 3 && !has))
        create(e.pid, e.opcode == 3 ? 0 : e.time);
      else if (!has)
        trace.processes[create(e.pid, 0)].end = e.time;
    }
    auto instance = [&](Id pid, Tick t) -> Id {
      if (!pid) return Unknown;
      auto it = instances.upper_bound({pid, t});
      if (it != instances.begin() && std::prev(it)->first.first == pid)
      {
        Id index = std::prev(it)->second;
        return t < trace.processes[index].end ? index : Unknown;
      }
      if (it != instances.end() && it->first.first == pid) return Unknown;
      return create(pid, 0);
    };

    std::map<IndexKey, Id> owners;
    for (const auto& e : threads)
      owners[{e.tid, e.opcode == 3 ? 0 : e.time}] = (e.opcode == 1 || e.opcode == 3) ?
        instance(e.pid, e.time) : Unknown;

    std::stable_sort(images.begin(), images.end(), [](const Mapping& a, const Mapping& b) { return a.image.start < b.image.start; });
    std::map<std::tuple<Id, Tick, Tick>, Build> identities;
    std::map<IndexKey, Id> loads;
    for (const auto& m : images) if (m.opcode == 10 || m.opcode == 3) ++loads[{m.pid, m.image.base}];
    for (const auto& d : debug)
    {
      // Merged ETLs may put symbol metadata in rundown. Without an exact
      // timestamp, only one load at this base for the entire PID is admissible.
      const auto key = std::tuple{d.pid, d.base, loads[{d.pid,d.base}] == 1 ? Tick(0) : d.time};
      auto [it, added] = identities.emplace(key,d.build);
      if (!added && it->second != d.build) it->second = {};
    }
    std::map<IndexKey, Id> loaded;
    for (auto& m : images)
    {
      Image& image = m.image;
      const Id index = instance(m.pid, image.start);
      if (index == Unknown) continue;
      Process& p = trace.processes[index];
      const IndexKey key{index, image.base};
      if (const auto it = loaded.find(key); it != loaded.end())
      {
        p.images[it->second].end = image.start;
        loaded.erase(it);
      }
      if (m.opcode == 2 || m.opcode == 4 || !image.size || image.size > UINT32_MAX) continue;
      const Tick match = loads[{m.pid,image.base}] == 1 ? 0 : image.start;
      if (auto it = identities.find({m.pid, image.base, match}); it != identities.end()) image.build = it->second;
      if (m.opcode == 3) image.start = p.start;
      image.end = p.end;
      if (p.name.empty() && (image.name.ends_with(".exe") || image.name.ends_with(".EXE"))) p.name = image.name;
      loaded[key] = static_cast<Id>(p.images.size());
      p.images.push_back(std::move(image));
    }

    for (auto& p : trace.processes)
      std::stable_sort(p.images.begin(), p.images.end(), [](const Image& a, const Image& b) { return a.start < b.start; });
    // Activate images in timestamp order, preserving generations across base reuse.
    struct Index
    {
      size_t next = 0;
      std::map<Tick, Id> active;
      std::map<IndexKey, Id> points;
    };
    std::map<Id, Index> indices;
    for (size_t i = 0; i < samples.size(); ++i)
    {
      const auto& s = samples[i];
      const Key key{s.time, s.tid};
      auto w = walks.find(key);
      const Walk* stack = w != walks.end() && !w->second.frames.empty() && w->second.frames.front() == s.ip ? &w->second : nullptr;
      if (targetPid && (!stack || stack->pid != targetPid)) continue;
      const auto owner = owners.upper_bound({s.tid, s.time});
      const bool known = owner != owners.begin() && std::prev(owner)->first.first == s.tid;
      const Id index = known ? std::prev(owner)->second : stack ? instance(stack->pid, s.time) : Unknown;
      if (index == Unknown || s.time >= trace.processes[index].end || s.time < trace.processes[index].start)
      {
        ++trace.skipped;
        continue;
      }
      Process& p = trace.processes[index];
      Index& ix = indices[index];
      while (ix.next < p.images.size() && p.images[ix.next].start <= s.time)
      {
        ix.active[p.images[ix.next].base] = static_cast<Id>(ix.next);
        ++ix.next;
      }
      const bool joined = stack && stack->pid == p.pid && stack->frames.size() > 1;
      Hit hit{s.time, s.tid, {}, joined};
      const auto append = [&](Tick pc, bool caller) {
        Id module = Unknown;
        Tick rva = pc;
        auto it = ix.active.upper_bound(pc);
        while (it != ix.active.begin() && s.time >= p.images[std::prev(it)->second].end)
          it = ix.active.erase(std::prev(it));
        if (it != ix.active.begin())
        {
          --it;
          const Image& m = p.images[it->second];
          if (s.time < m.end && pc - m.base < m.size && (!caller || pc > m.base))
          {
            module = it->second;
            // An x64 return address points past the call. Never adjust a sampled IP.
            rva = pc - m.base - (caller ? 1 : 0);
          }
        }
        auto [pos, added] = ix.points.emplace(IndexKey{module, rva}, static_cast<Id>(p.points.size()));
        if (added) p.points.push_back({module, rva});
        hit.path.push_back(pos->second);
      };
      append(s.ip, false);
      if (joined)
      {
        for (size_t j = 1; j < stack->frames.size(); ++j)
        {
          Tick pc = stack->frames[j];
          if (!pc || (pc >> 63)) break;
          append(pc, true);
        }
      }
      hit.stacked = hit.path.size() > 1;
      if (p.points.size() > 250000)
        return {.error = "Too many distinct instruction addresses. Select a smaller trace."};
      p.hits.push_back(std::move(hit));
    }
    std::erase_if(trace.processes, [](const Process& p) { return p.hits.empty(); });
    std::sort(trace.processes.begin(), trace.processes.end(), [](const Process& a, const Process& b) { return a.hits.size() > b.hits.size(); });
    if (trace.processes.empty()) trace.error = "No attributable samples. Include process, thread and sampled stack events.";
    return std::move(trace);
  }
}
