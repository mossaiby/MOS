#include "core/random.h"
#include "arch/arch.h"

namespace kern {

static uint64_t g_state = 0x9E3779B97F4A7C15ull;

uint64_t random64() {
    uint64_t v;
    if (arch::hw_random(&v)) return v;
    // splitmix64 over a state perturbed by the cycle counter (lock-free; races only mix more)
    uint64_t s = __atomic_add_fetch(&g_state, 0x9E3779B97F4A7C15ull ^ arch::cycle_counter(), __ATOMIC_RELAXED);
    s = (s ^ (s >> 30)) * 0xBF58476D1CE4E5B9ull;
    s = (s ^ (s >> 27)) * 0x94D049BB133111EBull;
    return s ^ (s >> 31);
}

} // namespace kern
