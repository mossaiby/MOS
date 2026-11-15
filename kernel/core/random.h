// Kernel random numbers: RDRAND when the CPU has it, otherwise a xorshift generator
// continuously re-seeded from the TSC. Good enough for ASLR offsets, not for key material
// on machines without RDRAND.
#pragma once
#include <stdint.h>

namespace kern {
uint64_t random64();
}
