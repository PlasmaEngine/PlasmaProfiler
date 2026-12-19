#pragma once

// Offline native CPU observations. All times are integer ticks on one trace clock.
// Deliberately independent of PPRF, frame boundaries, scope events and live sessions.
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sampling
{
  using Tick = std::uint64_t;
  using Id = std::uint32_t;
  constexpr Id Unknown = UINT32_MAX;
  constexpr unsigned MinHits = 50, HotPercent = 60;

  struct Build
  {
    std::array<unsigned char, 16> guid{};
    Id age = 0;
    bool Valid() const { return guid != decltype(guid){} && age != 0; }
    bool operator==(const Build&) const = default;
  };

  struct Image
  {
    Tick base = 0, size = 0, start = 0, end = UINT64_MAX;
    std::string name;
    Build build;
  };

  struct File
  {
    std::string name; // display only, never opened automatically
    Id algorithm = 0;
    std::vector<unsigned char> digest;
    std::vector<std::string> lines;
  };

  struct Point
  {
    Id image = Unknown;
    Tick rva = 0; // raw VA if the owning image cannot be identified
    std::string function;
    Id entry = 0, file = Unknown, line = 0;
    bool ambiguous = false;
  };

  struct Hit
  {
    Tick time;
    Id tid;
    std::vector<Id> path; // point indices, leaf first
    bool stacked;
  };

  struct Process
  {
    Id pid = 0;
    Tick start = 0, end = UINT64_MAX;
    std::string name;
    std::vector<Image> images;
    std::vector<Point> points;
    std::vector<Hit> hits;
    std::vector<File> files;
  };

  struct Trace
  {
    Tick frequency = 0, begin = 0, end = 0;
    std::vector<Process> processes;
    std::string error;
    std::uint64_t lost = 0, skipped = 0, malformed = 0, unsupported = 0;
    bool demo = false;
  };

  struct Counts
  {
    Id self = 0, inclusive = 0;
  };

  struct Node : Counts
  {
    Id point = Unknown;
    bool leafOnly = false;
    std::vector<Id> children;
    std::map<std::pair<Id, Id>, Counts> lines; // file + line
    Id ambiguous = 0;
  };

  struct Tree
  {
    std::vector<Node> nodes{1};
    Id leafOnly = 0;
    bool tooLarge = false;
  };

  Trace Import(const std::filesystem::path& etl);
  Trace Demo();
  bool LocalFile(const std::filesystem::path& path, std::uintmax_t limit);
  std::string Resolve(Process& process, Id image, const std::filesystem::path& pdb);
  std::string OpenSource(File& file, const std::filesystem::path& path);
  bool HasDia();
  Tree Query(const Process& process, Tick begin, Tick end);
  std::string Label(const Process& process, Id point);
  bool Hot(const Node& node, const Counts& line, bool reliable);

  enum class Ink { Plain, Keyword, Type, Number, String, Comment, Call, Directive };
  struct Token { std::string_view text; Ink ink; };
  std::vector<Token> Highlight(std::string_view text, bool& blockComment);
}
