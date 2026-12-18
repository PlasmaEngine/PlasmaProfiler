#pragma once
#include <sampling/Sampling.h>
#include <atomic>
#include <future>
#include <memory>

namespace sampling
{
  struct Target
  {
    Id pid = 0;
    Tick created = 0; // exact Windows creation FILETIME
    std::string name;
    bool operator==(const Target&) const = default;
  };

  constexpr unsigned MaxSeconds = 15;
  enum class Phase { Starting, Recording, Processing };
  struct Control
  {
    std::atomic<Phase> phase{Phase::Starting};
    std::atomic<unsigned> elapsedMs{0};
    std::atomic<bool> stop{false}, cancel{false};
  };

  std::string Availability();
  std::vector<Target> Candidates(); // names and PIDs only until explicit selection
  bool Identify(Target& target);
  bool Current(const Target& target);
  Image InspectExecutable(const Target& target);
  Trace Record(const Target& target, Control& control);
  Trace TargetResult(Trace trace, const Target& target);
}
