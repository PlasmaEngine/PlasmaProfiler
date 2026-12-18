#pragma once
#include <pprf/Capture.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

namespace pprf::memory
{
  using Id = std::uint64_t;
  inline bool Matches(std::string_view name, std::string_view prefix)
  {
    return prefix.empty() || name == prefix ||
      (name.starts_with(prefix) && name.size() > prefix.size() && name[prefix.size()] == '/');
  }

  inline size_t Peak(std::span<const float> values, size_t begin, size_t end)
  {
    size_t best = begin;
    for (size_t i = begin + 1; i < end; ++i)
      if (std::isnan(values[best]) || values[i] > values[best]) best = i;
    return best;
  }

  struct Index
  {
    std::vector<const MemoryPacket*> samples;
    explicit Index(const std::vector<MemoryPacket>& packets)
    {
      for (const auto& p : packets) samples.push_back(&p);
      std::stable_sort(samples.begin(), samples.end(), [](auto a, auto b) {
        return std::tie(a->frameIndex, a->timeUs) < std::tie(b->frameIndex, b->timeUs);
      });
    }
    const MemoryPacket* At(Id frame) const
    {
      auto it = std::upper_bound(samples.begin(), samples.end(), frame, [](Id f, auto p){ return f < p->frameIndex; });
      return it == samples.begin() ? nullptr : *--it;
    }
  };

  struct Node
  {
    std::string label, info, copy;
    Id live = 0, count = 0, self = 0, selfCount = 0, acquired = 0, released = 0;
    std::map<Id, Node> children;
    void Add(const AllocationGroup& g)
    {
      live += g.bytes; count += g.count; acquired += g.acquired; released += g.released;
    }
  };

  struct View
  {
    Node root;
    Id total = 0, unnamed = 0, coverage = 0;
    bool valid = true, additive = true, calls = false;
    std::set<std::string> prefixes;
    void Add(Id& dst, Id n)
    {
      if (UINT64_MAX - dst < n) valid = false;
      else dst += n;
    }
  };

  inline Id AllocatorKey(std::uint32_t id, std::uint32_t name)
  {
    return id ? id : name ? (1ull << 32) + name : 0;
  }

  inline View Heap(const Capture& cap, const MemoryPacket& p, std::string_view prefix = {}, std::string_view search = {}, bool unnamed = false, bool allocators = false)
  {
    View v;
    std::map<Id, const AllocatorSample*> lookup;
    for (auto& a : p.allocators)
    {
      const auto key = AllocatorKey(a.allocatorId, a.nameId);
      if (!key || !lookup.emplace(key, &a).second) v.valid = false;
      if (!a.parentAllocatorId && !a.parentNameId) v.Add(v.total, a.liveBytes);
    }
    v.calls = !allocators && !p.detail.groups.empty();
    if (!v.calls)
    {
      for (const auto& [key, a] : lookup)
      {
        std::vector<Id> path;
        Id k = key;
        while (k)
        {
          if (path.size() >= 64 || !lookup.contains(k)) { v.valid = false; return v; }
          path.push_back(k);
          auto parent = lookup.at(k);
          k = AllocatorKey(parent->parentAllocatorId, parent->parentNameId);
        }
        Node* node = &v.root;
        for (auto it = path.rbegin(); it != path.rend(); ++it) node = &node->children[*it];
        node->label = cap.GetString(a->nameId);
        node->live = node->self = a->liveBytes;
        node->count = a->liveAllocations;
        node->info = "Peak " + std::to_string(a->peakBytes) + " B   Alloc/free " + std::to_string(a->allocs) + "/" + std::to_string(a->frees);
      }
      v.root.live = v.total;
      auto reconcile = [&](auto&& visit, Node& node) -> void {
        for (auto& entry : node.children)
        {
          auto& child = entry.second;
          if (&node != &v.root)
          {
            if (child.live > node.self) v.additive = false;
            else node.self -= child.live;
          }
          visit(visit, child);
        }
      };
      reconcile(reconcile, v.root);
      return v;
    }
    Id represented = 0;
    for (const auto& g : p.detail.groups)
    {
      v.Add(represented, g.bytes);
      if (g.name.empty()) v.Add(v.unnamed, g.bytes);
      for (size_t i = 0; i < g.name.size(); ++i)
        if (g.name[i] == '/' && i) v.prefixes.insert(g.name.substr(0,i));
      if (!g.name.empty()) v.prefixes.insert(g.name);
      if ((unnamed && !g.name.empty()) || !Matches(g.name, prefix) || g.name.find(search) == std::string::npos) continue;
      if (g.stack > p.detail.stacks.size() || !lookup.contains(g.allocator)) { v.valid = false; return v; }
      Node* node = &v.root;
      node->Add(g);
      if (g.stack)
      {
        v.Add(v.coverage, g.bytes);
        for (const auto& f : p.detail.stacks[g.stack - 1])
        {
          node = &node->children[f.key];
          node->Add(g);
          node->label = f.function ? std::string(cap.GetString(f.function)) : "Site " + std::to_string(f.key);
          if (f.file) node->label += "  " + std::string(cap.GetString(f.file)) + ":" + std::to_string(f.line);
        }
      }
      else
      {
        node = &node->children[0];
        node->label = "Stack unavailable";
        node->Add(g);
      }
      node->self += g.bytes;
      node->selfCount += g.count;
      if (node->info.size() < 240)
        node->info += (g.name.empty() ? "Unnamed" : g.name) + "  [" + std::string(cap.GetString(lookup.at(g.allocator)->nameId)) + "]  ";
    }
    if (represented > v.total) v.valid = false;
    else
    {
      const auto missing = v.total - represented;
      v.unnamed += missing;
      if (missing && prefix.empty() && search.empty())
      {
        auto& n = v.root.children[0];
        n.label = "Stack unavailable";
        n.live += missing; n.self += missing;
        n.info += "Includes aggregate-only bytes";
        v.root.live += missing;
      }
    }
    return v;
  }

  inline View Gpu(const Capture& cap, const MemoryPacket& p)
  {
    View v;
    for (const auto& row : p.gpu)
    {
      auto& n = v.root.children[row.categoryId];
      if (!n.label.empty()) v.valid = false;
      n.label = cap.GetString(row.categoryId);
      n.live = n.self = row.bytes;
      v.Add(v.total, row.bytes);
    }
    v.root.live = v.total;
    std::map<Id, std::pair<Id, Id>> seen;
    for (const auto& a : p.detail.assets)
    {
      if (!v.root.children.contains(a.category)) { v.valid = false; return v; }
      auto& parent = v.root.children.at(a.category);
      auto& n = parent.children[a.backing];
      auto str = [&](auto id){ return id ? std::string(cap.GetString(id)) : "?"; };
      auto dim = [](auto w, auto h){ return w && h ? std::to_string(w)+"x"+std::to_string(h) : "unknown"; };
      if (seen.emplace(a.backing, std::pair<Id,Id>{a.category,a.bytes}).second)
      {
        if (a.bytes > parent.self) { v.valid = false; return v; }
        parent.self -= a.bytes;
        n.live = n.self = a.bytes;
        n.copy = a.key ? str(a.key) : "";
        n.label = str(a.label) + "  " + str(a.slot) + "  " + str(a.key);
        n.info = "Authored " + dim(a.width,a.height) + "   Streamed " + dim(a.streamedWidth,a.streamedHeight) +
          "  " + str(a.format) + "  mips " + (a.mipCount ? std::to_string(a.firstMip)+" + "+std::to_string(a.mipCount) : "?") +
          "   R" + std::to_string(a.resource) + " v" + std::to_string(a.version);
      }
      else
      {
        if (seen.at(a.backing) != std::pair<Id,Id>{a.category,a.bytes}) v.valid = false;
        if (n.copy != (a.key ? str(a.key) : "")) { n.label = "Shared / aliased"; n.copy.clear(); }
      }
      n.info += "   " + str(a.material) + "/" + str(a.slot) + " " + str(a.key);
    }
    for (const auto& entry : v.root.children)
      if (entry.second.self) v.additive = false;
    return v;
  }
}
