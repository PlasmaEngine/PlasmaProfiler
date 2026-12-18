#include <sampling/Sampling.h>
#include <algorithm>
#include <cctype>
#include <format>
#include <tuple>

namespace sampling
{
  Tree Query(const Process& process, Tick begin, Tick end)
  {
    Tree tree;
    // Same function name in two images or at two different entries must not merge.
    // Each recursion depth is its own path. Missing stacks remain separate roots.
    using Key = std::tuple<Id, Id, bool, Tick, bool>;
    std::map<Key, Id> children;
    auto it = std::lower_bound(process.hits.begin(), process.hits.end(), begin,
      [](const Hit& hit, Tick t) { return hit.time < t; });
    for (; it != process.hits.end() && it->time < end; ++it)
    {
      const Hit& hit = *it;
      ++tree.nodes[0].inclusive;
      if (!hit.stacked) ++tree.leafOnly;
      Id parent = 0;
      for (size_t i = hit.path.size(); i-- > 0;)
      {
        const Point& point = process.points[hit.path[i]];
        const bool known = !point.function.empty();
        Key key{parent, point.image, known, known ? point.entry : point.rva, hit.stacked};
        auto [child, added] = children.try_emplace(key, static_cast<Id>(tree.nodes.size()));
        if (added)
        {
          // A trace with many distinct deep stacks must not exhaust the viewer.
          // Return no partial totals. The ribbon can still narrow the query.
          if (tree.nodes.size() >= 250000) return {.tooLarge = true};
          tree.nodes[parent].children.push_back(child->second);
          tree.nodes.emplace_back().point = hit.path[i];
          tree.nodes.back().leafOnly = !hit.stacked;
        }
        parent = child->second;
        Node& node = tree.nodes[parent];
        ++node.inclusive;
        if (i == 0) ++node.self;
        if (point.ambiguous) ++node.ambiguous;
        auto& line = node.lines[point.ambiguous ? std::pair{Unknown, 0u} : std::pair{point.file, point.line}];
        ++line.inclusive;
        if (i == 0) ++line.self;
      }
    }
    for (Node& node : tree.nodes)
      std::stable_sort(node.children.begin(), node.children.end(), [&](Id a, Id b) { return tree.nodes[a].inclusive > tree.nodes[b].inclusive; });
    return tree;
  }

  bool Hot(const Node& node, const Counts& line, bool reliable)
  {
    return reliable && !node.ambiguous && node.self >= MinHits &&
      std::uint64_t(line.self) * 100 >= std::uint64_t(node.self) * HotPercent;
  }

  std::string Label(const Process& process, Id point)
  {
    const auto& p = process.points[point];
    if (!p.function.empty()) return p.function;
    if (p.image == Unknown) return std::format("0x{:X}", p.rva);
    return std::format("{} + 0x{:X}", process.images[p.image].name, p.rva);
  }

  std::vector<Token> Highlight(std::string_view s, bool& block)
  {
    const auto alpha = [](unsigned char c) { return std::isalpha(c) || c == '_'; };
    const auto digit = [](unsigned char c) { return std::isdigit(c) != 0; };
    constexpr std::string_view keywords = " const constexpr if else for while do switch case return break continue static class struct template typename using namespace noexcept inline public private nullptr true false new delete virtual override __declspec noinline ";
    constexpr std::string_view types = " void bool double float char wchar_t int long short signed unsigned size_t auto uint32_t uint64_t ";
    std::vector<Token> result;
    for (size_t i = 0; i < s.size();)
    {
      const size_t start = i;
      Ink ink = Ink::Plain;
      if (block || s.substr(i, 2) == "/*")
      {
        const auto pos = s.find("*/", block ? i : i + 2);
        block = pos == s.npos;
        i = block ? s.size() : pos + 2;
        ink = Ink::Comment;
      }
      else if (s.substr(i, 2) == "//") { i = s.size(); ink = Ink::Comment; }
      else if (s[i] == '#') { i = s.size(); ink = Ink::Directive; }
      else if (s[i] == '"' || s[i] == '\'')
      {
        char quote = s[i++];
        while (i < s.size())
        {
          char c = s[i++];
          if (c == quote) break;
          if (c == '\\' && i < s.size()) ++i;
        }
        ink = Ink::String;
      }
      else if (digit(s[i]))
      {
        while (i < s.size() && (digit(s[i]) || alpha(s[i]) || s[i] == '.' || s[i] == '\'')) ++i;
        ink = Ink::Number;
      }
      else if (alpha(s[i]))
      {
        while (i < s.size() && (alpha(s[i]) || digit(s[i]))) ++i;
        const auto word = " " + std::string(s.substr(start, i - start)) + " ";
        if (keywords.find(word) != keywords.npos) ink = Ink::Keyword;
        else if (types.find(word) != types.npos) ink = Ink::Type;
        else if (i < s.size() && s[i] == '(') ink = Ink::Call;
      }
      else ++i;
      result.push_back({s.substr(start, i - start), ink});
    }
    return result;
  }
}
