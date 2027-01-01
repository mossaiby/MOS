// Sony Xperia TX (LT29i, Qualcomm MSM8960): the parts of the board MOS needs before it has a
// screen. The phone's Krait CPU has no ARM generic timer, so the KPSS timer block gives the
// system counter (the debug timer, DGT: 27 MHz / 4, free-running) and the tick (general-purpose
// timer 0 at 32768 Hz, clearing on match, PPI 18: the event timer Linux's qcom-timer uses). Watchdog 0 restarts the phone if MOS stops ticking, and the PMIC's
// vibrator reports how far the boot got (docs/ARMV7.md, stage 6):
//
//   restart after ~30 s              hung (the watchdog; the screen's log tells where)
//   3 long buzzes, restart           the KPSS debug timer does not count
//   1 short buzz                     the tick timer does not count (boot goes on)
//   2 short buzzes                   it counts, but the GIC never sees its interrupt
//   2 long buzzes, restart           kernel panic (or failed kernel tests)
//   3 short buzzes, restart          the kernel tests passed (the "test" command line)
//
// A normal boot is silent (it used to buzz at each stage, before the phone had a screen).
//
// Once the tick runs, a restart asks the boot loader for fastboot (as "reboot bootloader").
//
// Register layouts from Linux 3.4 (arch/arm/mach-msm: timer.c, msm_watchdog.c, restart.c;
// drivers/platform/msm/ssbi.c, drivers/input/misc/pm8xxx-vibrator.c), as in boot/lt29i/probe.c.
// Nothing here writes to the eMMC.
#include "arch/arch.h"
#include "arch/arm/fdt.h"
#include "arch/arm/platform.h"
#include "core/kernel.h"
#include "core/log.h"
#include "drivers/block.h"
#include "drivers/display.h"
#include "drivers/input.h"
#include "ipc/ipc.h"
#include <mos/gui.h>
#include <mos/ipc.h>
#include <mos/syscall.h>
#include "core/time.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "sched/sync.h"

void lt29i_usb();         // lt29i_usb.cpp: the USB port as a serial device
bool usb_configured();
bool usb_host_seen();

// A touch from the PC (tools/mos-input.ps1, over the USB serial port): while it is held, the
// touch thread takes it in place of the chip's report.
static volatile bool g_inj_on, g_inj_down;
static volatile uint32_t g_inj_x, g_inj_y;
void touch_inject(bool down, uint32_t x, uint32_t y) {
    g_inj_x = x;
    g_inj_y = y;
    g_inj_down = down;
    g_inj_on = true;
}

namespace arch {

volatile uint32_t* g_kpss_count;   // CPU 0's view of the DGT count; null: generic timer

namespace {

constexpr uint64_t KPSS_PHYS = 0x0200a000, SSBI_PHYS = 0x00500000;
constexpr uint64_t TLMM_PHYS = 0x00800000, IMEM_PHYS = 0x2a03f000;
constexpr uint32_t PSHOLD = 0x820;                   // TLMM: 0 drops PS_HOLD, the PMIC acts
constexpr uint32_t RESTART_REASON = 0x65c;           // IMEM: read by the boot loader
constexpr uint32_t REASON_BOOTLOADER = 0x77665500;   // "reboot bootloader": back to fastboot
constexpr uint64_t RAMCON_PHYS = 0xbffe0000, RAMCON_SIZE = 0x20000;   // Linux's ram_console
constexpr uint32_t REASON_NORMAL = 0x776655aa;     // a plain restart: back to the installed system
constexpr uint32_t PON_CTRL_1 = 0x01c;               // PM8921: bit 3 = reset (not power off) on
constexpr uint32_t PON_RESET = 0x08 | 0x10 | 0xe0;   // PS_HOLD low; USB power, pull-ups as Linux
constexpr uint32_t CPU0_VIEW = 0x80000;             // the block's per-CPU view -> CPU 0's
constexpr uint32_t GPT_MATCH = 0x04, GPT_COUNT = 0x08, GPT_EN = 0x0c, GPT_CLEAR = 0x10;
constexpr uint32_t TIMER_EN = 1, TIMER_CLR_ON_MATCH = 2;
constexpr uint32_t DGT_MATCH = 0x24, DGT_COUNT = 0x28, DGT_EN = 0x2c, DGT_CLEAR = 0x30, DGT_CLK_CTL = 0x34;
constexpr uint32_t WDT0_RST = 0x38, WDT0_EN = 0x40, WDT0_BARK = 0x4c, WDT0_BITE = 0x5c;
constexpr uint32_t SLEEP_HZ = 32768;                 // the watchdog's clock
constexpr int IRQ_GPT = 18;                          // PPI 2
constexpr uint32_t VIB_DRV = 0x4a;                   // PM8921 register: level in bits 7:3

volatile uint8_t* g_kpss;      // banked view (this CPU's timers)
volatile uint8_t* g_kpss0;     // CPU 0's view: the counter, watchdog 0
volatile uint8_t* g_ssbi;
volatile uint8_t* g_tlmm;      // null until kpss_timer_start
volatile uint8_t* g_imem;
int g_vib_base = -1;
uint64_t g_count_state;        // high word: wraps of the 32-bit count; low word: the last count
uint32_t g_ticks;
InterruptHandler g_tick;
volatile bool g_pet = true;    // the tick keeps the watchdog from biting

uint32_t rd(volatile uint8_t* b, uint32_t off) { return mmio_read32(b + off); }
void wr(volatile uint8_t* b, uint32_t off, uint32_t v) { mmio_write32(b + off, v); }

// restart the watchdog: it resets the chip after `ticks` of the 32 kHz sleep clock (at most 0xfffff)
void wdt_arm(uint32_t ticks) {
    wr(g_kpss0, WDT0_EN, 0);
    wr(g_kpss0, WDT0_RST, 1);
    wr(g_kpss0, WDT0_BARK, 0xfffff);     // the bark (an interrupt) after the bite: never
    wr(g_kpss0, WDT0_BITE, ticks);
    wr(g_kpss0, WDT0_EN, 1);
}

int ssbi(uint32_t cmd);
void ramcon_seal();
bool g_panic_restart;           // a panic restarts into the installed system (its last_kmsg)

// As Linux's "reboot bootloader": the PMIC set to restart (not power off) when PS_HOLD drops,
// the boot loader told to stay in fastboot, then PS_HOLD dropped. The watchdog is the fallback
// (before kpss_timer_start, or if PS_HOLD does nothing): it may power the phone off instead.
[[noreturn]] void restart() {
    cli();
    if (g_kpss0) wr(g_kpss0, WDT0_EN, 0);
    if (g_tlmm && g_imem) {
        int v = ssbi((1u << 24) | (PON_CTRL_1 << 8));
        if (v >= 0) ssbi((PON_CTRL_1 << 8) | (uint32_t)(v | PON_RESET));
        ramcon_seal();
        wr(g_imem, RESTART_REASON, g_panic_restart ? REASON_NORMAL : REASON_BOOTLOADER);
        dsb_sy();
        wr(g_tlmm, PSHOLD, 0);
        udelay(1000000);
    }
    if (g_kpss0) wdt_arm(SLEEP_HZ / 2);
    halt_forever();
}

// one PMIC register access through the SSBI arbiter: -1 on timeout or denial, else the read data
int ssbi(uint32_t cmd) {
    if (!g_ssbi) return -1;
    wr(g_ssbi, 0x0, cmd);
    for (int n = 0; n < 100000; n++) {
        uint32_t st = rd(g_ssbi, 0x4);
        if (st & (1u << 26)) return -1;          // TRANS_DENIED
        if (st & (1u << 27)) return (int)(st & 0xff);   // TRANS_DONE
    }
    return -1;
}
void vib(bool on) {
    if (g_vib_base >= 0) ssbi((VIB_DRV << 8) | (uint32_t)(g_vib_base | (on ? 31 << 3 : 0)));   // 3.1 V
}
void buzz(uint32_t on_ms, uint32_t off_ms) {
    vib(true);
    udelay(on_ms * 1000ull);
    vib(false);
    udelay(off_ms * 1000ull);
}
void buzzes(int n, uint32_t on_ms) {
    while (n--) buzz(on_ms, 400);
    udelay(800000);
}

// a crude wait for when the counter is not usable
void spin(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) asm volatile("" ::: "memory");
}

void kpss_irq(InterruptFrame* f) {
    kpss_counter();                              // keeps the 64-bit count current
    if (arch::this_cpu()->id == 0 && ++g_ticks % kern::TIMER_HZ == 0 && g_pet) wr(g_kpss0, WDT0_RST, 1);
    if (g_tick) g_tick(f);
}

// ---- the RAM console: Linux's persistent_ram format (drivers/staging/android/persistent_ram.c),
// so the installed system shows what MOS logged as /proc/last_kmsg after a warm restart.
// A linear log (start = size = bytes written) with Reed-Solomon parity as Linux's defaults:
// 128-byte blocks, 16 parity bytes, GF(2^8) polynomial 0x11d, first root 0, primitive 1.
struct RamCon {
    uint32_t sig, start, size;
    uint8_t data[];
};
constexpr uint32_t RC_SIG = 0x43474244;          // "DBGC"
constexpr int RS_NN = 255, RS_ROOTS = 16, RC_BLOCK = 128;
volatile RamCon* g_rc;
uint32_t g_rc_cap, g_rc_len, g_rc_sealed;        // data bytes, bytes written, bytes with parity
uint32_t g_rc_blocks;                            // parity blocks, as Linux counts them
volatile uint8_t* g_rc_par;                      // the blocks' parity, then the header's
uint8_t g_alpha[RS_NN + 1], g_index[RS_NN + 1], g_gen[RS_ROOTS + 1];

int rs_mod(int x) {
    while (x >= RS_NN) x -= RS_NN;
    return x;
}
void rs_init() {
    int sr = 1;
    for (int i = 0; i < RS_NN; i++) {
        g_index[sr] = (uint8_t)i;
        g_alpha[i] = (uint8_t)sr;
        sr <<= 1;
        if (sr & 0x100) sr ^= 0x11d;
        sr &= RS_NN;
    }
    g_index[0] = RS_NN;
    g_alpha[RS_NN] = 0;
    uint8_t g[RS_ROOTS + 1] = {1};
    for (int i = 0, root = 0; i < RS_ROOTS; i++, root++) {
        g[i + 1] = 1;
        for (int j = i; j > 0; j--)
            g[j] = g[j] ? (uint8_t)(g[j - 1] ^ g_alpha[rs_mod(g_index[g[j]] + root)]) : g[j - 1];
        g[0] = g_alpha[rs_mod(g_index[g[0]] + root)];
    }
    for (int i = 0; i <= RS_ROOTS; i++) g_gen[i] = g_index[g[i]];
}
void rs_encode(const volatile uint8_t* d, int len, volatile uint8_t* out) {
    uint8_t par[RS_ROOTS] = {};
    for (int i = 0; i < len; i++) {
        int fb = g_index[d[i] ^ par[0]];
        if (fb != RS_NN)
            for (int j = 1; j < RS_ROOTS; j++) par[j] ^= g_alpha[rs_mod(fb + g_gen[RS_ROOTS - j])];
        for (int j = 0; j < RS_ROOTS - 1; j++) par[j] = par[j + 1];
        par[RS_ROOTS - 1] = fb != RS_NN ? g_alpha[rs_mod(fb + g_gen[0])] : 0;
    }
    for (int j = 0; j < RS_ROOTS; j++) out[j] = par[j];
}
// parity for the blocks written since the last seal, and the header
void ramcon_seal() {
    if (!g_rc) return;
    g_rc->start = g_rc_len;                       // the next write position (no wrap: linear)
    g_rc->size = g_rc_len;
    for (uint32_t b = g_rc_sealed / RC_BLOCK; b * RC_BLOCK < g_rc_len; b++) {
        uint32_t n = g_rc_cap - b * RC_BLOCK < (uint32_t)RC_BLOCK ? g_rc_cap - b * RC_BLOCK : RC_BLOCK;
        rs_encode(g_rc->data + b * RC_BLOCK, (int)n, g_rc_par + b * RS_ROOTS);
    }
    g_rc_sealed = g_rc_len & ~(RC_BLOCK - 1u);
    rs_encode((const volatile uint8_t*)g_rc, 12, g_rc_par + g_rc_blocks * RS_ROOTS);
}
void ramcon_putc(char c) {
    if (g_rc_len >= g_rc_cap) return;            // full: keep the start of the boot
    g_rc->data[g_rc_len++] = (uint8_t)c;
    if (c == '\n') ramcon_seal();
}
// Uncached (device) mapping: what is written is in RAM when the chip resets.
void ramcon_attach() {
    g_rc = (volatile RamCon*)mm::map_mmio(RAMCON_PHYS, RAMCON_SIZE);
    rs_init();
    uint32_t cap = RAMCON_SIZE - 12;
    int blocks = (int)((cap - RS_ROOTS + RC_BLOCK + RS_ROOTS - 1) / (RC_BLOCK + RS_ROOTS));
    cap -= (uint32_t)(blocks + 1) * RS_ROOTS;
    g_rc_cap = cap;
    g_rc_blocks = (uint32_t)blocks;
    g_rc_par = g_rc->data + cap;
    g_rc->sig = RC_SIG;
    g_rc_len = g_rc_sealed = 0;
    for (uint32_t i = 0; i < cap; i++) g_rc->data[i] = 0;
    ramcon_seal();
    kern::log_set_mirror(ramcon_putc);
}

// The panel's power-on, as Linux's board-blue-display.c: L8 2.85 V (VCI), L29 1.8 V (VDDIO), the
// pins set up (LCD_PWR_EN low, MLCD_RESET_N a CMOS output from S4), 10 ms, a reset pulse, 10 ms,
// L2 1.2 V (the DSI PLL), then LCD_PWR_EN high and 50 ms. Returns the vendor pin (GPIO 66:
// 1 Samsung, 0 Renesas). The LDO control: bit 7 on, bit 6 pull-down, bits 4:0 the coarse step.
int panel_power_on() {
    ssbi((0x0BD << 8) | 0x80 | (2 << 4) | 0x08);   // L8 bank 2: normal range, no fine step
    ssbi((0x0BC << 8) | 0xC0 | 27);                // 1.5 V + 54 x 25 mV = 2.85 V, on
    ssbi((0x0E7 << 8) | 0x80 | (2 << 4) | 0x08);
    ssbi((0x0E6 << 8) | 0xC0 | 6);                 // 1.5 V + 12 x 25 mV = 1.8 V, on
    auto tl = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS + 0x1000, 0x1000);
    wr(tl, 0x244, 0);                              // GPIO 36 low, an output
    wr(tl, 0x240, 0x200);
    static const uint8_t g43[] = {0x85, 0x98, 0xAA, 0xBC, 0xC0, 0xD8};
    for (uint8_t b : g43) ssbi((0x17A << 8) | b);
    udelay(10000);
    ssbi((0x17A << 8) | 0x98);                     // reset: low, then high
    ssbi((0x17A << 8) | 0x99);
    udelay(10000);
    ssbi((0x0B0 << 8) | 0xC0 | 0x12);              // L2: 0.75 V + 36 x 12.5 mV = 1.2 V, on
    wr(tl, 0x244, 2);                              // LCD_PWR_EN high
    udelay(50000);
    LOG("pwr", "gpio66 cfg %x", rd(tl, 0x420));     // as the boot loader left it (an input)
    return (int)(rd(tl, 0x424) & 1);
}

// ---- the display: MDP 4.2 DMA_P -> the DSI video engine -> DSI 1 (4 lanes) -> the TMD MDW30
// (Renesas R63306, 720x1280 RGB888 video mode). As Linux's msm_dss_io_8960.c, mipi_dsi_host.c and
// mdp4_overlay_dsi_video.c with the data of the panel's "id_1e" variant (mipi_tmd_mdw30.c).
constexpr uint64_t MMCC_PHYS = 0x04000000, DSI_PHYS = 0x04700000, MDP_PHYS = 0x05100000;
constexpr uint64_t SFPB_PHYS = 0x05700000;
constexpr uint32_t FB_W = 720, FB_H = 1280;
constexpr uint32_t HBP = 45, HFP = 156, HPW = 3, VBP = 3, VFP = 9, VPW = 4;
volatile uint8_t *g_mmcc, *g_dsi, *g_mdp;
volatile uint32_t* g_cmd;
uint64_t g_cmd_phys;

void dcache_clean(const volatile void* p, size_t n) {
    for (uintptr_t a = (uintptr_t)p & ~63u; a < (uintptr_t)p + n; a += 64)
        asm volatile("mcr p15, 0, %0, c7, c14, 1" ::"r"(a) : "memory");   // DCCIMVAC
    asm volatile("dsb sy" ::: "memory");
}

// One short packet by command DMA (the header word; the last packet of the transfer).
bool dsi_tx(uint32_t hdr) {
    g_cmd[0] = hdr | (1u << 31);
    dcache_clean(g_cmd, 4);
    wr(g_dsi, 0x10c, rd(g_dsi, 0x10c) | 1);        // clear a stale CMD_DMA_DONE
    wr(g_dsi, 0x044, (uint32_t)g_cmd_phys);
    wr(g_dsi, 0x048, 4);
    asm volatile("dsb sy" ::: "memory");
    wr(g_dsi, 0x08c, 1);                           // trigger
    for (int i = 0; i < 20000; i++) {
        if (rd(g_dsi, 0x10c) & 1) {
            wr(g_dsi, 0x10c, rd(g_dsi, 0x10c) | 1);
            return true;
        }
        udelay(10);
    }
    LOG("dsp", "dma timeout hdr %x status %x ack %x", hdr, rd(g_dsi, 0x004), rd(g_dsi, 0x064));
    return false;
}
uint32_t gen_write2(uint8_t a, uint8_t b) { return (0x23u << 16) | ((uint32_t)b << 8) | a; }
uint32_t dcs_write(uint8_t c) { return (0x05u << 16) | c; }

void display_status(const char* when) {
    LOG("dsp", "%s: dsi ctrl %x status %x fifo %x intr %x ack %x timeout %x dln0 %x", when,
        rd(g_dsi, 0x000), rd(g_dsi, 0x004), rd(g_dsi, 0x008), rd(g_dsi, 0x10c), rd(g_dsi, 0x064),
        rd(g_dsi, 0x0bc), rd(g_dsi, 0x0b0));
    LOG("dsp", "%s: mdp status %x intr %x dma_p %x video_en %x", when, rd(g_mdp, 0x18),
        rd(g_mdp, 0x54), rd(g_mdp, 0x90000), rd(g_mdp, 0xe0000));
}

bool display_on() {
    auto& m = g_mmcc;
    m = (volatile uint8_t*)mm::map_mmio(MMCC_PHYS, 0x1000);
    g_dsi = (volatile uint8_t*)mm::map_mmio(DSI_PHYS, 0x1000);
    g_mdp = (volatile uint8_t*)mm::map_mmio(MDP_PHYS, 0x100000);
    auto sfpb = (volatile uint8_t*)mm::map_mmio(SFPB_PHYS, 0x1000);
    LOG("dsp", "ahb %x maxi %x gfs %x mdp cc %x ns %x", rd(m, 0x008), rd(m, 0x018), rd(m, 0x190),
        rd(m, 0x0c0), rd(m, 0x0d0));

    // MDP core clock: 128 MHz, PLL8 / 3 (M/N 1/3, dual edge), the same in both banks; the LUT clock.
    wr(m, 0x0c4, 0x1fc);
    wr(m, 0x0c8, 0x1fc);
    wr(m, 0x0d0, 0x3f7f4012);
    wr(m, 0x0c0, (rd(m, 0x0c0) & 0x80000000u) | 0x5a5);
    wr(m, 0x16c, rd(m, 0x16c) | 1);
    // The MDP power rail (footswitch): on, then unclamped, the core held in reset meanwhile.
    uint32_t gfs = rd(m, 0x190);
    if ((gfs & 0x120) != 0x100) {
        wr(m, 0x210, rd(m, 0x210) | (1u << 21));
        udelay(10);
        wr(m, 0x190, gfs | 0x100);
        udelay(10);
        wr(m, 0x190, (gfs | 0x100) & ~0x20u);
        udelay(10);
        wr(m, 0x210, rd(m, 0x210) & ~(1u << 21));
        udelay(10);
    }
    LOG("dsp", "mdp clock cc %x gfs %x; hw rev %x", rd(m, 0x0c0), rd(m, 0x190), rd(g_mdp, 0));

    // DSI PHY (as mipi_dsi_phy_init), the phy_db of the MDW30 with the 12 56 81 72 ID (mipi_tmd_mdw30.c).
    static const uint8_t timing[12] = {0x7b, 0x1b, 0x12, 0x00, 0x40, 0x49, 0x17, 0x1e, 0x1e, 0x03, 0x04, 0xa0};
    static const uint8_t ctrl[4] = {0x5f, 0x00, 0x00, 0x10};
    static const uint8_t strength[3] = {0xff, 0x00, 0x06};
    static const uint8_t reg[5] = {0x03, 0x0a, 0x04, 0x00, 0x20};
    static const uint8_t pll[20] = {0x00, 0x9e, 0x31, 0xd9, 0x00, 0x50, 0x48, 0x63, 0x41, 0x0f,
                                    0x03, 0x00, 0x14, 0x03, 0x00, 0x02, 0x00, 0x20, 0x00, 0x01};
    auto d = g_dsi;
    wr(sfpb, 0x058, rd(sfpb, 0x058) | 0x1800);     // MMSS AHB arbiter: masters 0 and 1
    wr(d, 0x214, 0x050);                           // PLL ctrl 5: on
    wr(d, 0x128, 1);                               // PHY software reset
    wr(d, 0x128, 0);
    static const uint32_t reg0[5] = {3, 1, 1, 0, 0x100};
    for (int i = 0; i < 5; i++) wr(d, 0x500 + 4 * i, reg0[i]);
    wr(d, 0x4b0, 4);                               // LDO
    for (int i = 0; i < 3; i++) wr(d, 0x480 + 4 * i, strength[i]);
    for (int i = 0; i < 4; i++) wr(d, 0x470 + 4 * i, ctrl[i]);
    for (int i = 0; i < 5; i++) wr(d, 0x500 + 4 * i, reg[i]);
    wr(d, 0x518, 3);                               // calibration
    wr(d, 0x534, 0);
    wr(d, 0x53c, 0x5a);
    wr(d, 0x544, 0x10);
    wr(d, 0x548, 1);
    wr(d, 0x538, 1);
    wr(d, 0x528, 1);
    udelay(5000);
    wr(d, 0x528, 0);
    int cal = 0;
    while ((rd(d, 0x550) & 0x10) && cal < 5000) { udelay(1); cal++; }
    for (int i = 0; i < 4; i++) {                  // data lanes
        uint32_t o = 0x300 + 0x40 * i;
        wr(d, o, 0x80); wr(d, o + 4, 0x45); wr(d, o + 8, 0); wr(d, o + 0xc, 0);
        wr(d, o + 0x14, 1); wr(d, o + 0x18, 0x66);
    }
    wr(d, 0x400, 0x40); wr(d, 0x404, 0x67); wr(d, 0x408, 0); wr(d, 0x40c, 0);   // clock lane
    wr(d, 0x414, 1); wr(d, 0x418, 0x88);
    wr(d, 0x49c, 0x0f); wr(d, 0x490, 3); wr(d, 0x48c, 3); wr(d, 0x49c, 0);       // BIST
    for (int i = 1; i < 20; i++) wr(d, 0x200 + 4 * i, pll[i]);
    // 431 MHz bit clock: VCO 862 MHz from 27 MHz (ref div 27, feedback 862), bit / 2, byte / 16,
    // the DSI core clock / 4 (215.5 MHz), the pixel clock that / 3 (71.8 MHz).
    wr(d, 0x204, 0xae);
    wr(d, 0x208, (rd(d, 0x208) & ~7u) | 1);
    wr(d, 0x20c, (rd(d, 0x20c) & ~0x3fu) | 26);
    wr(d, 0x220, (rd(d, 0x220) & ~0xfu) | 1);
    wr(d, 0x224, 15);
    wr(d, 0x228, 3);
    wr(d, 0x200, pll[0]);
    for (int i = 0; i < 12; i++) wr(d, 0x440 + 4 * i, timing[i]);
    wr(d, 0x200, rd(d, 0x200) | 1);                // the PLL on
    int lock = 0;
    while (!(rd(d, 0x280) & 1) && lock < 100000) { udelay(1); lock++; }
    LOG("dsp", "phy cal %d busy %x; pll %s after %d us", cal, rd(d, 0x550) & 0x10,
        (rd(d, 0x280) & 1) ? "locked" : "NOT locked", lock);
    if (!(rd(d, 0x280) & 1)) return false;
    // The clocks from the PLL: pixel (/3), DSI core (/1), byte (/1), escape (/2).
    wr(m, 0x138, 0x2003); wr(m, 0x130, 5);
    wr(m, 0x054, 0x0003); wr(m, 0x04c, 5);
    wr(m, 0x0b0, 0x0001); wr(m, 0x090, 5);
    wr(m, 0x11c, 0x1000); wr(m, 0x0cc, 5);
    wr(d, 0x114, 1);                               // DSI soft reset
    wr(d, 0x114, 0);
    // Video timing (MDP 4.1 and later: the totals less one).
    wr(d, 0x020, ((HPW + HBP + FB_W) << 16) | (HPW + HBP));
    wr(d, 0x024, ((VPW + VBP + FB_H) << 16) | (VPW + VBP));
    wr(d, 0x028, ((VPW + VBP + FB_H + VFP - 1) << 16) | (HPW + HBP + FB_W + HFP - 1));
    wr(d, 0x02c, HPW << 16);
    wr(d, 0x030, 0);
    wr(d, 0x034, VPW << 16);
    // Host (mipi_dsi_host_init): pulse mode, BLLP/EOF power stop, non-burst sync events, RGB888.
    wr(d, 0x00c, (1u << 28) | (1u << 15) | (1u << 12) | (1u << 8) | (3u << 4));
    wr(d, 0x01c, 0);                               // RGB order (MDP 4.2)
    wr(d, 0x038, 0x14000000);                      // command DMA: embedded, low power
    wr(d, 0x080, 0x44);                            // software triggers, stream 0
    wr(d, 0x0ac, 0);                               // no lane swap
    wr(d, 0x0c0, (0x04 << 8) | 0x1b);              // t_clk_post, t_clk_pre
    wr(d, 0x0c8, 1);                               // append EOT
    wr(d, 0x108, 0x13ff37e0);
    wr(d, 0x10c, (1u << 25) | (1u << 9) | (1u << 1));
    wr(d, 0x118, 0x23f);                           // DSI clocks
    wr(d, 0x000, 0x1f5);                           // 4 lanes, command mode, on
    display_status("host");
    // As Linux, the panel's reset after the host is up, so the panel starts with the lanes at LP-11.
    ssbi((0x17A << 8) | 0x98);
    udelay(1000);
    ssbi((0x17A << 8) | 0x99);
    udelay(20000);

    // The panel (command mode): address mode, MCAP, the ID (expect 12 56 81 72 ..), sleep out, on.
    g_cmd_phys = mm::alloc_page();
    g_cmd = mm::phys_to_virt<volatile uint32_t>(g_cmd_phys);
    bool ok = dsi_tx((0x15u << 16) | (0x50u << 8) | 0x36) && dsi_tx(gen_write2(0xb0, 0x00));
    if (ok) {
        dsi_tx((0x37u << 16) | 4);                 // maximum return packet size 4
        dsi_tx((1u << 29) | (0x06u << 16) | 0xa1); // DCS read 0xA1, then a bus turnaround
        udelay(5000);
        LOG("dsp", "id read: ack %x rdbk %x %x %x %x", rd(d, 0x064), rd(d, 0x068), rd(d, 0x06c),
            rd(d, 0x070), rd(d, 0x074));
        ok = dsi_tx(dcs_write(0x11));
        udelay(120000);
        ok = ok && dsi_tx(dcs_write(0x29));
    }
    display_status("panel");

    // The frame buffer: 0x00RRGGBB words, black; MOS's console draws on it through a
    // non-cacheable mapping, so the direct map's lines for it are cleaned out first.
    size_t fb_bytes = (size_t)FB_W * FB_H * 4;
    uint64_t fb = mm::alloc_pages((fb_bytes + 4095) / 4096);
    if (!fb) { LOG("dsp", "no frame buffer"); return false; }
    auto px = mm::phys_to_virt<uint32_t>(fb);
    for (size_t i = 0; i < (size_t)FB_W * FB_H; i++) px[i] = 0;
    dcache_clean(px, fb_bytes);
    // MDP (as LK's mdp_dsi_video_config): AXI, the primary interface = DSI video, DMA_P, timing.
    auto g = g_mdp;
    wr(g, 0x00028, 0x00290000);
    wr(g, 0x00030, 0x00000004);
    wr(g, 0x0004c, 0x00007777);
    wr(g, 0x00038, 0x00000049);
    wr(g, 0x10004, 0x0000000b);
    wr(g, 0x90008, (uint32_t)fb);
    wr(g, 0x90004, (FB_H << 16) | FB_W);
    wr(g, 0x9000c, FB_W * 4);
    wr(g, 0x90010, 0);
    wr(g, 0x90000, (1u << 26) | (1u << 24) | (1u << 20) | 0x2100 | 0x3f);   // xRGB, dither, LCDC out, RGB, 888
    uint32_t hp = HPW + HBP + FB_W + HFP, vp = (VPW + VBP + FB_H + VFP) * hp;
    wr(g, 0xe0004, (hp << 16) | HPW);
    wr(g, 0xe0008, vp);
    wr(g, 0xe000c, VPW * hp);
    wr(g, 0xe0010, ((hp - HFP - 1) << 16) | (HPW + HBP));
    wr(g, 0xe0014, (VPW + VBP) * hp);
    wr(g, 0xe0018, vp - VFP * hp - 1);
    for (uint32_t o = 0xe001c; o <= 0xe0030; o += 4) wr(g, o, 0);
    wr(g, 0xe002c, 0x800000ff);                    // underflow: blue, with recovery (as Linux)
    wr(g, 0xe0038, 0);
    // As Linux does: DSI goes to video mode first, then the MDP timing generator starts.
    wr(d, 0x10c, (1u << 17) | (1u << 1));
    wr(d, 0x000, (rd(d, 0x000) & ~7u) | 3);        // DSI video mode
    wr(g, 0xe0000, 1);                             // the timing generator on
    udelay(100000);
    display_status("video");
    if (ok) {                                      // the console's screen (fbcon_init takes it)
        auto& bi = kern::g_bootinfo;
        bi.fb_addr = fb;
        bi.fb_width = FB_W;
        bi.fb_height = FB_H;
        bi.fb_pitch = FB_W * 4;
        bi.fb_bpp = 32;
    }
    return ok;
}

// ---- the backlight: the AS3676 at 0x40 on the peripheral I2C bus (GSBI 10: GPIO 73 SDA, 74 SCL),
// driven here by the pins themselves (open drain: an output low or an input; the bus has pull-ups).
// Its set-up is that of Linux's leds-as3676.c with the hayabusa board data.
volatile uint8_t* g_gpio;
constexpr uint32_t SDA = 73, SCL = 74;
void pin(uint32_t n, bool high) {
    wr(g_gpio, 0x10 * n + 4, 0);
    wr(g_gpio, 0x10 * n, high ? 0 : 0x200);
    udelay(5);
}
bool pin_in(uint32_t n) { return rd(g_gpio, 0x10 * n + 4) & 1; }
void i2c_start() { pin(SDA, true); pin(SCL, true); pin(SDA, false); pin(SCL, false); }
void i2c_stop() { pin(SDA, false); pin(SCL, true); pin(SDA, true); }
bool i2c_byte(uint8_t b) {                          // true on an ACK
    for (int i = 7; i >= 0; i--) {
        pin(SDA, (b >> i) & 1);
        pin(SCL, true);
        for (int t = 0; t < 1000 && !pin_in(SCL); t++) udelay(1);   // clock stretching
        pin(SCL, false);
    }
    pin(SDA, true);
    pin(SCL, true);
    bool ack = !pin_in(SDA);
    pin(SCL, false);
    return ack;
}
uint8_t i2c_read_byte() {
    uint8_t b = 0;
    pin(SDA, true);
    for (int i = 0; i < 8; i++) {
        pin(SCL, true);
        b = (uint8_t)(b << 1 | pin_in(SDA));
        pin(SCL, false);
    }
    pin(SDA, true);                                 // NACK: the last byte
    pin(SCL, true);
    pin(SCL, false);
    return b;
}
constexpr uint8_t BL_ADDR = 0x40;
bool bl_write(uint8_t reg, uint8_t v) {
    i2c_start();
    bool ok = i2c_byte(BL_ADDR << 1) && i2c_byte(reg) && i2c_byte(v);
    i2c_stop();
    return ok;
}
int bl_read(uint8_t reg) {
    i2c_start();
    bool ok = i2c_byte(BL_ADDR << 1) && i2c_byte(reg);
    i2c_start();
    ok = ok && i2c_byte(BL_ADDR << 1 | 1);
    int v = ok ? i2c_read_byte() : -1;
    i2c_stop();
    return v;
}
bool bl_modify(uint8_t reg, uint8_t mask, uint8_t set) {
    int v = bl_read(reg);
    return v >= 0 && bl_write(reg, (uint8_t)((v & ~mask) | set));
}

// Brightness: 1..100 % of 19.95 mA (133 x 150 uA, the most the board data allows), on a square
// law so that the low end has fine steps. MOS starts at 60 % (about 7 mA).
int g_bl_level = 60;
bool g_backlight_ok;             // the AS3676 answers
sched::Mutex g_bl_lock;          // the pins of the bus (the charge LED is on the same chip)
uint8_t bl_reg(int level) { return (uint8_t)(2 + 131 * level * level / 10000); }

int backlight_level(int level) {
    sched::MutexGuard g(g_bl_lock);
    if (level > 0 && level != g_bl_level) {
        uint8_t r = bl_reg(level);
        if (!bl_write(0x09, r) || !bl_write(0x0a, r)) return -MOS_EIO;
        g_bl_level = level;
    }
    return g_bl_level;
}

// The charge LED: red, green and blue on the AS3676's curr41..43 (0x13..0x15, 150 uA steps;
// the board allows 2, 3.3 and 2 mA), fed by its charge pump (CP_mode_Switch2 bits 2..4, as
// leds-as3676.c sets for on_charge_pump LEDs), each switched on in curr4_control (0x04).
bool charge_led(uint8_t r, uint8_t g, uint8_t b) {
    sched::MutexGuard lk(g_bl_lock);
    static bool ready;
    if (!ready && !bl_modify(0x25, 0x1c, 0x1c)) return false;
    ready = true;
    uint8_t on = (uint8_t)((r ? 1 : 0) | (g ? 1 : 0) << 2 | (b ? 1 : 0) << 4);
    return bl_write(0x13, r) && bl_write(0x14, g) && bl_write(0x15, b) && bl_modify(0x04, 0x3f, on);
}

bool backlight_on() {
    g_gpio = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS + 0x1000, 0x1000);
    pin(SCL, true);
    pin(SDA, true);
    LOG("bl", "bus idle: scl %d sda %d", pin_in(SCL), pin_in(SDA));
    for (int i = 0; i < 9 && !pin_in(SDA); i++) { pin(SCL, false); pin(SCL, true); }   // unstick
    i2c_stop();
    int id1 = bl_read(0x3e), id2 = bl_read(0x3f);
    LOG("bl", "as3676 id %x %x (expect ae 5x)", id1, id2);
    if (id1 < 0) return false;
    bool ok = bl_write(0x00, 0x00)                  // all off
        && bl_write(0x23, 0x10)                     // charge pump control (board data)
        && bl_modify(0x21, 0xf8, 20 << 3)           // step-up tuning 20 uA
        && bl_modify(0x22, 0x88, 0x88)              // auto feedback, low current
        && bl_modify(0x21, 0x06, 0x00)              // voltage feedback while starting
        && bl_modify(0x00, 0x08, 0x08);             // the step-up converter on
    udelay(15000);
    ok = ok && bl_modify(0x01, 0x0f, 0x05)          // curr1 and curr2 on
        && bl_write(0x09, bl_reg(g_bl_level)) && bl_write(0x0a, bl_reg(g_bl_level))
        && bl_modify(0x21, 0x06, 0x02);             // feedback from curr1
    LOG("bl", "control %x curr12 %x dcdc %x %x currents %x %x", bl_read(0x00), bl_read(0x01),
        bl_read(0x21), bl_read(0x22), bl_read(0x09), bl_read(0x0a));
    return ok;
}

// The screen, before the console starts (kmain's stage 3: memory and the heap are up, no
// scheduler yet, so the waits are busy ones).
void screen_on() {
    panel_power_on();
    bool ok = display_on();
    LOG("dsp", "display %s", ok ? "on" : "FAILED");
    if (ok && backlight_on()) {
        LOG("bl", "backlight on, %d %%", g_bl_level);
        g_backlight_ok = true;
        ipc::g_backlight = backlight_level;
    } else if (ok) {
        LOG("bl", "backlight FAILED");
    }
}

// The keys (board-blue_hayabusa-pmic.c): volume down and up on PM8921 GPIO 20 and 21, the
// camera's focus and shutter keys on GPIO 1 and 2 (all active low, with pull-ups), and the
// power key. Their levels are the PMIC's real-time interrupt status bits (pm8xxx-irq.c:
// block select at 0x1C0, status at 0x1C3); GPIO n is interrupt 192 + n - 1, the power key's
// press interrupt is block 6, bit 3.
int pm_rt(int irq) {
    if (ssbi((0x1C0u << 8) | (uint32_t)(irq >> 3)) < 0) return -1;
    int v = ssbi((1u << 24) | (0x1C3u << 8));
    return v < 0 ? -1 : (v >> (irq & 7)) & 1;
}

struct Key { const char* name; int irq; bool active_low; uint32_t code; uint32_t ch; };
const Key g_keys[] = {
    {"volume up", 192 + 20, true, MOS_KEY_UP, 0},
    {"volume down", 192 + 19, true, MOS_KEY_DOWN, 0},
    {"power", 6 * 8 + 3, false, MOS_KEY_ENTER, '\n'},
    {"camera focus", 192 + 0, true, ' ', ' '},
    {"camera", 192 + 1, true, MOS_KEY_ENTER, '\n'},
};

// The keys' pins as Linux sets them (debugfs gpio: banks 0x05 0x10 0x20 0x30 0x40 0x58: VIN S4,
// on; input; pull-up 30 uA; no drive; normal function), written to the pin's register at
// 0x150 + gpio - 1 with the write bit. The bootloader leaves the camera's pins as outputs
// with a pull-down, which reads as held.
void key_pins() {
    static const uint8_t pins[] = {1, 2, 20, 21};
    static const uint8_t banks[] = {0x05, 0x10, 0x20, 0x30, 0x40, 0x58};
    for (uint8_t g : pins) {
        uint32_t reg = 0x150u + g - 1;
        for (uint8_t v : banks) ssbi((reg << 8) | 0x80u | v);
    }
}

// The battery charger in the PM8921 (Linux's pm8921-charger.c and board-blue_hayabusa-pmic.c).
// The charger is a hardware state machine; software sets its limits and turns it on, as Linux's
// pm8921_chg_hw_init does. MOS differs on purpose where it cannot watch the battery: it has no
// ADC driver, so no software temperature or voltage checks. The charger's own end-of-charge
// detection stays on (Linux turns it off and checks in software), the battery current is 525 mA
// (Sony's 1525 mA assumes Linux lowers it when the battery is warm), and recharging resumes
// 60 mV below the full voltage. The hardware's battery-temperature cut-off, its 512-minute
// safety timer and the 4.2 V limit (the battery's rating in the board file) stay in force.
// The USB input current is 500 mA once a host configured the phone (the configuration
// descriptor asks for 500 mA) or when no host shows up (a wall charger), else 100 mA.
constexpr uint32_t PBL_ACCESS2 = 0x005, SYS_CONFIG_2 = 0x007, CHG_BUCK_CLOCK_CTRL = 0x014,
                   CHG_CNTRL = 0x204, CHG_IBAT_MAX = 0x205, CHG_TEST = 0x206,
                   CHG_IBAT_SAFE = 0x210, CHG_CNTRL_2 = 0x212, CHG_VBAT_DET = 0x213,
                   CHG_ITERM = 0x215, CHG_CNTRL_3 = 0x216, CHG_TWDOG = 0x218,
                   CHG_TCHG_MAX = 0x21B, CHG_VDD_MAX = 0x220, CHG_VDD_SAFE = 0x221;
constexpr int CHG_VDD_MV = 4200, CHG_IBAT_MA = 525, CHG_ITERM_MA = 70, CHG_RESUME_MV = 60;

int pm_rd(uint32_t a) { return ssbi((1u << 24) | (a << 8)); }
void pm_wr(uint32_t a, uint32_t v) { ssbi((a << 8) | (v & 0xFF)); }
void pm_mask(uint32_t a, uint32_t mask, uint32_t v) {
    int r = pm_rd(a);
    if (r >= 0) pm_wr(a, ((uint32_t)r & ~mask) | (v & mask));
}
uint32_t chg_mv(int mv) { return (uint32_t)(mv - 3240) / 20; }     // 20 mV steps from 3.24 V
uint32_t chg_ma(int ma) { return (uint32_t)(ma - 225) / 50; }      // 50 mA steps from 225 mA
int chg_vdd_get() {
    int r = pm_rd(CHG_VDD_MAX);
    return r < 0 ? -1 : (r & 0x7F) * 20 + 3240 + (r & 0x80 ? 10 : 0);
}

// the charger's state machine (pm_chg_get_fsm_state): capture, then banks 7 and 4
int chg_fsm() {
    pm_wr(CHG_TEST, 0xC2);
    pm_wr(CHG_TEST, 0x70);
    int lo = pm_rd(CHG_TEST);
    pm_wr(CHG_TEST, 0x40);
    int hi = pm_rd(CHG_TEST);
    return lo < 0 || hi < 0 ? -1 : (lo & 0xF) | (hi & 1) << 4;
}
const char* chg_fsm_name(int s) {
    switch (s) {
    case 0: return "off";
    case 1: return "on the charger";
    case 2: case 18: return "trickle charging a flat battery";
    case 3: return "on the battery";
    case 4: return "trickle charging failed";
    case 6: return "on the charger and the battery";
    case 7: return "fast charging";
    case 8: return "trickle charging";
    case 9: return "charging failed";
    case 10: return "charged";
    case 11: return "on the charger (regulated)";
    case 13: case 14: case 15: return "paused (battery temperature)";
    default: return "busy";
    }
}
int pm_rt_block(int block) {
    if (ssbi((0x1C0u << 8) | (uint32_t)block) < 0) return -1;
    return ssbi((1u << 24) | (0x1C3u << 8));
}

void charger_init() {
    LOG("charger", "left by the boot loader: pbl %x sys %x cntrl %x/%x/%x ibat %x vdd %x twdog %x",
        pm_rd(PBL_ACCESS2), pm_rd(SYS_CONFIG_2), pm_rd(CHG_CNTRL), pm_rd(CHG_CNTRL_2),
        pm_rd(CHG_CNTRL_3), pm_rd(CHG_IBAT_MAX), pm_rd(CHG_VDD_MAX), pm_rd(CHG_TWDOG));
    // the charger's 19.2 MHz clock (pm8921_chg_force_19p2mhz_clk)
    static const uint8_t clk[] = {0xD1, 0xD3, 0xD1, 0xD5};
    for (uint8_t v : clk) pm_wr(CHG_TEST, v);
    udelay(183);
    pm_wr(CHG_TEST, 0xD1);
    pm_wr(CHG_TEST, 0xD0);
    pm_mask(SYS_CONFIG_2, 1u << 6, 1u << 6);                     // BOOT_DONE
    pm_mask(CHG_VDD_SAFE, 0x7F, chg_mv(4500));
    pm_mask(CHG_VBAT_DET, 0x7F, chg_mv(CHG_VDD_MV - CHG_RESUME_MV));
    for (int mv = chg_vdd_get(); mv > 0 && mv != CHG_VDD_MV;) {  // in steps, as Linux does
        mv = mv < CHG_VDD_MV ? (mv + 20 > CHG_VDD_MV ? CHG_VDD_MV : mv + 20)
                             : (mv - 20 < CHG_VDD_MV ? CHG_VDD_MV : mv - 20);
        pm_wr(CHG_VDD_MAX, chg_mv(mv) | (mv % 20 >= 10 ? 0x80u : 0u));
    }
    pm_mask(CHG_IBAT_SAFE, 0x3F, chg_ma(1500));
    pm_mask(CHG_IBAT_MAX, 0x3F, chg_ma(CHG_IBAT_MA));
    pm_mask(CHG_ITERM, 0xF, (uint32_t)(CHG_ITERM_MA - 50) / 10);
    pm_mask(PBL_ACCESS2, 1u << 1, 1u << 1);                      // stop the enumeration timer
    pm_mask(PBL_ACCESS2, 0x1C, 0);                               // USB input 100 mA for now
    pm_mask(CHG_TCHG_MAX, 0x7F, (512 - 1) / 4);                  // safety timer, minutes
    pm_mask(CHG_TWDOG, 0x1F, 0);                                 // no charger watchdog
    pm_mask(CHG_CNTRL_2, 1u << 2, 0);                            // battery temperature checks on
    pm_mask(CHG_CNTRL_2, 3u, 0);                                 // cold and hot thresholds
    pm_wr(CHG_BUCK_CLOCK_CTRL, 0x15);                            // 3.2 MHz buck
    pm_mask(CHG_CNTRL, 1u << 7, 1u << 7);                        // thermistor reference on
    pm_mask(CHG_CNTRL, 1u << 1, 0);                              // charging allowed
    pm_mask(CHG_CNTRL_3, 1u << 7, 1u << 7);                      // the charger on
    LOG("charger", "on: %d mV, %d mA, end at %d mA", chg_vdd_get(), CHG_IBAT_MA, CHG_ITERM_MA);
}

// called every second: the USB input limit, and the state in the log when it changes
void charger_poll() {
    static int last_state = -2, last_ma = -1, plugged_for;
    int b1 = pm_rt_block(1);
    if (b1 < 0) return;
    bool usbin = b1 & (1 << 7);
    plugged_for = usbin ? plugged_for + 1 : 0;
    int ma = usbin && (usb_configured() || (!usb_host_seen() && plugged_for > 5)) ? 500 : 100;
    if (ma != last_ma) {
        pm_mask(PBL_ACCESS2, 0x1C, (ma == 500 ? 1u : 0u) << 2);
        last_ma = ma;
    }
    int s = chg_fsm();
    if (s == last_state) return;
    last_state = s;
    // the LED: red while charging, green once charged, off on the battery
    bool charging = s == 2 || s == 7 || s == 8 || s == 18;
    bool charged = usbin && s == 10;
    if (g_backlight_ok) charge_led(charging ? 13 : 0, charged ? 20 : 0, 0);
    int b2 = pm_rt_block(2), b3 = pm_rt_block(3);
    LOG("charger", "%s (state %d); USB %s, input %d mA%s%s", chg_fsm_name(s), s,
        usbin ? "in" : "out", ma,
        b3 >= 0 && !(b3 & (1 << 2)) ? ", battery temperature not ok" : "",
        b2 >= 0 && (b2 & (1 << 4)) ? ", failed" : "");
}

void keys(void*) {
    constexpr int N = sizeof(g_keys) / sizeof(g_keys[0]);
    charger_init();
    key_pins();
    sched::sleep_ms(5);
    bool down[N] = {};
    int held[N] = {};                  // 20 ms polls each key has been down
    for (int i = 0; i < N; i++) {
        int v = pm_rt(g_keys[i].irq);
        LOG("key", "%s: level %d", g_keys[i].name, v);
        down[i] = v >= 0 && (v == 0) == g_keys[i].active_low;
    }
    for (int tick = 0;; tick++) {
        sched::sleep_ms(20);
        if (tick % 50 == 0) charger_poll();              // the keys' thread owns the PMIC
        for (int i = 0; i < N; i++) {
            int v = pm_rt(g_keys[i].irq);
            if (v < 0) continue;
            bool d = (v == 0) == g_keys[i].active_low;
            held[i] = d ? held[i] + 1 : 0;
            if (held[i] == 200 && g_keys[i].code == MOS_KEY_ENTER) {   // power held 4 s
                LOG("key", "power held: restarting into the installed system");
                lt29i_reboot();
            }
            if (d == down[i]) continue;
            down[i] = d;
            LOG("key", "%s %s", g_keys[i].name, d ? "down" : "up");
            input::key(g_keys[i].code, g_keys[i].ch, d);
        }
    }
}

// The eMMC on SDCC1 (Qualcomm's MCI, a PL180 relative), polled, one block per command. Strictly
// read-only: the block device refuses every write, so nothing in MOS can change the phone's
// storage. The bootloader leaves the eMMC's supplies and pads set up.
constexpr uint64_t SDC1_PHYS = 0x12400000;
volatile uint8_t* g_sdc;
volatile uint8_t* g_gcc;
uint32_t g_rca = 1, g_resp[4], g_sdc_hz = 24000000;
uint32_t g_gco = 0x2820;                            // the controller's GCC clock registers

// The two controllers MOS drives: SDCC1 (the eMMC) and SDCC3 (the microSD slot). The helpers
// below work on the current one; use() switches, under g_sdc_lock.
struct Slot {
    volatile uint8_t* regs;
    uint32_t gco, rca, hz;
    bool hc;                                        // block-addressed (SDHC/SDXC)
};
Slot g_s1, g_s3;
void use(const Slot& s) { g_sdc = s.regs; g_gco = s.gco; g_rca = s.rca; g_sdc_hz = s.hz; }

void sdc_wr(uint32_t off, uint32_t v) {
    wr(g_sdc, off, v);
    for (int i = 0; i < 1000 && (rd(g_sdc, 0x6C) & 1); i++) udelay(1);   // MCLK domain write
}

void sdc_clock(uint32_t md, uint32_t ns) {          // the controller's apps clock from PLL8
    uint32_t mdr = g_gco + 8, nsr = g_gco + 0xC;
    wr(g_gcc, nsr, rd(g_gcc, nsr) & ~((1u << 9) | (1u << 11)));
    wr(g_gcc, mdr, md);
    wr(g_gcc, nsr, ns);
    wr(g_gcc, nsr, ns | (1u << 8));
    wr(g_gcc, nsr, ns | (1u << 8) | (1u << 11));
    wr(g_gcc, nsr, ns | (1u << 8) | (1u << 11) | (1u << 9));
    udelay(100);
}

enum { R_NONE = 0, R_SHORT = 1, R_LONG = 2, R_NOCRC = 4 };
// Returns 0, or -1 on a timeout or CRC error.
int sdc_cmd(uint32_t idx, uint32_t arg, int rsp, bool data = false) {
    // The status register lags the card clock (badly at 400 kHz): let the last command finish
    // and its flags clear first, or its response would be taken as this one's.
    for (int t = 0; t < 20000 && (rd(g_sdc, 0x34) & (1u << 11)); t++) udelay(1);   // CMDACTIVE
    sdc_wr(0x38, 0x07FFFFFF);
    for (int t = 0; t < 2000 && (rd(g_sdc, 0x34) & 0xC5); t++) udelay(1);
    sdc_wr(0x08, arg);
    uint32_t c = idx | (1u << 10);
    if (rsp & (R_SHORT | R_LONG)) c |= 1u << 6;
    if (rsp & R_LONG) c |= 1u << 7;
    if (data) c |= 1u << 12;
    sdc_wr(0x0C, c);
    for (int t = 0; t < 100000; t++) {
        uint32_t st = rd(g_sdc, 0x34);
        if (st & (1u << 11)) { udelay(1); continue; }               // still on the wire
        if (st & (1u << 2)) return -1;                              // timeout
        if ((st & 1) && !(rsp & R_NOCRC)) return -1;                // CRC
        // R1 replies carry the command's index (R2 and R3 carry 0x3F): a different one is stale
        if (rsp == R_SHORT && (st & (1u << 6)) && rd(g_sdc, 0x10) != idx) { udelay(1); continue; }
        if (rsp == R_NONE ? (st & (1u << 7)) : (st & ((1u << 6) | 1))) {
            for (int i = 0; i < 4; i++) g_resp[i] = rd(g_sdc, 0x14 + 4 * i);
            sdc_wr(0x38, (1u << 6) | (1u << 7) | 1);
            return 0;
        }
        udelay(1);
    }
    return -1;
}

bool sdc_ready() {                                  // CMD13 until "ready for data" in tran
    for (int i = 0; i < 1000; i++) {
        if (sdc_cmd(13, g_rca << 16, R_SHORT) == 0 && (g_resp[0] & (1u << 8)) &&
            ((g_resp[0] >> 9) & 0xF) == 4)
            return true;
        udelay(100);
    }
    return false;
}

// One 512-byte block (CMD17, or CMD8's EXT_CSD) into an aligned buffer.
int sdc_read_block(uint32_t cmd, uint32_t arg, uint32_t* buf) {
    sdc_wr(0x24, g_sdc_hz);                         // data timeout: ~1 s
    sdc_wr(0x28, 512);
    sdc_wr(0x2C, 1u | (1u << 1) | (512u << 4));     // enable, card to host, 512-byte blocks
    if (sdc_cmd(cmd, arg, R_SHORT, true) < 0) { sdc_wr(0x2C, 0); return -1; }
    int n = 0;
    for (int t = 0; t < 200000; t++) {
        uint32_t st = rd(g_sdc, 0x34);
        if (st & ((1u << 1) | (1u << 3) | (1u << 5))) break;      // CRC, timeout, overrun
        while (n < 128 && (rd(g_sdc, 0x34) & (1u << 21))) buf[n++] = rd(g_sdc, 0x80);
        if (n == 128 && (st & (1u << 8))) { sdc_wr(0x38, 0x07FFFFFF); return 0; }
        if (n < 128) udelay(1);
    }
    LOG("mmc", "read %u failed: status %x after %d words", arg, rd(g_sdc, 0x34), n);
    sdc_wr(0x2C, 0);
    sdc_wr(0x38, 0x07FFFFFF);
    return -1;
}

// One 512-byte block out to the card (CMD24), then CMD13 until it has written it.
int sdc_write_block(uint32_t arg, const uint32_t* buf) {
    sdc_wr(0x24, g_sdc_hz);                         // data timeout: ~1 s
    sdc_wr(0x28, 512);
    sdc_wr(0x2C, 1u | (512u << 4));                 // enable, host to card, 512-byte blocks
    if (sdc_cmd(24, arg, R_SHORT, true) < 0) { sdc_wr(0x2C, 0); return -1; }
    int n = 0;
    for (int t = 0; t < 400000; t++) {
        uint32_t st = rd(g_sdc, 0x34);
        if (st & ((1u << 1) | (1u << 3) | (1u << 4))) break;      // CRC, timeout, underrun
        while (n < 128 && !(rd(g_sdc, 0x34) & (1u << 16))) wr(g_sdc, 0x80, buf[n++]);
        if (n == 128 && (st & (1u << 8))) { sdc_wr(0x38, 0x07FFFFFF); return sdc_ready() ? 0 : -1; }
        udelay(1);
    }
    LOG("sd", "write %u failed: status %x after %d words", arg, rd(g_sdc, 0x34), n);
    sdc_wr(0x2C, 0);
    sdc_wr(0x38, 0x07FFFFFF);
    sdc_ready();
    return -1;
}

sched::Mutex g_sdc_lock;
int emmc_read(dev::BlockDevice*, uint64_t lba, uint32_t count, void* buf) {
    sched::MutexGuard g(g_sdc_lock);
    use(g_s1);
    alignas(4) static uint32_t blk[128];
    for (uint8_t* p = (uint8_t*)buf; count; count--, lba++, p += 512) {
        if (sdc_read_block(17, (uint32_t)lba, blk) < 0) return -1;
        memcpy(p, blk, 512);
    }
    return 0;
}
int emmc_write(dev::BlockDevice*, uint64_t, uint32_t, const void*) { return -MOS_EROFS; }   // never
dev::BlockDevice g_emmc;
bool g_sd_ok;                                       // a microSD card is attached (mmcblk1)

// The ClearPad touchscreen: a Synaptics RMI4 chip at I2C address 0x2c on GSBI3's QUP, powered
// from the PMIC's L17 at 3.0 V. MOS polls it (finger 0) and feeds the absolute pointer.
constexpr uint64_t GCC_PHYS = 0x00900000, GSBI3_PHYS = 0x16200000, QUP3_PHYS = 0x16280000;
constexpr uint32_t TP_ADDR = 0x2c;
volatile uint8_t* g_qup;

void touch_power() {
    ssbi((0x0CF << 8) | 0x80 | (2 << 4) | 0x08);   // L17 bank 2: normal range, no fine step
    ssbi((0x0CE << 8) | 0xC0 | 30);                // 1.5 V + 30 x 50 mV = 3.0 V, on, high power
}

bool qup_state(volatile uint8_t* q, uint32_t want, bool gen = false) {
    for (int i = 0; i < 20000; i++) {
        uint32_t s = rd(q, 0x4);
        if (s & 4) {
            if (gen ? (s & 0x10) != 0 : (s & 3) == want) return true;
        }
        if (i > 1000) udelay(10);
    }
    return false;
}

bool qup_go(volatile uint8_t* q, uint32_t st) {
    int i = 0;
    while (!(rd(q, 0x4) & 4)) if (++i > 20000) return false; else if (i > 1000) udelay(10);
    wr(q, 0x4, st);
    return qup_state(q, st);
}

// One transaction: write wlen bytes (with a stop), or read rlen bytes. Returns false on a NACK or
// a timeout; g_qerr keeps the status for the log.
uint32_t g_qerr;
bool qup_xfer(volatile uint8_t* q, uint32_t addr, const uint8_t* w, int wlen, uint8_t* r, int rlen) {
    wr(q, 0xC, 1);                             // software reset
    if (!qup_state(q, 0)) { g_qerr = 0xdead0001; return false; }
    wr(q, 0x0, 0);
    wr(q, 0x18, 0xFF0);
    wr(q, 0x20, 0x7C);
    wr(q, 0x0, (2u << 8) | 0xF);               // I2C mini core, 8-bit words
    wr(q, 0x400, 0);
    wr(q, 0x404, 0xFFFFFC);
    if (!qup_state(q, 0, true)) { g_qerr = 0xdead0002; return false; }
    wr(q, 0x8, (1u << 15) | (1u << 14));       // FIFO mode, packing
    if (rlen) wr(q, 0x208, (uint32_t)rlen);
    if (!qup_go(q, 1)) { g_qerr = 0xdead0003; return false; }
    wr(q, 0x400, (3u << 8) | 27);              // 24 MHz / (2 x 30) = 400 kHz
    if (!qup_go(q, 3)) { g_qerr = 0xdead0004; return false; }
    uint16_t tags[24];
    int n = 0;
    if (rlen) {
        tags[n++] = (uint16_t)((1u << 8) | (addr << 1) | 1);
        tags[n++] = (uint16_t)((4u << 8) | (uint32_t)rlen);
    } else {
        tags[n++] = (uint16_t)((1u << 8) | (addr << 1));
        for (int i = 0; i < wlen; i++)
            tags[n++] = (uint16_t)(((i == wlen - 1 ? 3u : 2u) << 8) | w[i]);
    }
    if (n & 1) tags[n++] = 0;                      // a NOP fills the last word
    for (int i = 0; i < n; i += 2) wr(q, 0x110, tags[i] | ((uint32_t)tags[i + 1] << 16));
    if (!qup_go(q, 1)) { g_qerr = 0xdead0005; return false; }
    int got = 0;
    uint32_t word = 0;
    for (int t = 0; t < 20000; t++) {
        uint32_t st = rd(q, 0x404);
        if (st & 0x38000FC) { g_qerr = st; wr(q, 0xC, 1); return false; }
        if (rlen) {
            while (got < rlen && (rd(q, 0x18) & 0x20)) {
                word = rd(q, 0x218);
                r[got++] = (uint8_t)word;
                if (got < rlen) r[got++] = (uint8_t)(word >> 16);
            }
            if (got >= rlen) { wr(q, 0xC, 1); return true; }
        } else if (!(rd(q, 0x18) & 0x10) && !(st & (1u << 8))) {
            wr(q, 0xC, 1);
            return true;
        }
        udelay(10);
    }
    g_qerr = 0xdead0006 ^ rd(q, 0x404);
    wr(q, 0xC, 1);
    return false;
}

int g_tp_page = -1;
bool tp_read(uint32_t reg, uint8_t* buf, int len) {
    if ((int)(reg >> 8) != g_tp_page) {
        uint8_t ps[2] = {0xFF, (uint8_t)(reg >> 8)};
        if (!qup_xfer(g_qup, TP_ADDR, ps, 2, nullptr, 0)) return false;
        g_tp_page = (int)(reg >> 8);
    }
    uint8_t a = (uint8_t)reg;
    return qup_xfer(g_qup, TP_ADDR, &a, 1, nullptr, 0) && qup_xfer(g_qup, TP_ADDR, nullptr, 0, buf, len);
}

bool qup_init() {
    auto gcc = (volatile uint8_t*)mm::map_mmio(GCC_PHYS, 0x4000);
    auto tl = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS + 0x1000, 0x1000);
    auto gsbi = (volatile uint8_t*)mm::map_mmio(GSBI3_PHYS, 0x1000);
    g_qup = (volatile uint8_t*)mm::map_mmio(QUP3_PHYS, 0x1000);
    wr(tl, 0x100, (1u << 2) | (1u << 6));          // GPIO 16, 17: I2C data and clock, 4 mA, no pull
    wr(tl, 0x110, (1u << 2) | (1u << 6));
    wr(tl, 0x0B0, 0);                              // GPIO 11: the attention line, an input
    LOG("tp", "clocks: hclk %x md %x ns %x reset %x", rd(gcc, 0x2A00), rd(gcc, 0x2A08),
        rd(gcc, 0x2A0C), rd(gcc, 0x2A1C));
    wr(gcc, 0x2A00, rd(gcc, 0x2A00) | (1u << 4));  // GSBI3 bus clock
    wr(gcc, 0x2A08, 0x000100FB);                   // QUP clock: PLL8 / 4 x 1/4 = 24 MHz
    wr(gcc, 0x2A0C, 0x00FC005B);
    wr(gcc, 0x2A0C, 0x00FC005B | (1u << 8));
    wr(gcc, 0x2A0C, 0x00FC005B | (1u << 8) | (1u << 11));
    wr(gcc, 0x2A0C, 0x00FC005B | (1u << 8) | (1u << 11) | (1u << 9));
    wr(gcc, 0x2A1C, rd(gcc, 0x2A1C) & ~1u);
    udelay(100);
    wr(gsbi, 0, 2u << 4);                          // GSBI3 protocol: I2C
    udelay(10);
    LOG("tp", "qup state %x io_mode %x i2c status %x", rd(g_qup, 0x4), rd(g_qup, 0x8),
        rd(g_qup, 0x404));
    return true;
}

// ---- screen rotation. The window system draws into a cached shadow buffer, 720x1280 or,
// held sideways, 1280x720. Upright, DMA_P shows the shadow itself and a flush only writes the
// changed lines back to memory; turned, each flush turns the changed part onto the panel's
// own buffer (DMA_P cannot rotate), with the MDP's rotator or else the CPU. g_rot is what the
// panel shows: 0 upright, 90 the phone's top to the left, 180 upside down, 270 the top to the
// right; touches are turned to match. Until the window system takes the shadow, it and the
// console draw on the panel's buffer (g_direct).
volatile int g_rot;
volatile bool g_direct = true;
int g_next = 90;                 // the side the next mode takes
uint32_t* g_panel;               // the panel's frame buffer (non-cacheable)
uint64_t g_panel_phys;
uint32_t* g_shadow;              // 1280x720 or 720x1280, cacheable
uint64_t g_shadow_phys;
sched::Mutex g_rot_lock;

void rot_copy(int r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t pitch = r == 90 || r == 270 ? FB_H : FB_W;
    for (uint32_t ly = y; ly < y + h; ly++) {
        const uint32_t* s = g_shadow + (size_t)ly * pitch + x;
        if (r == 0) {
            memcpy(g_panel + (size_t)ly * FB_W + x, s, (size_t)w * 4);
        } else if (r == 180) {   // panel (719 - lx, 1279 - ly)
            uint32_t* d = g_panel + (size_t)(FB_H - 1 - ly) * FB_W + (FB_W - 1 - x);
            for (uint32_t i = 0; i < w; i++) *d-- = s[i];
        } else if (r == 90) {    // panel (719 - ly, lx)
            uint32_t* d = g_panel + (size_t)x * FB_W + (FB_W - 1 - ly);
            for (uint32_t i = 0; i < w; i++, d += FB_W) *d = s[i];
        } else {                 // panel (ly, 1279 - lx)
            uint32_t* d = g_panel + (size_t)(FB_H - 1 - x) * FB_W + ly;
            for (uint32_t i = 0; i < w; i++, d -= FB_W) *d = s[i];
        }
    }
}

// The MDP rotator (msm_rotator.c, RGB): a rectangle of the shadow, turned, into the panel's
// buffer; it runs from PLL8 / 4 = 96 MHz in its own power domain. The first jobs of each side
// are checked against the CPU's picture: on a mismatch the CPU does the turning from then on.
constexpr uint64_t ROT_PHYS = 0x04E00000;
volatile uint8_t* g_rotr;        // null: the CPU turns the picture
int g_rot_checks[4] = {3, 3, 3, 3};
uint64_t g_src;                  // what DMA_P shows

void rot_init() {
    auto m = g_mmcc;
    wr(m, 0x008, rd(m, 0x008) | (1u << 12));       // rot_p_clk (AHB)
    wr(m, 0x020, rd(m, 0x020) | (1u << 24));       // rot_axi_clk
    wr(m, 0x0e8, (3u << 26) | (3u << 22) | (2u << 19) | (2u << 16));   // PLL8 / 4, both banks
    wr(m, 0x0e0, (rd(m, 0x0e0) & 0x80000000u) | (1u << 2) | 1u);
    uint32_t gfs = rd(m, 0x18c);                   // the power rail, as for the MDP
    if ((gfs & 0x120) != 0x100) {
        wr(m, 0x210, rd(m, 0x210) | (1u << 2));
        wr(m, 0x208, rd(m, 0x208) | (1u << 6));
        wr(m, 0x20c, rd(m, 0x20c) | (1u << 2));
        udelay(10);
        wr(m, 0x18c, gfs | 0x100);
        udelay(10);
        wr(m, 0x18c, (gfs | 0x100) & ~0x20u);
        udelay(10);
        wr(m, 0x210, rd(m, 0x210) & ~(1u << 2));
        wr(m, 0x208, rd(m, 0x208) & ~(1u << 6));
        wr(m, 0x20c, rd(m, 0x20c) & ~(1u << 2));
        udelay(10);
    }
    auto r = (volatile uint8_t*)mm::map_mmio(ROT_PHYS, 0x2000);
    uint32_t v = rd(r, 0x70);
    LOG("dsp", "rotator: version %x, gfs %x cc %x", v, rd(m, 0x18c), rd(m, 0x0e0));
    if (v == 0 || v == 0xffffffffu) return;
    wr(r, 0x20, 0);
    wr(r, 0x28, 3);
    g_rotr = r;
}

// The panel's place of the shadow's (x, y, w, h) when turned by r.
void rot_dest(int r, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* dx, uint32_t* dy) {
    if (r == 90) *dx = FB_W - y - h, *dy = x;
    else if (r == 180) *dx = FB_W - x - w, *dy = FB_H - y - h;
    else *dx = y, *dy = FB_H - x - w;
}

// One rotator job: bits are its turn (1 = 90 degrees clockwise, 2 = mirrored left-right,
// 4 = upside down). False on a bus error or when it does not finish.
bool rot_job(int r, uint32_t bits, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    auto R = g_rotr;
    bool side = r == 90 || r == 270;
    uint32_t sw = side ? FB_H : FB_W, sh = side ? FB_W : FB_H, dx, dy;
    rot_dest(r, x, y, w, h, &dx, &dy);
    constexpr uint32_t PACK = (3u << 24) | (2u << 16) | (0u << 8) | 1u;   // A R G B
    wr(R, 0x110c, (uint32_t)g_shadow_phys);
    wr(R, 0x1168, (uint32_t)(g_panel_phys + ((uint64_t)dy * FB_W + dx) * 4));
    wr(R, 0x111c, sw * 4);
    wr(R, 0x1178, FB_W * 4);
    wr(R, 0x1138, (bits << 9) | (1u << 8));        // RGB, the turn, ROT_EN, no downscale
    wr(R, 0x1128, PACK);
    wr(R, 0x1154, PACK);
    // linear, 64x64 tiles, interleaved, tight, 4 components of 8 bits, 4 bytes, alpha
    wr(R, 0x1124, (1u << 22) | (1u << 17) | (3u << 13) | (3u << 9) | (1u << 8) | (3u << 6) |
                      (3u << 4) | (3u << 2) | 3u);
    wr(R, 0x1108, (h << 16) | w);
    wr(R, 0x1200, (y << 16) | x);
    wr(R, 0x1208, (sh << 16) | sw);
    wr(R, 0x28, 3);
    wr(R, 0x20, 3);
    wr(R, 0x30, 1);
    uint32_t st = 0;
    for (int i = 0; i < 20000 && !((st = rd(R, 0x24)) & 3); i++) udelay(5);
    wr(R, 0x20, 0);
    wr(R, 0x28, 3);
    if ((st & 3) == 1) return true;
    wr(R, 0x74, 1);                                // a bus error or a hang: reset it
    LOG("dsp", "rotator: job %dx%d at %d,%d status %x", w, h, x, y, st);
    return false;
}

// Pixels of (x, y, w, h) that the panel shows wrongly for r (at most 1000 counted).
uint32_t rot_wrong(int r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t pitch = r == 90 || r == 270 ? FB_H : FB_W, bad = 0;
    for (uint32_t ly = y; ly < y + h && bad < 1000; ly++)
        for (uint32_t lx = x; lx < x + w; lx++) {
            uint32_t px = r == 90 ? FB_W - 1 - ly : r == 180 ? FB_W - 1 - lx : ly;
            uint32_t py = r == 90 ? lx : r == 180 ? FB_H - 1 - ly : FB_H - 1 - lx;
            if (((g_panel[(size_t)py * FB_W + px] ^ g_shadow[(size_t)ly * pitch + lx]) & 0xffffff) &&
                ++bad >= 1000)
                break;
        }
    return bad;
}

const uint32_t g_rot_bits[4] = {0, 1, 6, 7};   // 0, 90, 180, 270

// The rotator turns (x, y, w, h); false: the CPU must. g_rot_lock held, the lines written back.
bool rot_hw(int r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_rotr || !w || !h) return false;
    int k = r / 90;
    if (!rot_job(r, g_rot_bits[k], x, y, w, h)) { g_rotr = nullptr; return false; }
    if (g_rot_checks[k] <= 0) return true;
    uint32_t bad = rot_wrong(r, x, y, w, h);
    if (!bad) { g_rot_checks[k]--; return true; }
    LOG("dsp", "rotator: %d degrees with bits %d: %d pixels wrong", r, g_rot_bits[k], bad);
    g_rotr = nullptr;
    return false;
}

// Writes the shadow's lines of (x, y, w, h) back to memory, for DMA_P or the rotator.
void shadow_clean(int r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t pitch = r == 90 || r == 270 ? FB_H : FB_W;
    if (x == 0 && w == pitch) {
        dcache_clean(g_shadow + (size_t)y * pitch, (size_t)h * pitch * 4);
        return;
    }
    for (uint32_t ly = y; ly < y + h; ly++) dcache_clean(g_shadow + (size_t)ly * pitch + x, (size_t)w * 4);
}

// Puts the shadow's (x, y, w, h) on the screen as g_rot says. g_rot_lock held.
void present(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    int r = g_rot;
    if (r == 0 || g_rotr) shadow_clean(r, x, y, w, h);
    if (r != 0 && !rot_hw(r, x, y, w, h)) rot_copy(r, x, y, w, h);
    uint64_t src = r == 0 ? g_shadow_phys : g_panel_phys;
    if (src != g_src) {                            // shown from the next frame on
        g_src = src;
        wr(g_mdp, 0x90008, (uint32_t)src);
    }
}

// ---- the MDP's hardware pointer on DMA_P (mdp_cursor.c): up to 64x64 ARGB pixels blended
// over the picture at a place on the panel. The window system's image and place are kept, the
// image turned as the screen is, and cut at the panel's edges inside a box of fixed size. The
// box's size and buffer are set once; after that a move changes the place register, and at an
// edge the buffer's contents.
uint32_t g_cur_img[MOS_CURSOR_SIZE * MOS_CURSOR_SIZE];
uint32_t* g_cur_buf;
uint64_t g_cur_phys;
int g_cur_x, g_cur_y, g_cur_hx, g_cur_hy;
bool g_cur_vis, g_cur_on, g_cur_new;
int g_cur_cut[3];              // the image's place in the box (dx, dy) and its turn

void cursor_off() {
    if (!g_cur_on) return;
    wr(g_mdp, 0x90060, rd(g_mdp, 0x90060) & ~1u);
    g_cur_on = false;
}

void cursor_show() {           // g_rot_lock held
    constexpr int S = MOS_CURSOR_SIZE;
    if (!g_cur_buf || !g_cur_vis) {
        cursor_off();
        return;
    }
    int r = g_direct ? 0 : g_rot, lx = g_cur_x - g_cur_hx, ly = g_cur_y - g_cur_hy, px, py;
    if (r == 90) px = FB_W - S - ly, py = lx;
    else if (r == 180) px = FB_W - S - lx, py = FB_H - S - ly;
    else if (r == 270) px = ly, py = FB_H - S - lx;
    else px = lx, py = ly;
    if (px <= -S || py <= -S || px >= (int)FB_W || py >= (int)FB_H) {
        cursor_off();
        return;
    }
    // The box DMA_P blends stays S x S and on the panel: at an edge it stops there and the image
    // moves inside it (dx, dy), its cut part left out. Changing the box's size or buffer on every
    // move along an edge starves the picture (blue lines), so only its contents change.
    int bx0 = px < 0 ? 0 : px > (int)FB_W - S ? (int)FB_W - S : px;
    int by0 = py < 0 ? 0 : py > (int)FB_H - S ? (int)FB_H - S : py;
    int dx = px - bx0, dy = py - by0;
    uint32_t pos = ((uint32_t)by0 << 16) | (uint32_t)bx0;
    int cut[3] = {dx, dy, r};
    if (g_cur_on && !g_cur_new && !memcmp(cut, g_cur_cut, sizeof cut)) {
        wr(g_mdp, 0x9004c, pos);
        return;
    }
    memcpy(g_cur_cut, cut, sizeof cut);
    g_cur_new = false;
    uint32_t* b = g_cur_buf;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++) {
            int ix = x - dx, iy = y - dy, sx, sy;   // the image's box pixel <- the image
            if (ix < 0 || iy < 0 || ix >= S || iy >= S) {
                b[y * S + x] = 0;
                continue;
            }
            if (r == 90) sx = iy, sy = S - 1 - ix;
            else if (r == 180) sx = S - 1 - ix, sy = S - 1 - iy;
            else if (r == 270) sx = S - 1 - iy, sy = ix;
            else sx = ix, sy = iy;
            b[y * S + x] = g_cur_img[sy * S + sx];
        }
    dcache_clean(b, (size_t)S * S * 4);
    wr(g_mdp, 0x9004c, pos);
    if (g_cur_on) return;
    wr(g_mdp, 0x90044, ((uint32_t)S << 16) | (uint32_t)S);
    wr(g_mdp, 0x90048, (uint32_t)g_cur_phys);
    wr(g_mdp, 0x90064, 0);
    wr(g_mdp, 0x90060, (1u << 1) | 1u);           // per-pixel alpha, on
    g_cur_on = true;
}

void touch_out(int dx, int dy, uint32_t b, uint32_t x, uint32_t y, uint32_t f) {
    int r = g_rot;
    if (r == 90) input::touch(dy, -dx, b, y, FB_H - 1, FB_W - 1 - x, FB_W - 1, f);
    else if (r == 180) input::touch(-dx, -dy, b, FB_W - 1 - x, FB_W - 1, FB_H - 1 - y, FB_H - 1, f);
    else if (r == 270) input::touch(-dy, dx, b, FB_H - 1 - y, FB_H - 1, x, FB_W - 1, f);
    else input::touch(dx, dy, b, x, FB_W - 1, y, FB_H - 1, f);
}

// ---- the motion sensors on GSBI12's QUP (GPIO 44 SDA, 45 SCL; board-blue.c): an MPU-3050
// gyroscope at 0x68 and, behind it, a BMA250 accelerometer at 0x18, reachable while the
// MPU-3050 passes its auxiliary bus through (USER_CTRL's AUX_IF_EN clear). Both run from L9.
constexpr uint64_t GSBI12_PHYS = 0x12480000, QUP12_PHYS = 0x124A0000;
constexpr uint32_t MPU_ADDR = 0x68, ACC_ADDR = 0x18;
volatile uint8_t* g_qup12;

bool sens_write(uint32_t addr, uint8_t reg, uint8_t v) {
    uint8_t b[2] = {reg, v};
    return qup_xfer(g_qup12, addr, b, 2, nullptr, 0);
}
bool sens_read(uint32_t addr, uint8_t reg, uint8_t* buf, int len) {
    return qup_xfer(g_qup12, addr, &reg, 1, nullptr, 0) && qup_xfer(g_qup12, addr, nullptr, 0, buf, len);
}

void sens_qup_init() {
    auto gcc = (volatile uint8_t*)mm::map_mmio(GCC_PHYS, 0x4000);
    auto tl = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS + 0x1000, 0x1000);
    auto gsbi = (volatile uint8_t*)mm::map_mmio(GSBI12_PHYS, 0x1000);
    g_qup12 = (volatile uint8_t*)mm::map_mmio(QUP12_PHYS, 0x1000);
    wr(tl, 0x2C0, (1u << 2) | (1u << 6));          // GPIO 44, 45: function 1, 4 mA, no pull
    wr(tl, 0x2D0, (1u << 2) | (1u << 6));
    // GSBIn_HCLK_CTL 0x29C0 + 0x20 (n - 1), QUP_MD +8, QUP_NS +0xC, RESET +0x1C
    wr(gcc, 0x2B20, rd(gcc, 0x2B20) | (1u << 4));
    wr(gcc, 0x2B28, 0x000100FB);                   // 24 MHz, as for GSBI3
    wr(gcc, 0x2B2C, 0x00FC005B);
    wr(gcc, 0x2B2C, 0x00FC005B | (1u << 8));
    wr(gcc, 0x2B2C, 0x00FC005B | (1u << 8) | (1u << 11));
    wr(gcc, 0x2B2C, 0x00FC005B | (1u << 8) | (1u << 11) | (1u << 9));
    wr(gcc, 0x2B3C, rd(gcc, 0x2B3C) & ~1u);
    udelay(100);
    wr(gsbi, 0, 2u << 4);                          // I2C
    udelay(10);
}

void sensors(void*) {
    sched::sleep_ms(500);
    ssbi((0x0BF << 8) | 0x80 | (2 << 4) | 0x08);   // L9 bank 2: normal range, no fine step
    ssbi((0x0BE << 8) | 0xC0 | 27);                // 1.5 V + 27 x 50 mV = 2.85 V, on, high power
    sched::sleep_ms(10);
    // LVS4, 1.8 V from S4, powers the bus's pull-ups (board-blue.c enables it with L9):
    // VS control 0x066, bit 7 on, bits 5..4 = 1 controlled by this register, bit 6 kept
    int lvs = ssbi((1u << 24) | (0x066u << 8));
    if (lvs >= 0) ssbi((0x066u << 8) | (uint32_t)((lvs & 0x40) | 0x90));
    sched::sleep_ms(10);
    sens_qup_init();
    uint8_t who = 0, uc = 0, pm = 0;
    if (!sens_read(MPU_ADDR, 0x00, &who, 1)) { LOG("sens", "no MPU-3050: %x", g_qerr); return; }
    sens_read(MPU_ADDR, 0x3D, &uc, 1);
    sens_read(MPU_ADDR, 0x3E, &pm, 1);
    LOG("sens", "MPU-3050 id %x user_ctrl %x pwr_mgm %x", who, uc, pm);
    sens_write(MPU_ADDR, 0x3E, 0x00);              // awake, internal oscillator
    sens_write(MPU_ADDR, 0x3D, (uint8_t)(uc & ~0x20)); // AUX_IF_EN off: the pass-through
    sched::sleep_ms(5);
    uint8_t id = 0;
    if (!sens_read(ACC_ADDR, 0x00, &id, 1)) { LOG("sens", "no BMA250: %x", g_qerr); return; }
    sens_write(ACC_ADDR, 0x0F, 0x03);              // +-2 g
    sens_write(ACC_ADDR, 0x10, 0x0B);              // 62.5 Hz bandwidth
    sens_write(ACC_ADDR, 0x11, 0x00);              // normal mode
    LOG("sens", "BMA250 id %x", id);
    // Upright reads +y (as Android's axes), the top to the left +x. A new side counts after
    // three readings in a row, and only when the phone leans more than about 35 degrees from
    // flat and clearly one way.
    int target = 0, cand = -1, seen = 0, wait = 0;
    for (;;) {
        sched::sleep_ms(200);
        if (wait) wait--;
        uint8_t b[6];
        if (!sens_read(ACC_ADDR, 0x02, b, 6)) continue;
        int x = (int16_t)(b[0] | b[1] << 8) >> 6, y = (int16_t)(b[2] | b[3] << 8) >> 6,
            z = (int16_t)(b[4] | b[5] << 8) >> 6;
        int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, c = -1;
        if (ax * ax + ay * ay > 150 * 150) {
            if (ay > 2 * ax) c = y > 0 ? 0 : 180;
            else if (ax > 2 * ay) c = x > 0 ? 90 : 270;
        }
        if (c >= 0 && c != target) {
            seen = c == cand ? seen + 1 : 1;
            cand = c;
            if (seen >= 3) {
                target = c;
                wait = 0;
                LOG("sens", "turned to %d (acc %d %d %d)", c, x, y, z);
            }
        } else {
            cand = -1;
        }
        // The window system follows (it sets the mode); a half turn keeps the mode.
        // Once the window system runs, it moves to the shadow even upright (a cached picture).
        if (!ipc::display_owned() || wait || (target == g_rot && !g_direct)) continue;
        auto& m = dev::display::mode();
        bool land = m.width > m.height, want = target == 90 || target == 270;
        if (want != land || g_direct) {
            g_next = target;
            dev::display::mode_stale();
            if (want) dev::display::request_mode(FB_H, FB_W);
            else dev::display::request_mode(FB_W, FB_H);
            wait = 10;
        } else {
            sched::MutexGuard g(g_rot_lock);
            g_rot = g_next = target;
            if (want) present(0, 0, FB_H, FB_W);
            else present(0, 0, FB_W, FB_H);
            cursor_show();
        }
    }
}

void touch(void*) {
    sched::sleep_ms(300);                          // L17 settles and the chip boots
    qup_init();
    uint8_t f11_data = 0, f01_data = 0, f11_ctrl = 0, f11_query = 0;
    bool any = false;
    for (uint32_t a = 0xE9; a >= 0x0A && a <= 0xE9; a -= 6) {
        uint8_t d[6];
        if (!tp_read(a, d, 6)) { LOG("tp", "pdt read at %x failed: %x", a, g_qerr); return; }
        LOG("tp", "pdt %x: F%02x query %x cmd %x ctrl %x data %x irqs %d", a, d[5], d[0], d[1],
            d[2], d[3], d[4] & 7);
        if (!d[5]) break;
        any = true;
        if (d[5] == 0x01) f01_data = d[3];
        if (d[5] == 0x11) { f11_data = d[3]; f11_ctrl = d[2]; f11_query = d[0]; }
    }
    if (!any || !f11_data) { LOG("tp", "no 2D sensor"); return; }
    uint8_t c[4] = {}, q = 0;
    tp_read(f11_ctrl + 6, c, 4);
    tp_read(f11_query + 1, &q, 1);
    uint32_t xmax = c[0] | (c[1] & 0xF) << 8, ymax = c[2] | (c[3] & 0xF) << 8;
    static const int nf_tab[] = {1, 2, 3, 4, 5, 10, 0, 0};
    int nf = nf_tab[q & 7], sb = nf / 4 + (nf % 4 ? 1 : 0);
    LOG("tp", "ClearPad: %d fingers, x 0..%d, y 0..%d", nf, xmax, ymax);
    if (!xmax || !ymax || !nf || sb + 5 > 16) return;
    // Sony's board data: the tall modules (y to 1332 or 1336) start the screen 49 or 55 rows in,
    // above a dead strip; screen pixels are 720 x 1280.
    uint32_t off = ymax >= 1336 ? 55 : ymax >= 1332 ? 49 : 0;
    // As a touchpad: a sliding finger moves the pointer by its own movement, and a short tap
    // that hardly moves clicks where the pointer is, so it is easy to aim at small targets.
    // A touch soon after a tap and near it holds the button down, as on a laptop's touchpad:
    // sliding then drags (a window by its title bar, a scroll bar), and lifting at once makes
    // the second click of a double click.
    bool was = false, drag = false;
    uint32_t lx = 0, ly = 0, tx = 0, ty = 0;
    int polls = 0, moved = 0, logged = 0, since_tap = 1000;
    for (;;) {
        sched::sleep_ms(20);
        if (since_tap < 1000) since_tap++;
        bool down;
        uint32_t x, y;
        if (g_inj_on) {
            down = g_inj_down;
            x = g_inj_x > 719 ? 719 : g_inj_x;
            y = g_inj_y > 1279 ? 1279 : g_inj_y;
            if (!down) g_inj_on = false;
        } else {
            uint8_t irq, b[16];
            if (!tp_read(f01_data + 1, &irq, 1)) continue;
            if (!tp_read(f11_data, b, sb + 5)) continue;
            down = (b[0] & 3) != 0;
            x = (uint32_t)b[sb] << 4 | (b[sb + 2] & 0xF);
            y = (uint32_t)b[sb + 1] << 4 | b[sb + 2] >> 4;
            if (down && off && y + 12 < off) down = false;   // the dead strip
            y = y > off ? y - off : 0;
            if (x > 719) x = 719;
            if (y > 1279) y = 1279;
        }
        // Every report also carries the finger's place, so a touch on the window system's
        // on-screen keyboard can press the key under it.
        if (down && !was) {
            polls = moved = 0;
            int ax = (int)x - (int)tx, ay = (int)y - (int)ty;
            drag = since_tap < 20 && (ax < 0 ? -ax : ax) + (ay < 0 ? -ay : ay) < 120;
            if (logged < 5) { LOG("tp", "touch %d,%d%s", x, y, drag ? " (drag)" : ""); logged++; }
            touch_out(0, 0, drag, x, y, MOS_MOUSE_TOUCH_START);
        } else if (down) {
            int dx = (int)x - (int)lx, dy = (int)y - (int)ly;
            polls++;
            moved += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
            if (dx || dy) touch_out(dx * 3 / 2, dy * 3 / 2, drag, x, y, 0);
        } else if (was) {
            if (drag) {                                    // the button comes up
                touch_out(0, 0, 0, lx, ly, 0);
                since_tap = 1000;
            } else if (polls < 12 && moved < 24) {         // a tap: under 1/4 s and still
                touch_out(0, 0, 1, lx, ly, 0);
                touch_out(0, 0, 0, lx, ly, 0);
                since_tap = 0;
                tx = lx;
                ty = ly;
            }
            touch_out(0, 0, 0, lx, ly, MOS_MOUSE_TOUCH_END);
        }
        if (down) { lx = x; ly = y; }
        was = down;
    }
}

void report(void*) {
    g_panic_restart = true;          // restart into the installed system: its last_kmsg holds this log
    sched::sleep_ms(2000);           // the tick and the scheduler
    if (kern::g_bootinfo.ramdisk_size || g_sd_ok) {   // a root file system: MOS stays up
        LOG("lt29i", "a root file system: staying up (reboot returns to the installed system)");
        return;
    }
    sched::sleep_ms(20000);          // time to look at the screen
    if (usb_configured()) sched::sleep_ms(40000);   // and to read the log over USB
    display_status("end");
    restart();
}

} // namespace

// The MSM8960's KPSS counts are unstable: one read can return a stray value (Linux's
// MSM_CLOCK_FLAGS_UNSTABLE_COUNT). Read until two successive reads agree, as Linux does.
uint32_t stable_count(volatile uint32_t* p) {
    uint32_t t1 = mmio_read32(p), t2 = mmio_read32(p);
    if (t2 - t1 <= 1) return t2;
    for (int n = 0; n < 5; n++) {
        t1 = mmio_read32(p);
        t2 = mmio_read32(p);
        uint32_t t3 = mmio_read32(p);
        if (t3 - t2 <= 1) return t3;
        if (t2 - t1 <= 1) return t2;
        if (t2 >= t1 && t3 >= t2) return t2;
    }
    return t2;
}

uint64_t kpss_counter() {
    uint64_t s = __atomic_load_n(&g_count_state, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t now = stable_count(g_kpss_count);
        // a step back of less than half the range is a stray read, not a wrap: keep the last count
        if (now < (uint32_t)s && (uint32_t)s - now < 0x80000000u) return s;
        uint32_t hi = (uint32_t)(s >> 32) + (now < (uint32_t)s ? 1 : 0);
        uint64_t n = ((uint64_t)hi << 32) | now;
        if (__atomic_compare_exchange_n(&g_count_state, &s, n, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return n;
    }
}

// Before kmain, on the boot page tables: the KPSS block through the early device window (kept by
// vmm_init; the board has no serial console to need it), the PMIC through the scratch window.
void lt29i_early() {
    g_kpss = (volatile uint8_t*)early_device_map(KPSS_PHYS);
    g_kpss0 = g_kpss + CPU0_VIEW;
    platform_reserve(RAMCON_PHYS, RAMCON_PHYS + RAMCON_SIZE);   // kept for the RAM console
    wdt_arm(30 * SLEEP_HZ);
    g_ssbi = (volatile uint8_t*)early_scratch_map(SSBI_PHYS);
    int v = ssbi((1u << 24) | (VIB_DRV << 8));
    if (v >= 0) {
        g_vib_base = v & ~0xfc;                 // manual mode, level 0 (as Linux sets it up)
        ssbi((VIB_DRV << 8) | (uint32_t)g_vib_base);
    }
    // the debug timer: 27 MHz / 4, free-running from 0, no match yet
    wr(g_kpss, DGT_EN, 0);
    wr(g_kpss, DGT_CLEAR, 0);
    wr(g_kpss, DGT_CLK_CTL, 3);
    wr(g_kpss, DGT_MATCH, ~0u);
    wr(g_kpss, DGT_EN, 1);
    uint32_t c0 = rd(g_kpss0, DGT_COUNT);
    spin(1000000);
    if (rd(g_kpss0, DGT_COUNT) == c0) {           // not counting: nothing below can be timed
        for (int i = 0; i < 3; i++) {
            vib(true);
            spin(20000000);
            vib(false);
            spin(10000000);
        }
        restart();
    }
    g_kpss_count = (volatile uint32_t*)(g_kpss0 + DGT_COUNT);
}

// After vmm_init (the scratch window is gone): the PMIC gets a lasting mapping, the tick starts.
bool kpss_timer_start(uint32_t hz, InterruptHandler h) {
    g_ssbi = (volatile uint8_t*)mm::map_mmio(SSBI_PHYS, 0x1000);
    uint32_t period = (SLEEP_HZ + hz / 2) / hz;    // 33 counts: 993 Hz for 1000
    g_tick = h;
    set_handler(IRQ_GPT, kpss_irq);
    gic_set_edge(IRQ_GPT, true);                  // rising edge, as Linux's device tree says
    wr(g_kpss, GPT_EN, 0);
    wr(g_kpss, GPT_CLEAR, 0);
    wr(g_kpss, GPT_MATCH, period - 1);
    wr(g_kpss, GPT_EN, TIMER_EN | TIMER_CLR_ON_MATCH);
    irq_enable(IRQ_GPT);
    // Interrupts are still masked here: a few periods on, the GPT should have moved and the
    // distributor should hold its interrupt pending. If not, say which (the boot goes on).
    uint32_t c0 = rd(g_kpss, GPT_COUNT);
    udelay(5000);
    if (rd(g_kpss, GPT_COUNT) == c0) buzzes(1, 200);
    else if (!gic_pending(IRQ_GPT)) buzzes(2, 200);
    LOG("timer", "KPSS GPT %u Hz, tick every %u counts", SLEEP_HZ, period);
    return true;
}

// The second core's tick: its own (banked) GPT and private interrupt, set up as CPU 0's.
void kpss_timer_start_cpu() {
    uint32_t period = (SLEEP_HZ + kern::TIMER_HZ / 2) / kern::TIMER_HZ;
    gic_set_edge(IRQ_GPT, true);
    wr(g_kpss, GPT_EN, 0);
    wr(g_kpss, GPT_CLEAR, 0);
    wr(g_kpss, GPT_MATCH, period - 1);
    wr(g_kpss, GPT_EN, TIMER_EN | TIMER_CLR_ON_MATCH);
    irq_enable(IRQ_GPT);
}

// Starting the second Krait core (Linux 3.4 arch/arm/mach-msm: platsmp.c, scm.c, scm-boot.c,
// spm_devices.c). The secure monitor (TrustZone) is told where the core starts, then the core's
// power rail (its SAW) is turned on and the core is taken out of reset through its ACC.
namespace {
constexpr uint64_t ACC0_PHYS = 0x02088000, SAW0_PHYS = 0x02089000, CORE_STRIDE = 0x10000;
constexpr uint32_t SCM_SVC_BOOT = 1, SCM_BOOT_ADDR = 1, SCM_FLAG_COLDBOOT_CPU1 = 1, SCM_INTERRUPTED = 1;

void dcache_op(const void* p, size_t n, bool clean) {
    for (uintptr_t a = (uintptr_t)p & ~63u; a < (uintptr_t)p + n; a += 64) {
        if (clean) asm volatile("mcr p15, 0, %0, c7, c14, 1" ::"r"(a) : "memory");   // DCCIMVAC
        else asm volatile("mcr p15, 0, %0, c7, c6, 1" ::"r"(a) : "memory");          // DCIMVAC
    }
    asm volatile("dsb sy" ::: "memory");
}

// One SCM command: a header, the command words, a response header (scm.c's layout).
int scm_call(uint32_t svc, uint32_t cmd, const uint32_t* args, int nargs) {
    alignas(64) static uint32_t buf[16];
    int len = 16 + nargs * 4 + 12;
    memset(buf, 0, sizeof buf);
    buf[0] = (uint32_t)len;                  // total length
    buf[1] = 16;                             // command words
    buf[2] = 16 + nargs * 4;                 // response header
    buf[3] = (svc << 10) | cmd;
    for (int i = 0; i < nargs; i++) buf[4 + i] = args[i];
    dcache_op(buf, sizeof buf, true);
    uint32_t phys = (uint32_t)mm::kernel_virt_to_phys(buf);
    int context = 0;
    register uint32_t r0 asm("r0");
    do {
        r0 = 1;
        register uint32_t r1 asm("r1") = (uint32_t)(uintptr_t)&context;
        register uint32_t r2 asm("r2") = phys;
        asm volatile(".arch_extension sec\n smc #0" : "+r"(r0) : "r"(r1), "r"(r2) : "r3", "memory");
    } while (r0 == SCM_INTERRUPTED);
    if (r0) return (int)r0;
    volatile uint32_t* done = &buf[buf[2] / 4 + 2];
    for (int i = 0; i < 100000; i++) {
        dcache_op((const void*)done, 4, false);
        if (*done) return 0;
        udelay(10);
    }
    return -100;                             // no response
}
}  // namespace

// The PM8921's real-time clock (rtc-pm8xxx.c, base 0x11D): a 32-bit seconds count read from
// 0x123..0x126, little endian; byte 0 is read again to catch a carry between the reads.
// Setting it, as pm8xxx_rtc_set_time does: stop the count, write byte 0 as 0, bytes 1..3, then
// byte 0 (0x11F..0x122), and start it again with the control register as it was.
// The display core's mode hook: 720x1280 is the panel itself, 1280x720 the rotated shadow.
bool lt29i_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out) {
    if (!g_panel) {              // out holds the panel's mode until the first turn
        g_panel = out->kernel;
        g_panel_phys = out->phys;
        g_src = g_panel_phys;
        rot_init();
    }
    bool land = w == FB_H && h == FB_W;
    if (!land && (w != FB_W || h != FB_H)) return false;
    int r = g_next;
    if (land != (r == 90 || r == 270)) r = land ? 90 : 0;
    if (!g_shadow) {
        uint64_t pa = mm::alloc_pages((size_t)FB_W * FB_H * 4 / 4096);
        if (!pa) return false;
        g_shadow_phys = pa;
        g_shadow = mm::phys_to_virt<uint32_t>(pa);
    }
    memset(g_shadow, 0, (size_t)FB_W * FB_H * 4);
    sched::MutexGuard g(g_rot_lock);
    g_rot = r;
    g_direct = false;
    if (r != 0 && g_src != g_panel_phys) {         // the shadow is now sideways: show the panel's
        g_src = g_panel_phys;                      // buffer until the first flush fills it
        wr(g_mdp, 0x90008, (uint32_t)g_src);
    }
    cursor_show();
    out->phys = g_shadow_phys;
    out->kernel = g_shadow;
    out->cache_bits = 0;
    out->width = w;
    out->height = h;
    out->pitch = w * 4;
    return true;
}

// A pointer placed over USB (tools/mos-input.ps1): X, Y are pixels of the screen as it is turned.
void lt29i_pointer(uint32_t x, uint32_t y, uint32_t buttons) {
    bool land = !g_direct && (g_rot == 90 || g_rot == 270);
    input::pointer(x, land ? FB_H - 1 : FB_W - 1, y, land ? FB_W - 1 : FB_H - 1, buttons);
}

void lt29i_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (g_direct) return;        // the panel is drawn on directly (the console's flush too)
    sched::MutexGuard g(g_rot_lock);
    present(x, y, w, h);
}

bool lt29i_cursor_image(const uint32_t* argb, int hot_x, int hot_y) {
    if (!g_mdp) return false;
    sched::MutexGuard g(g_rot_lock);
    if (!g_cur_buf) {
        uint64_t pa = mm::alloc_pages(MOS_CURSOR_SIZE * MOS_CURSOR_SIZE * 4 / 4096);
        if (!pa) return false;
        g_cur_phys = pa;
        g_cur_buf = mm::phys_to_virt<uint32_t>(pa);
        LOG("dsp", "hardware pointer on");
    }
    memcpy(g_cur_img, argb, sizeof g_cur_img);
    g_cur_new = true;
    g_cur_hx = hot_x;
    g_cur_hy = hot_y;
    cursor_show();
    return true;
}

void lt29i_cursor_move(int x, int y, bool visible) {
    sched::MutexGuard g(g_rot_lock);
    g_cur_x = x;
    g_cur_y = y;
    g_cur_vis = visible;
    cursor_show();
}

bool lt29i_rtc_set(uint32_t secs) {
    int ctrl = ssbi((1u << 24) | (0x11Du << 8));
    if (ctrl < 0) return false;
    bool ok = ssbi((0x11Du << 8) | (uint32_t)(ctrl & ~0x80)) >= 0 && ssbi(0x11Fu << 8) >= 0;
    for (int i = 1; ok && i < 4; i++) ok = ssbi(((0x11Fu + i) << 8) | ((secs >> (8 * i)) & 0xff)) >= 0;
    ok = ok && ssbi((0x11Fu << 8) | (secs & 0xff)) >= 0;
    return ssbi((0x11Du << 8) | (uint32_t)(ctrl | 0x80)) >= 0 && ok;
}

bool lt29i_rtc(uint32_t* secs) {
    for (int tries = 0; tries < 3; tries++) {
        int b[4];
        for (int i = 0; i < 4; i++)
            if ((b[i] = ssbi((1u << 24) | ((0x123u + i) << 8))) < 0) return false;
        int again = ssbi((1u << 24) | (0x123u << 8));
        if (again < 0) return false;
        if (again != b[0]) continue;
        *secs = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
        int ctrl = ssbi((1u << 24) | (0x11Du << 8));
        return ctrl >= 0 && (ctrl & 0x80);       // RTC_ENABLE
    }
    return false;
}


bool lt29i_cpu_on(uint64_t mpidr, uint32_t entry_phys) {
    if (!g_kpss || mpidr != 1) return false;
    uint32_t args[2] = {SCM_FLAG_COLDBOOT_CPU1, entry_phys};
    int r = scm_call(SCM_SVC_BOOT, SCM_BOOT_ADDR, args, 2);
    if (r) {
        kern::kprintf("[smp] the secure monitor refused the start address: %d\n", r);
        return false;
    }
    volatile uint8_t* saw = (volatile uint8_t*)mm::map_mmio(SAW0_PHYS + CORE_STRIDE, 0x1000);
    volatile uint8_t* acc = (volatile uint8_t*)mm::map_mmio(ACC0_PHYS + CORE_STRIDE, 0x1000);
    wr(saw, 0x14, 0xA4);                     // SAW2 VCTL: the core's rail on
    dsb_sy();
    udelay(512);
    wr(acc, 0x04, 0x109);                    // ACC: clamps, then out of reset (platsmp.c)
    wr(acc, 0x04, 0x101);
    dsb_sy();
    udelay(1);
    wr(acc, 0x04, 0x121);
    dsb_sy();
    udelay(2);
    wr(acc, 0x04, 0x120);
    dsb_sy();
    udelay(2);
    wr(acc, 0x04, 0x100);
    dsb_sy();
    udelay(100);
    wr(acc, 0x04, 0x180);
    dsb_sy();
    return true;
}

// kmain's progress (1 kmain, 2 pmm, 3 vmm and heap, 4 platform, 5 interrupts on). After
// vmm_init the PMIC needs a lasting mapping (the scratch window is gone); the screen comes on.
void boot_stage(int n) {
    if (!g_kpss) return;                       // not the LT29i
    if (n == 3) {
        g_ssbi = (volatile uint8_t*)mm::map_mmio(SSBI_PHYS, 0x1000);
        g_tlmm = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS, 0x1000);
        g_imem = (volatile uint8_t*)mm::map_mmio(IMEM_PHYS, 0x1000);
        ramcon_attach();
        screen_on();
    }
}

// The microSD card on SDCC3 (MOS may write to it: it is the user's card, not the phone's
// storage). One block per command, as the eMMC.
dev::BlockDevice g_sdcard;
int sd_read(dev::BlockDevice*, uint64_t lba, uint32_t count, void* buf) {
    sched::MutexGuard g(g_sdc_lock);
    use(g_s3);
    alignas(4) static uint32_t blk[128];
    for (uint8_t* p = (uint8_t*)buf; count; count--, lba++, p += 512) {
        if (sdc_read_block(17, g_s3.hc ? (uint32_t)lba : (uint32_t)lba * 512, blk) < 0) return -1;
        memcpy(p, blk, 512);
    }
    return 0;
}
int sd_write(dev::BlockDevice*, uint64_t lba, uint32_t count, const void* buf) {
    sched::MutexGuard g(g_sdc_lock);
    use(g_s3);
    alignas(4) static uint32_t blk[128];
    for (const uint8_t* p = (const uint8_t*)buf; count; count--, lba++, p += 512) {
        memcpy(blk, p, 512);
        if (sdc_write_block(g_s3.hc ? (uint32_t)lba : (uint32_t)lba * 512, blk) < 0) return -1;
    }
    return 0;
}

// As Linux's board-blue-storage.c: the slot's supplies are L6 (the card, 2.95 V) and L7 (the
// pads, 2.95 V) behind a load switch on the PMIC's MPP 4; its pads at TLMM 0x20a4 (8 mA, pull-ups
// on CMD and DATA); card detect on PMIC GPIO 26 (SD_CARD_DET_N). The boot loader leaves the slot
// off, so the card is started from scratch: CMD0, CMD8, ACMD41, CMD2/3, the CSD, then 24 MHz and
// a 4-bit bus. Called with g_sdc_lock held.
constexpr uint64_t SDC3_PHYS = 0x12180000;
void sd_init() {
    uint32_t reg = 0x150u + 26 - 1;                 // GPIO 26: an input with a pull-down
    static const uint8_t banks[] = {0x05, 0x10, 0x28, 0x30, 0x40, 0x58};
    for (uint8_t v : banks) ssbi((reg << 8) | 0x80u | v);
    // A restart keeps the PMIC's supplies on, so a card set up by the last system (or the last
    // MOS) would still be in its old state: power-cycle it first.
    ssbi((0x053 << 8) | 0x24);                     // MPP 4 low: the load switch off
    ssbi((0x0B8 << 8) | 0x40 | 29);                // L6 off (pull-down on)
    udelay(100000);
    ssbi((0x0B9 << 8) | 0x80 | (2 << 4) | 0x08);   // L6 bank 2: normal range, no fine step
    ssbi((0x0B8 << 8) | 0xC0 | 29);                // 1.5 V + 58 x 25 mV = 2.95 V, on
    ssbi((0x0BB << 8) | 0x80 | (2 << 4) | 0x08);   // L7 likewise
    ssbi((0x0BA << 8) | 0xC0 | 29);
    ssbi((0x053 << 8) | 0x25);                     // MPP 4: digital output (S4 level), high
    auto tl = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS + 0x2000, 0x1000);
    uint32_t pads = rd(tl, 0xA4);
    wr(tl, 0xA4, (pads & ~0xDFFFu) | 0x1EDB);
    udelay(10000);
    LOG("sd", "card detect %d, pads %x", pm_rt(192 + 26 - 1), pads);
    g_gco = 0x2860;
    g_sdc = (volatile uint8_t*)mm::map_mmio(SDC3_PHYS, 0x1000);
    LOG("sd", "left by the boot loader: hclk %x md %x ns %x, power %x clock %x", rd(g_gcc, 0x2860),
        rd(g_gcc, 0x2868), rd(g_gcc, 0x286C), rd(g_sdc, 0x00), rd(g_sdc, 0x04));
    wr(g_gcc, 0x2860, rd(g_gcc, 0x2860) | (1u << 4));        // bus clock
    wr(g_gcc, 0x2870, rd(g_gcc, 0x2870) & ~1u);              // out of reset
    sdc_clock(0x0001000F, 0x0010005B);                       // 400 kHz: PLL8 / 4 x 1/240
    sdc_wr(0x2C, 0);
    sdc_wr(0x3C, 0);                                         // polled
    uint32_t clk = (1u << 8) | (1u << 12) | (2u << 14) | (2u << 23);   // on, 1 bit, flow control
    sdc_wr(0x04, clk);
    sdc_wr(0x00, 3);                                         // power on
    udelay(2000);
    sdc_cmd(0, 0, R_NONE);
    udelay(1000);
    bool v2 = sdc_cmd(8, 0x1AA, R_SHORT) == 0 && (g_resp[0] & 0xFFF) == 0x1AA;
    uint32_t ocr = 0;
    for (int i = 0; i < 2000 && !(ocr & 0x80000000u); i++) {
        if (sdc_cmd(55, 0, R_SHORT) == 0 &&
            sdc_cmd(41, (v2 ? 0x40000000u : 0) | 0x00FF8000u, R_SHORT | R_NOCRC) == 0)
            ocr = g_resp[0];
        if (!(ocr & 0x80000000u)) udelay(1000);
    }
    if (!(ocr & 0x80000000u)) {
        LOG("sd", "no card (v2 %d, ocr %x, status %x)", v2, ocr, rd(g_sdc, 0x34));
        return;
    }
    g_s3.hc = v2 && (ocr & 0x40000000u);
    if (sdc_cmd(2, 0, R_LONG | R_NOCRC) < 0) { LOG("sd", "CMD2 failed"); return; }
    LOG("sd", "manufacturer %x", g_resp[0] >> 24);   // not the rest of the CID: it holds a serial
    if (sdc_cmd(3, 0, R_SHORT) < 0) { LOG("sd", "CMD3 failed"); return; }
    g_rca = g_resp[0] >> 16;
    if (sdc_cmd(9, g_rca << 16, R_LONG | R_NOCRC) < 0) { LOG("sd", "CSD read failed"); return; }
    uint64_t sectors;
    if (g_resp[0] >> 30) {                                   // CSD 2.0: (C_SIZE + 1) x 512 KiB
        sectors = ((uint64_t)(((g_resp[1] & 0x3F) << 16) | (g_resp[2] >> 16)) + 1) * 1024;
    } else {                                                 // CSD 1.0
        uint32_t bl = (g_resp[1] >> 16) & 0xF, cs = ((g_resp[1] & 0x3FF) << 2) | (g_resp[2] >> 30);
        uint32_t mult = (g_resp[2] >> 15) & 7;
        sectors = ((uint64_t)(cs + 1) << (mult + 2) << bl) / 512;
    }
    sdc_clock(0x000100FB, 0x00FC005B);                       // 24 MHz
    if (sdc_cmd(7, g_rca << 16, R_SHORT) < 0 || !sdc_ready()) { LOG("sd", "select failed"); return; }
    bool wide = sdc_cmd(55, g_rca << 16, R_SHORT) == 0 && sdc_cmd(6, 2, R_SHORT) == 0;
    if (wide) sdc_wr(0x04, clk | (2u << 10));                // 4-bit bus
    if (!g_s3.hc) sdc_cmd(16, 512, R_SHORT);
    g_s3.regs = g_sdc; g_s3.gco = g_gco; g_s3.rca = g_rca; g_s3.hz = 24000000;
    g_sdc_hz = 24000000;
    alignas(4) static uint32_t b0[128];
    if (sdc_read_block(17, 0, b0) < 0) { LOG("sd", "the first block does not read"); return; }
    LOG("sd", "microSD: %s, rca %x, %s bus, 24 MHz, %u MiB", g_s3.hc ? "SDHC/SDXC" : "SDSC",
        g_rca, wide ? "4-bit" : "1-bit", (uint32_t)(sectors / 2048));
    kern::ksnprintf(g_sdcard.name, sizeof g_sdcard.name, "mmcblk1");
    g_sdcard.sectors = sectors;
    g_sdcard.read = sd_read;
    g_sdcard.write = sd_write;
    g_sd_ok = true;
}

static bool boot_word(const char* w) {               // is w a word of the command line?
    size_t n = strlen(w);
    for (const char* p = boot_args(); p && *p;) {
        while (*p == ' ') p++;
        const char* e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == n && !memcmp(p, w, n)) return true;
        p = e;
    }
    return false;
}

// "install-sd" on the command line (make lt29i LT29I_CMDLINE=install-sd): copy the root file
// system the boot image carries in RAM to the microSD card, as one MOSFS partition (type 0x4D)
// from sector 2048, and write a partition table for it. This erases the card. The partition
// table goes last, so an interrupted copy leaves no MOS partition behind.
void sd_install() {
    auto& bi = kern::g_bootinfo;
    const uint8_t* src = (const uint8_t*)mm::phys_to_virt(bi.ramdisk_addr);
    uint32_t n = (uint32_t)(bi.ramdisk_size / 512), start = 2048;
    if (!n || start + n > g_sdcard.sectors) { LOG("install", "no root file system to copy, or no room"); return; }
    LOG("install", "copying the root file system (%u MiB) to the microSD card", n / 2048);
    for (uint32_t i = 0; i < n; i += 64) {
        uint32_t c = n - i < 64 ? n - i : 64;
        if (sd_write(&g_sdcard, start + i, c, src + (uint64_t)i * 512) < 0) {
            LOG("install", "writing sector %u failed: the card has no MOS partition", start + i);
            return;
        }
        if (i % (n / 10 / 64 * 64 + 64) == 0) LOG("install", "%u%%", (uint32_t)((uint64_t)i * 100 / n));
    }
    alignas(4) static uint8_t blk[512];
    for (uint32_t i = 0; i < n; i += 997) {                  // check a sample read back
        if (sd_read(&g_sdcard, start + i, 1, blk) < 0 || memcmp(blk, src + (uint64_t)i * 512, 512)) {
            LOG("install", "sector %u reads back wrong: the card has no MOS partition", start + i);
            return;
        }
    }
    memset(blk, 0, sizeof blk);
    uint8_t* e = blk + 446;                                  // one entry, LBA only (CHS "too big")
    e[1] = e[2] = e[3] = e[5] = e[6] = e[7] = 0xFE;
    e[4] = 0x4D;
    for (int b = 0; b < 4; b++) { e[8 + b] = (uint8_t)(start >> (8 * b)); e[12 + b] = (uint8_t)(n >> (8 * b)); }
    blk[510] = 0x55; blk[511] = 0xAA;
    if (sd_write(&g_sdcard, 0, 1, blk) < 0) { LOG("install", "writing the partition table failed"); return; }
    LOG("install", "done: MOS boots from the microSD card from now on");
}

void emmc_attach(uint32_t hz);
void emmc_init();

void lt29i_storage() {
    emmc_init();
    {
        sched::MutexGuard g(g_sdc_lock);
        sd_init();
    }
    // "install-sd" on the command line copies the RAM disk to the card; "ram-root" leaves the
    // card out, so a new build runs from the root file system it carries.
    if (g_sd_ok && boot_word("install-sd")) sd_install();
    if (g_sd_ok && boot_word("ram-root")) { LOG("sd", "ram-root: the card is not used"); return; }
    if (g_sd_ok) dev::block_register(&g_sdcard);    // scans its partitions: outside the lock
}

void emmc_init() {
    g_gcc = (volatile uint8_t*)mm::map_mmio(GCC_PHYS, 0x4000);
    g_sdc = (volatile uint8_t*)mm::map_mmio(SDC1_PHYS, 0x1000);
    LOG("mmc", "left by the bootloader: hclk %x md %x ns %x, power %x clock %x, version %x",
        rd(g_gcc, 0x2820), rd(g_gcc, 0x2828), rd(g_gcc, 0x282C), rd(g_sdc, 0x00), rd(g_sdc, 0x04),
        rd(g_sdc, 0x50));
    // The bootloader leaves the card selected (tran state) on an 8-bit bus at 48 MHz: find its
    // address with CMD13 and keep that setup.
    bool keep = false;
    for (uint32_t r = 1; r <= 4 && !keep; r++) {
        int rc = sdc_cmd(13, r << 16, R_SHORT);
        LOG("mmc", "CMD13 rca %u: %d, card status %x", r, rc, rc == 0 ? g_resp[0] : 0);
        if (rc == 0) {
            g_rca = r;
            uint32_t state = (g_resp[0] >> 9) & 0xF;
            if (state == 3 && sdc_cmd(7, r << 16, R_SHORT) == 0) state = 4;   // stby -> tran
            keep = state == 4 && sdc_ready();
        }
    }
    if (keep) { emmc_attach(48000000); return; }
    wr(g_gcc, 0x2820, rd(g_gcc, 0x2820) | (1u << 4));        // bus clock
    wr(g_gcc, 0x2830, rd(g_gcc, 0x2830) & ~1u);
    sdc_clock(0x0001000F, 0x0010005B);                       // 400 kHz: PLL8 / 4 x 1/240
    sdc_wr(0x2C, 0);
    sdc_wr(0x3C, 0);                                         // polled
    sdc_wr(0x04, (1u << 8) | (1u << 12) | (2u << 14) | (2u << 23));   // on, 1 bit, flow control
    sdc_wr(0x00, 3 | (1u << 6));                             // power on, open drain
    udelay(1000);
    sdc_cmd(0, 0, R_NONE);
    udelay(1000);
    uint32_t ocr = 0;
    for (int i = 0; i < 1000 && !(ocr & 0x80000000u); i++) {
        if (sdc_cmd(1, 0x40FF8080, R_SHORT | R_NOCRC) == 0) ocr = g_resp[0];
        if (!(ocr & 0x80000000u)) udelay(1000);
    }
    if (!(ocr & 0x80000000u)) { LOG("mmc", "no eMMC (ocr %x, status %x)", ocr, rd(g_sdc, 0x34)); return; }
    if (sdc_cmd(2, 0, R_LONG | R_NOCRC) < 0) { LOG("mmc", "CMD2 failed"); return; }
    LOG("mmc", "manufacturer %x", g_resp[0] >> 24);   // not the rest of the CID: it holds a serial
    if (sdc_cmd(3, g_rca << 16, R_SHORT) < 0) { LOG("mmc", "CMD3 failed"); return; }
    sdc_wr(0x00, 3);                                         // push-pull
    sdc_clock(0x000100FB, 0x00FC005B);                       // 24 MHz (legacy timing, 1 bit)
    if (sdc_cmd(7, g_rca << 16, R_SHORT) < 0 || !sdc_ready()) { LOG("mmc", "select failed"); return; }
    emmc_attach(24000000);
}

void emmc_attach(uint32_t hz) {
    g_sdc_hz = hz;
    g_s1.regs = g_sdc; g_s1.gco = g_gco; g_s1.rca = g_rca; g_s1.hz = hz;
    alignas(4) static uint32_t ext[128];
    if (sdc_read_block(8, 0, ext) < 0) { LOG("mmc", "EXT_CSD read failed"); return; }
    uint32_t sectors = ext[212 / 4];
    LOG("mmc", "eMMC: rca %u, %u MHz, EXT_CSD rev %d, %u sectors (%u MiB)", g_rca, hz / 1000000,
        ((uint8_t*)ext)[192], sectors, sectors / 2048);
    kern::ksnprintf(g_emmc.name, sizeof g_emmc.name, "mmcblk0");
    g_emmc.sectors = sectors;
    g_emmc.read = emmc_read;
    g_emmc.write = emmc_write;
    dev::block_register(&g_emmc);
}

void lt29i_late() {
    if (kern::test_mode()) return;     // the test result reports instead (lt29i_exit)
    touch_power();                     // before the key thread polls the PMIC too
    lt29i_usb();
    sched::start(sched::create_kernel_thread("lt29i-keys", keys, nullptr));
    sched::start(sched::create_kernel_thread("lt29i-touch", touch, nullptr));
    sched::start(sched::create_kernel_thread("lt29i-sensors", sensors, nullptr));
    dev::display::set_touch();         // the window system shows its on-screen keyboard
    sched::start(sched::create_kernel_thread("lt29i-report", report, nullptr));
}

void lt29i_reboot() {
    g_panic_restart = true;
    restart();
}

void lt29i_exit(uint32_t code) {
    g_pet = false;
    if (code != 0) g_panic_restart = true;
    if (code == 0) buzzes(3, 200);
    else buzzes(2, 1000);
    restart();
}

} // namespace arch
