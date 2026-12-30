// CMOS real-time clock: read once at boot to provide wall-clock time.
#include "drivers/rtc.h"
#include "arch/x86_64/cpu.h"
#include "core/time.h"
#include "core/log.h"

namespace dev::rtc {

static uint64_t g_boot_epoch;

static uint8_t cmos(uint8_t reg) {
    arch::outb(0x70, reg);
    return arch::inb(0x71);
}

static uint64_t days_from_civil(int y, unsigned m, unsigned d) {
    // Howard Hinnant's algorithm
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint64_t)(era * 146097 + (int)doe - 719468);
}

void init() {
    while (cmos(0x0A) & 0x80) arch::pause(); // update in progress
    uint8_t sec = cmos(0x00), min = cmos(0x02), hour = cmos(0x04);
    uint8_t day = cmos(0x07), mon = cmos(0x08), year = cmos(0x09);
    uint8_t regb = cmos(0x0B);
    auto bcd = [](uint8_t v) { return (uint8_t)((v & 0x0F) + (v >> 4) * 10); };
    if (!(regb & 0x04)) {
        sec = bcd(sec);
        min = bcd(min);
        hour = (uint8_t)(bcd(hour & 0x7F) | (hour & 0x80));
        day = bcd(day);
        mon = bcd(mon);
        year = bcd(year);
    }
    if (!(regb & 0x02) && (hour & 0x80)) hour = (uint8_t)(((hour & 0x7F) + 12) % 24);
    int y = 2000 + year;
    g_boot_epoch = days_from_civil(y, mon, day) * 86400 + hour * 3600u + min * 60u + sec;
    g_boot_epoch -= kern::uptime_ms() / 1000;
    LOG("rtc", "%04d-%02u-%02u %02u:%02u:%02u UTC", y, mon, day, hour, min, sec);
}

uint64_t now() { return g_boot_epoch + kern::uptime_ms() / 1000; }

void set(uint64_t secs) { g_boot_epoch = secs - kern::uptime_ms() / 1000; }

} // namespace dev::rtc
