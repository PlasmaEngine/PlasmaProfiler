#include <chrono>
#include <cstdio>
#include <string_view>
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

int main(int argc, char** argv) {
    // Manual local recorder validation. Allow selection before the two
    // CPU phases and time to stop before the process exits.
    if (argc == 2 && std::string_view(argv[1]) == "--window") {
        using namespace std::chrono;
        unsigned result = 7;
        std::puts("Select LineDemo in the viewer. CPU phases begin in 15 seconds.");
        std::this_thread::sleep_for(seconds(15));
        for (int phase = 0; phase < 2; ++phase) {
            std::puts(phase ? "Fold phase" : "Mix phase");
            const auto end = steady_clock::now() + seconds(4);
            while (steady_clock::now() < end) {
                for (unsigned i = 0; i < 256; ++i)
                    result = Run(result, phase != 0);
                std::this_thread::sleep_for(milliseconds(8));
            }
        }
        std::printf("Idle for 20 seconds. Stop recording now. %08x\n", result);
        std::this_thread::sleep_for(seconds(20));
        return 0;
    }
    unsigned x = 7;
    for (int phase = 0; phase < 2; ++phase) {
        for (unsigned i = 0; i < 24000u; ++i)
            x = Run(x, phase != 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::printf("%08x\n", x);
    return 0;
}
