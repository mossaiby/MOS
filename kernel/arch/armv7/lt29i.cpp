// Sony Xperia TX (LT29i, Qualcomm MSM8960): the parts of the board MOS needs before it has a
// screen. The phone's Krait CPU has no ARM generic timer, so the KPSS timer block gives the
// system counter (the debug timer, DGT: 27 MHz / 4, free-running) and the tick (general-purpose
// timer 0 at 32768 Hz, clearing on match, PPI 18: the event timer Linux's qcom-timer uses). Watchdog 0 restarts the phone if MOS stops ticking, and the PMIC's
// vibrator reports how far the boot got (docs/ARMV7.md, stage 6):
//
//   no buzz, restart after ~30 s     hung before the KPSS timer was set up
//   3 long buzzes, restart           the KPSS debug timer does not count
//   1 long buzz                      the kernel runs (ATAGs read, timer counting)
//   then 1 short                     the tick timer does not count (boot goes on)
//   then 2 short                     it counts, but the GIC never sees its interrupt
//   then 3 short buzzes, restart     timer interrupts and the scheduler work (normal boot)
//   then nothing, restart after ~30 s   hung before the scheduler ran a thread
//   2 long buzzes, restart           kernel panic (or failed kernel tests)
//   3 short buzzes, restart          the kernel tests passed (the "test" command line)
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
#include "core/time.h"
#include "mm/mm.h"
#include "sched/sched.h"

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
    for (volatile uint32_t i = 0; i < n; i++) {}
}

void kpss_irq(InterruptFrame* f) {
    kpss_counter();                              // keeps the 64-bit count current
    if (++g_ticks % kern::TIMER_HZ == 0 && g_pet) wr(g_kpss0, WDT0_RST, 1);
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

void report(void*) {
    sched::sleep_ms(2000);           // the tick and the scheduler
    buzzes(3, 200);
    sched::sleep_ms(2000);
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
    buzz(1000, 800);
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

// kmain's progress: one short buzz per stage (1 kmain, 2 pmm, 3 vmm and heap, 4 platform,
// 5 interrupts on). After vmm_init the PMIC needs a lasting mapping (the scratch window is gone).
void boot_stage(int n) {
    if (!g_kpss) return;                       // not the LT29i
    if (n == 3) {
        g_ssbi = (volatile uint8_t*)mm::map_mmio(SSBI_PHYS, 0x1000);
        g_tlmm = (volatile uint8_t*)mm::map_mmio(TLMM_PHYS, 0x1000);
        g_imem = (volatile uint8_t*)mm::map_mmio(IMEM_PHYS, 0x1000);
        ramcon_attach();
    }
    buzz(150, 650);
}

void lt29i_late() {
    if (kern::test_mode()) return;     // the test result reports instead (lt29i_exit)
    sched::start(sched::create_kernel_thread("lt29i-report", report, nullptr));
}

void lt29i_exit(uint32_t code) {
    g_pet = false;
    if (code != 0) g_panic_restart = true;
    if (code == 0) buzzes(3, 200);
    else buzzes(2, 1000);
    restart();
}

} // namespace arch
