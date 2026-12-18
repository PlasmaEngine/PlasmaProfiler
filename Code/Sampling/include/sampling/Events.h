#pragma once
#include <sampling/Sampling.h>

namespace sampling
{
  // Classic x64 kernel events. The same decoder accepts fixture bytes and ETL buffers.
  enum class Provider { Process, Thread, Image, Debug, Perf, Walk };
  class Events
  {
  public:
    void Add(Provider provider, unsigned opcode, unsigned version, Tick time, std::span<const unsigned char> data);
    Trace Finish(Tick frequency, Tick lost = 0);
    bool Full() const { return full; }

  private:
    struct Lifetime { Tick time; Id pid, tid, opcode; };
    struct Mapping { Id pid, opcode; Image image; };
    struct Identity { Id pid; Tick base, time; Build build; };
    struct Sample { Tick time, ip; Id tid; };
    struct Walk { Id pid; std::vector<Tick> frames; };
    using Key = std::pair<Tick, Id>;

    Trace trace;
    bool full = false;
    size_t addresses = 0;
    std::vector<Lifetime> processes, threads;
    std::vector<Mapping> images;
    std::vector<Identity> debug;
    std::vector<Sample> samples;
    std::map<Key, Walk> walks;
  };
}
