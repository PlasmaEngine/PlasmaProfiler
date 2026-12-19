#include <sampling/Sampling.h>
#include <sstream>

namespace sampling
{
  // Synthetic observations only. Never open an ETL or a process for this mode.
  Trace Demo()
  {
    Trace t;
    t.demo = true;
    t.frequency = 1000;
    t.end = 700;
    Process& p = t.processes.emplace_back();
    p.name = "LineDemo.exe";
    p.images.push_back({0, 0x10000, 0, 700, p.name});
    File& f = p.files.emplace_back();
    f.name = "main.cpp";
    std::istringstream source(R"cpp(#include <chrono>
#include <cstdio>
#include <thread>

__declspec(noinline) unsigned Mix(unsigned x, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        x ^= x >> 13;
        x *= 0x85ebca6bu;
    }
    return x;
}

__declspec(noinline) unsigned Fold(unsigned x, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        x += i + 1u;
        x ^= x << 7;
    }
    return x;
}

__declspec(noinline) unsigned Run(unsigned x, bool second) {
    const unsigned a = second ? 1024u : 8192u;
    const unsigned b = second ? 8192u : 1024u;
    x = Mix(x, a);
    x = Fold(x, b);
    return x + 1u;
}

int main() {
    unsigned x = 7;
    for (int phase = 0; phase < 2; ++phase) {
        for (unsigned i = 0; i < 24000u; ++i)
            x = Run(x, phase != 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::printf("%08x\n", x);
    return 0;
})cpp");
    std::string line;
    while (std::getline(source, line)) f.lines.push_back(line);
    p.points = {{0,0x20a9,"Run",0x20a0,0,23}, {0,0x20ce,"Run",0x20a0,0,26},
                {0,0x20c0,"Run",0x20a0,0,24}, {0,0x20c7,"Run",0x20a0,0,25},
                {0,0x2080,"Mix",0x2070,0,7}, {0,0x2087,"Mix",0x2070,0,8},
                {0,0x2040,"Fold",0x2030,0,15}, {0,0x2049,"Fold",0x2030,0,16},
                {0,0x2100,"main",0x2100,0,33}};
    constexpr Id counts[] = {8, 9, 7, 10, 6};
    for (Id b = 0; b < 60; ++b)
      for (Id i = 0; i < counts[b % 5]; ++i)
      {
        Hit h{b * 10 + i, 1, {}, true};
        if (i < 2)
          h.path = {(b * 2 + i) % 10 < (b < 30 ? 9u : 3u) ? 0u : 1u, 8};
        else
        {
          const bool mix = (i == 2) == (b >= 30);
          h.path = {(mix ? 4u : 6u) + ((b + i) % 3 == 1), mix ? 2u : 3u, 8};
        }
        p.hits.push_back(std::move(h));
      }
    return t;
  }
}
