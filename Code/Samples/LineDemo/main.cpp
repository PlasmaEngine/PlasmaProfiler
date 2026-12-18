#include <chrono>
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
}
