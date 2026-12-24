// Wall-clock time: ARM PL031 RTC (QEMU virt). The Raspberry Pi has no RTC, so time starts at
// the epoch there until the network sets it.
#include "drivers/rtc.h"
#include "arch/aarch64/fdt.h"
#include "core/log.h"
#include "core/time.h"
#include "mm/mm.h"

namespace dev::rtc {

static uint64_t g_boot_epoch;

void init() {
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

} // namespace dev::rtc
