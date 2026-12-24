// SD card on the Raspberry Pi's Arasan SDHCI controller ("brcm,bcm2835-sdhci", the EMMC block
// at bus address 0x7E300000), in programmed I/O through the data port.
//
// The controller only tolerates 32-bit register accesses, so the 16-bit SDHCI registers are
// written in pairs (block size + count, transfer mode + command). The card's GPIO pins 48-53
// are switched to ALT3 so it is wired to this controller rather than to the SDHOST one the
// firmware prefers.
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "core/log.h"
#include "drivers/block.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "sched/sync.h"

namespace arch {
namespace {

enum : uint32_t {
    ARG2 = 0x00, BLKSIZECNT = 0x04, ARG1 = 0x08, CMDTM = 0x0C, RESP0 = 0x10, RESP1 = 0x14, RESP2 = 0x18,
    RESP3 = 0x1C, DATA = 0x20, STATUS = 0x24, CONTROL0 = 0x28, CONTROL1 = 0x2C, INTERRUPT = 0x30,
    IRPT_MASK = 0x34, IRPT_EN = 0x38, CAPS = 0x40, SLOTISR_VER = 0xFC,
};
// STATUS
constexpr uint32_t ST_CMD_INHIBIT = 1u << 0, ST_DAT_INHIBIT = 1u << 1;
// INTERRUPT
constexpr uint32_t INT_CMD_DONE = 1u << 0, INT_DATA_DONE = 1u << 1, INT_WRITE_RDY = 1u << 4, INT_READ_RDY = 1u << 5,
                   INT_ERR = 1u << 15;
// CONTROL1
constexpr uint32_t C1_CLK_INTLEN = 1u << 0, C1_CLK_STABLE = 1u << 1, C1_CLK_EN = 1u << 2, C1_SRST_HC = 1u << 24,
                   C1_SRST_CMD = 1u << 25, C1_SRST_DATA = 1u << 26;
// CMDTM: transfer mode (low half) and command (high half)
constexpr uint32_t TM_BLKCNT_EN = 1u << 1, TM_AUTO_CMD12 = 1u << 2, TM_READ = 1u << 4, TM_MULTI = 1u << 5;
constexpr uint32_t RSP_NONE = 0, RSP_136 = 1u << 16, RSP_48 = 2u << 16, RSP_48B = 3u << 16, CMD_CRC = 1u << 19,
                   CMD_IDX = 1u << 20, CMD_DATA = 1u << 21;
constexpr uint32_t R1 = RSP_48 | CMD_CRC | CMD_IDX, R1B = RSP_48B | CMD_CRC | CMD_IDX, R2 = RSP_136 | CMD_CRC,
                   R3 = RSP_48, R6 = R1, R7 = R1;

constexpr uint32_t MAX_BLOCKS = 1024;   // per command

struct Sd {
    volatile uint32_t* r;
    uint32_t base_hz;
    uint32_t rca;
    bool ccs;        // block-addressed (SDHC/SDXC)
    uint32_t resp[4];
    sched::Mutex lock;
    dev::BlockDevice bd;
};

Sd g_sd;

inline uint32_t rd(uint32_t off) { return g_sd.r[off / 4]; }
inline void wr(uint32_t off, uint32_t v) { g_sd.r[off / 4] = v; }

// Spin until (reg & mask) == want, at most `us` microseconds.
bool wait_reg(uint32_t off, uint32_t mask, uint32_t want, uint32_t us) {
    for (uint32_t t = 0; t < us; t++) {
        if ((rd(off) & mask) == want) return true;
        udelay(1);
    }
    return (rd(off) & mask) == want;
}

void reset_lines(uint32_t bits) {
    wr(CONTROL1, rd(CONTROL1) | bits);
    wait_reg(CONTROL1, bits, 0, 100000);
}

// Wait for any of `bits` (or an error) in INTERRUPT; returns 0, or -1 on error / timeout.
int wait_int(uint32_t bits, uint32_t us) {
    for (uint32_t t = 0;; t++) {
        uint32_t s = rd(INTERRUPT);
        if (s & (INT_ERR | 0xFFFF0000u)) {
            wr(INTERRUPT, s);
            return -1;
        }
        if (s & bits) {
            wr(INTERRUPT, s & bits);
            return 0;
        }
        if (t >= us) return -1;
        udelay(1);
    }
}

int command(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t tm = 0, uint32_t blocks = 0) {
    bool busy = (flags & RSP_48B) == RSP_48B || (flags & CMD_DATA);
    if (!wait_reg(STATUS, ST_CMD_INHIBIT | (busy ? ST_DAT_INHIBIT : 0), 0, 500000)) return -1;
    wr(INTERRUPT, 0xFFFFFFFFu);
    if (flags & CMD_DATA) wr(BLKSIZECNT, 512 | (blocks << 16));
    wr(ARG1, arg);
    wr(CMDTM, (idx << 24) | flags | tm);
    if (wait_int(INT_CMD_DONE, 1000000) < 0) {
        reset_lines(C1_SRST_CMD);
        return -1;
    }
    for (int i = 0; i < 4; i++) g_sd.resp[i] = rd(RESP0 + 4 * i);
    if ((flags & RSP_48B) == RSP_48B && !(flags & CMD_DATA) && wait_int(INT_DATA_DONE, 1000000) < 0) return -1;
    return 0;
}

int app_command(uint32_t idx, uint32_t arg, uint32_t flags) {
    if (command(55, g_sd.rca << 16, R1) < 0) return -1;
    return command(idx, arg, flags);
}

// SD clock = base / (2 * div), 10-bit divider (SDHCI 3.0); div 0 means base.
void set_clock(uint32_t hz) {
    wait_reg(STATUS, ST_CMD_INHIBIT | ST_DAT_INHIBIT, 0, 100000);
    uint32_t c1 = rd(CONTROL1) & ~(C1_CLK_EN | 0xFFC0u);
    wr(CONTROL1, c1);
    udelay(10);
    uint32_t div = (g_sd.base_hz + 2 * hz - 1) / (2 * hz);
    if (div > 0x3FF) div = 0x3FF;
    c1 |= ((div & 0xFF) << 8) | (((div >> 8) & 3) << 6) | C1_CLK_INTLEN | (0xEu << 16);   // max data timeout
    wr(CONTROL1, c1);
    wait_reg(CONTROL1, C1_CLK_STABLE, C1_CLK_STABLE, 100000);
    wr(CONTROL1, c1 | C1_CLK_EN);
    udelay(10);
}

int transfer(uint64_t lba, uint32_t count, void* buf, bool write) {
    uint32_t arg = g_sd.ccs ? (uint32_t)lba : (uint32_t)(lba * 512);
    uint32_t tm = (write ? 0 : TM_READ) | (count > 1 ? TM_BLKCNT_EN | TM_AUTO_CMD12 | TM_MULTI : 0);
    uint32_t idx = write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17);
    if (command(idx, arg, R1 | CMD_DATA, tm, count) < 0) return -1;
    uint32_t* p = (uint32_t*)buf;
    for (uint32_t b = 0; b < count; b++) {
        if (wait_int(write ? INT_WRITE_RDY : INT_READ_RDY, 1000000) < 0) goto fail;
        if (write)
            for (int i = 0; i < 128; i++) wr(DATA, p[i]);
        else
            for (int i = 0; i < 128; i++) p[i] = rd(DATA);
        p += 128;
    }
    if (wait_int(INT_DATA_DONE, 2000000) < 0) goto fail;
    return 0;
fail:
    reset_lines(C1_SRST_CMD | C1_SRST_DATA);
    return -1;
}

int rw(dev::BlockDevice*, uint64_t lba, uint32_t count, void* buf, bool write) {
    sched::MutexGuard g(g_sd.lock);
    // PIO moves 32-bit words; a misaligned buffer goes through an aligned bounce block.
    alignas(4) static uint8_t bounce[512];
    uint8_t* p = (uint8_t*)buf;
    while (count) {
        if ((uintptr_t)p & 3) {
            if (write) memcpy(bounce, p, 512);
            if (transfer(lba, 1, bounce, write) < 0) return -1;
            if (!write) memcpy(p, bounce, 512);
            lba++, count--, p += 512;
            continue;
        }
        uint32_t n = count < MAX_BLOCKS ? count : MAX_BLOCKS;
        if (transfer(lba, n, p, write) < 0) return -1;
        lba += n, count -= n, p += 512ull * n;
    }
    return 0;
}

int sd_read(dev::BlockDevice* d, uint64_t lba, uint32_t count, void* buf) { return rw(d, lba, count, buf, false); }
int sd_write(dev::BlockDevice* d, uint64_t lba, uint32_t count, const void* buf) { return rw(d, lba, count, (void*)buf, true); }

// Capacity in 512-byte sectors from the CSD. The controller drops the CRC byte, so CSD bit n
// is response bit n - 8.
uint64_t csd_sectors(const uint32_t* r) {
    auto bits = [r](int hi, int lo) {   // CSD bit numbers
        uint64_t v = 0;
        for (int b = hi; b >= lo; b--) v = (v << 1) | ((r[(b - 8) / 32] >> ((b - 8) % 32)) & 1);
        return v;
    };
    if (bits(127, 126) == 1) return (bits(69, 48) + 1) * 1024;   // CSD 2.0: units of 512 KiB
    uint64_t bytes = (bits(73, 62) + 1) << (bits(49, 47) + 2) << bits(83, 80);
    return bytes / 512;
}

bool card_init() {
    command(0, 0, RSP_NONE);
    bool v2 = command(8, 0x1AA, R7) == 0 && (g_sd.resp[0] & 0xFFF) == 0x1AA;
    uint32_t ocr = 0;
    for (int i = 0; i < 1000; i++) {   // up to ~1 s
        if (app_command(41, 0x00FF8000u | (v2 ? 0x40000000u : 0), R3) < 0) return false;
        ocr = g_sd.resp[0];
        if (ocr & 0x80000000u) break;
        udelay(1000);
    }
    if (!(ocr & 0x80000000u)) return false;
    g_sd.ccs = (ocr & 0x40000000u) != 0;
    if (command(2, 0, R2) < 0 || command(3, 0, R6) < 0) return false;
    g_sd.rca = g_sd.resp[0] >> 16;
    if (command(9, g_sd.rca << 16, R2) < 0) return false;
    g_sd.bd.sectors = csd_sectors(g_sd.resp);
    if (command(7, g_sd.rca << 16, R1B) < 0) return false;
    if (!g_sd.ccs && command(16, 512, R1) < 0) return false;
    if (app_command(6, 2, R1) == 0) wr(CONTROL0, rd(CONTROL0) | 2);   // 4-bit bus
    return true;
}

} // namespace

void sdhci_init() {
    fdt::Node n;
    uint64_t base, size;
    if (!fdt::find_compatible("brcm,bcm2835-sdhci", 0, &n) || !fdt::okay(n) || !fdt::reg(n, 0, &base, &size)) return;
    for (int pin = 48; pin <= 53; pin++) rpi_gpio_function(pin, 7);   // ALT3: SD card -> EMMC
    rpi_set_power(0, true);
    g_sd.r = (volatile uint32_t*)mm::map_mmio(base, 0x100);
    g_sd.base_hz = rpi_clock_rate(1);
    if (!g_sd.base_hz) g_sd.base_hz = ((rd(CAPS) >> 8) & 0xFF) * 1000000u;
    if (!g_sd.base_hz) g_sd.base_hz = 100000000u;

    reset_lines(C1_SRST_HC);
    wr(CONTROL0, (rd(CONTROL0) & ~0xFFFu) | 0xF00);   // 3.3 V bus power, 1-bit bus
    wr(IRPT_EN, 0);                                   // polled
    wr(IRPT_MASK, 0xFFFFFFFFu);
    wr(INTERRUPT, 0xFFFFFFFFu);
    set_clock(400000);
    if (!card_init()) {
        LOG("sd", "controller at %lx (SDHCI %u, base clock %u MHz): no card", base, (rd(SLOTISR_VER) >> 16) & 0xFF,
            g_sd.base_hz / 1000000);
        return;
    }
    set_clock(25000000);
    kern::ksnprintf(g_sd.bd.name, sizeof g_sd.bd.name, "mmcblk0");
    g_sd.bd.read = sd_read;
    g_sd.bd.write = sd_write;
    LOG("sd", "mmcblk0: %s card, %lu MiB, rca %x, base clock %u MHz", g_sd.ccs ? "SDHC/SDXC" : "SDSC",
        g_sd.bd.sectors / 2048, g_sd.rca, g_sd.base_hz / 1000000);
    dev::block_register(&g_sd.bd);
}

} // namespace arch
