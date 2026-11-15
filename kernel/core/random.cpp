#include "core/random.h"
#include "arch/x86_64/cpu.h"

namespace kern {

static uint64_t g_state = 0x9E3779B97F4A7C15ull;

static bool rdrand64(uint64_t* out) {
    for (int i = 0; i < 10; i++) { // the instruction may transiently fail (CF = 0)
        unsigned char ok;
        uint64_t v;
        asm volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) : : "cc");
        if (ok) { *out = v; return true; }
    }
    return false;
}

uint64_t random64() {
    uint64_t v;
    if (arch::g_rdrand && rdrand64(&v)) return v;
    // splitmix64 over a state perturbed by the TSC (lock-free; races only mix more)
    uint64_t s = __atomic_add_fetch(&g_state, 0x9E3779B97F4A7C15ull ^ arch::rdtsc(), __ATOMIC_RELAXED);
    s = (s ^ (s >> 30)) * 0xBF58476D1CE4E5B9ull;
    s = (s ^ (s >> 27)) * 0x94D049BB133111EBull;
    return s ^ (s >> 31);
}

} // namespace kern
