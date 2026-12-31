// Wall-clock time: ARM PL031 RTC (QEMU virt). The Raspberry Pi has no RTC, so time starts at
// the epoch there until the network sets it.
#include "drivers/rtc.h"
#include "arch/arm/fdt.h"
#include "arch/arm/platform.h"
#include "core/log.h"
#include "core/time.h"
#include "mm/mm.h"

namespace dev::rtc {

static uint64_t g_boot_epoch;

void init() {
#if defined(__arm__)
    uint32_t s;
    if (arch::g_board == arch::Board::LT29i && arch::lt29i_rtc(&s)) {
        g_boot_epoch = s - kern::uptime_ms() / 1000;
        LOG("rtc", "PM8921: %u seconds since the epoch", s);
        return;
    }
#endif
    fdt::Node n;
    uint64_t base, size;
    if (!fdt::find_compatible("arm,pl031", 0, &n) || !fdt::reg(n, 0, &base, &size)) {
        LOG("rtc", "no real-time clock");
        return;
    }
    volatile uint32_t* r = (volatile uint32_t*)mm::map_mmio(base, 0x1000);
    uint64_t t = r[0];   // RTCDR: seconds since the epoch
    g_boot_epoch = t - kern::uptime_ms() / 1000;
    LOG("rtc", "PL031: %lu seconds since the epoch", t);
}

uint64_t now() { return g_boot_epoch + kern::uptime_ms() / 1000; }

void set(uint64_t secs) {
    g_boot_epoch = secs - kern::uptime_ms() / 1000;
#if defined(__arm__)
    if (arch::g_board == arch::Board::LT29i && secs < (1ull << 32)) {
        bool ok = arch::lt29i_rtc_set((uint32_t)secs);
        LOG("rtc", "PM8921 set to %u seconds%s", (uint32_t)secs, ok ? "" : ": failed");
    }
#endif
}

} // namespace dev::rtc
