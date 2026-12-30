// ARMv7 run-time support: 64-bit division for the AEABI helpers in vectors.S (the toolchain
// has no libgcc for this target).
#include <stdint.h>

extern "C" uint64_t __mos_udivmoddi4(uint64_t n, uint64_t d, uint64_t* rem) {
    if (d == 0) {   // the AEABI leaves it to the run time: no trap here
        if (rem) *rem = n;
        return 0;
    }
    if ((n >> 32) == 0 && (d >> 32) == 0) {
        uint32_t q = (uint32_t)n / (uint32_t)d;
        if (rem) *rem = (uint32_t)n - q * (uint32_t)d;
        return q;
    }
    if (d > n) {
        if (rem) *rem = n;
        return 0;
    }
    int shift = __builtin_clzll(d) - __builtin_clzll(n);
    d <<= shift;
    uint64_t q = 0;
    for (int i = 0; i <= shift; i++) {
        q <<= 1;
        if (n >= d) {
            n -= d;
            q |= 1;
        }
        d >>= 1;
    }
    if (rem) *rem = n;
    return q;
}

extern "C" int64_t __mos_divmoddi4(int64_t n, int64_t d, int64_t* rem) {
    bool nn = n < 0, dn = d < 0;
    uint64_t un = nn ? 0 - (uint64_t)n : (uint64_t)n, ud = dn ? 0 - (uint64_t)d : (uint64_t)d;
    uint64_t r;
    uint64_t q = __mos_udivmoddi4(un, ud, &r);
    if (rem) *rem = nn ? -(int64_t)r : (int64_t)r;
    return nn != dn ? -(int64_t)q : (int64_t)q;
}

// Raspberry Pi hooks of the shared ARM platform code (arch/arm/platform.cpp, devices.cpp):
// no BCM283x board runs the ARMv7 kernel.
#include "arch/arch.h"
#include "arch/arm/platform.h"
#include "drivers/display.h"

namespace arch {
int bcm_dt_irq(const fdt::Node&, const uint32_t*, int) { return -1; }
void rpi_boot_info(mos_bootinfo*) {}
bool rpi_set_mode(uint32_t, uint32_t, dev::display::Mode*) { return false; }
void lt29i_storage();   // lt29i.cpp
void sdhci_init() {
    if (g_board == Board::LT29i) lt29i_storage();
}
} // namespace arch
