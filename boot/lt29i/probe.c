// LT29i (Sony Xperia TX) first-light probe: not MOS, a bare program that reads what MOS needs to
// know about the phone. In fastboot mode the phone's display is off, so the probe first reports
// with the vibrator, then tries the screen, then restarts the phone with the watchdog:
//
//   1 long buzz                  the probe is running
//   then 1 or 2 short buzzes     LPAE: 1 = no, 2 = yes
//   then 1 or 2 short buzzes     MMU at entry: 1 = off, 2 = on
//   then a restart into Android  (within 25 s even if something below hangs)
//   no buzz, quick restart       the PMIC bus (SSBI) did not answer
//
// The screen part reads the CPU's ID registers, the boot registers and the ATAG list, the MDP4
// display registers (where a frame buffer being scanned out is) and the KPSS timer, and draws
// them as text if the display is running. The only device registers written are the PMIC's
// vibrator drive register, the CPU's own timer and watchdog; nothing goes to the eMMC.
// See docs/ARMV7.md (stage 5).
#include <stdint.h>
#include "uefi_font.h"

uint32_t boot_regs[4];   // r0, r1, r2 at entry, CPSR (start.S)
uint32_t entry_sctlr;    // SCTLR at entry, before start.S switches the MMU and caches off
void hard_restart(void) __attribute__((noreturn));   // start.S

#ifndef MDP                  // moved by the QEMU test of the probe (fake registers in RAM)
#define MDP      0x05100000u
#endif
#ifndef KPSS_TMR
#define KPSS_TMR 0x0200a000u
#endif
#ifndef KPSS_TMR0            // CPU 0's view of the timer block: GPT and watchdog 0
#define KPSS_TMR0 0x0208a000u
#endif
#ifndef SSBI_PMIC            // SSBI controller of the PM8921, in PMIC arbiter mode
#define SSBI_PMIC 0x00500000u
#endif
#define RAM_LO   0x80000000u
#define RAM_HI   0xc0000000u

static inline uint32_t rd(uint32_t a) { return *(volatile uint32_t*)a; }
static inline void wr(uint32_t a, uint32_t v) { *(volatile uint32_t*)a = v; }

#define CP15(op1, crn, crm, op2) ({ uint32_t v_; \
    __asm__ volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 : "=r"(v_)); v_; })

// frame buffer, format-agnostic: white is every byte 0xff, black every byte 0
static uint8_t* fb;
static uint32_t fb_w, fb_h, fb_stride, fb_bpp;
static uint32_t cx, cy;
#define SCALE 2
#define COLS  (fb_w / (8 * SCALE))
#define ROWS  (fb_h / (16 * SCALE))

static void glyph(uint32_t col, uint32_t row, uint8_t ch) {
    const uint8_t* g = &mos_font8x16[ch * 16];
    for (uint32_t y = 0; y < 16 * SCALE; y++) {
        uint8_t bits = g[y / SCALE];
        uint8_t* line = fb + (row * 16 * SCALE + y) * fb_stride + col * 8 * SCALE * fb_bpp;
        for (uint32_t x = 0; x < 8 * SCALE; x++) {
            uint8_t v = (bits & (0x80 >> (x / SCALE))) ? 0xff : 0;
            for (uint32_t b = 0; b < fb_bpp; b++) *line++ = v;
        }
    }
}

static void putc_(char c) {
    if (!fb) return;
    if (c == '\n' || cx >= COLS) { cx = 0; cy++; if (c == '\n') return; }
    if (cy >= ROWS) return;
    glyph(cx++, cy, (uint8_t)c);
}
static void puts_(const char* s) { while (*s) putc_(*s++); }
static void hex(uint32_t v) {
    for (int i = 28; i >= 0; i -= 4) putc_("0123456789ABCDEF"[(v >> i) & 15]);
}
static void kv(const char* k, uint32_t v) { puts_(k); putc_(' '); hex(v); putc_(' '); }
static void nl(void) { putc_('\n'); }

static int in_ram(uint32_t a, uint32_t len) { return a >= RAM_LO && a < RAM_HI && len <= RAM_HI - a; }

static void delay(uint32_t n) { for (volatile uint32_t i = 0; i < n; i++) {} }

static void atags(uint32_t p) {
    if (!in_ram(p, 8)) { puts_("ATAGS: R2 NOT IN RAM\n"); return; }
    if (rd(p) == 0xedfe0dd0u) { kv("DTB AT", p); kv("SIZE", __builtin_bswap32(rd(p + 4))); nl(); return; }
    if (rd(p + 4) != 0x54410001u) { kv("ATAGS: NO ATAG_CORE AT", p); nl(); return; }
    for (int n = 0; n < 32 && in_ram(p, 8); n++) {
        uint32_t size = rd(p), tag = rd(p + 4);
        if (size < 2 || size > 1024 || !in_ram(p, size * 4)) break;
        if (tag == 0x54410002u) {           // ATAG_MEM: size, start
            puts_("MEM "); hex(rd(p + 12)); putc_('+'); hex(rd(p + 8)); nl();
        } else if (tag == 0x54410009u) {    // ATAG_CMDLINE
            puts_("CMDLINE: ");
            const char* s = (const char*)(p + 8);
            for (uint32_t i = 0; i < (size - 2) * 4 && s[i]; i++) putc_(s[i]);
            nl();
        } else {
            kv("TAG", tag); kv("WORDS", size);
            if (size >= 3) hex(rd(p + 8));
            nl();
        }
        p += size * 4;
    }
}

// --- watchdog, delays and the vibrator (Linux 3.4: restart.c, msm_watchdog.c, ssbi.c,
// pm8xxx-vibrator.c) ---
#define WDT0_RST   0x38
#define WDT0_EN    0x40
#define WDT0_BARK  0x4c
#define WDT0_BITE  0x5c
#define GPT_COUNT  0x08     // on Krait the GPT block starts at +4 (Linux timer.c: MSM_TMR_BASE + 4)
#define GPT_EN     0x0c
#define HZ_SLEEP   32768u

// (re)start watchdog 0 so that it resets the chip after `ticks` of the 32 kHz sleep clock
static void wdt_arm(uint32_t ticks) {
    wr(KPSS_TMR0 + WDT0_EN, 0);
    wr(KPSS_TMR0 + WDT0_RST, 1);
    wr(KPSS_TMR0 + WDT0_BARK, ticks < 0x33333 ? ticks * 5 : 0xfffff);   // after the bite
    wr(KPSS_TMR0 + WDT0_BITE, ticks);
    wr(KPSS_TMR0 + WDT0_EN, 1);
}
#define restart hard_restart

// wait on the GPT (32 kHz); if it does not count, a read budget (roughly the same time at
// about 0.5 us a device read) ends the wait anyway
static void wait_ms(uint32_t ms) {
    uint32_t t = ms * (HZ_SLEEP / 1000), t0 = rd(KPSS_TMR0 + GPT_COUNT);
    for (uint32_t n = t * 64; n; n--)
        if (rd(KPSS_TMR0 + GPT_COUNT) - t0 >= t) return;
}

// one PMIC register access through the arbiter; returns -1 on timeout or denial
static int ssbi(uint32_t cmd) {
    wr(SSBI_PMIC + 0x0, cmd);
    for (int n = 0; n < 100000; n++) {
        uint32_t st = rd(SSBI_PMIC + 0x4);
        if (st & (1u << 26)) return -1;            // TRANS_DENIED
        if (st & (1u << 27)) return st & 0xff;     // TRANS_DONE, read data in bits 0-7
    }
    return -1;
}
#define VIB_DRV 0x4a
static int vib_base = -1;    // VIB_DRV with the level bits clear (manual mode)
static int vib_init(void) {
    int v = ssbi((1u << 24) | (VIB_DRV << 8));      // read
    if (v < 0) return -1;
    vib_base = v & ~0xfc;                           // as the Linux driver sets it up
    return ssbi((VIB_DRV << 8) | (uint32_t)vib_base) < 0 ? -1 : 0;
}
static void vib(int on) {    // 3.1 V, the level Android uses on this phone
    ssbi((VIB_DRV << 8) | (uint32_t)(vib_base | (on ? 31 << 3 : 0)));
}
static void buzz(uint32_t on_ms, uint32_t off_ms) { vib(1); wait_ms(on_ms); vib(0); wait_ms(off_ms); }
static void buzzes(int n) { while (n--) buzz(200, 400); wait_ms(1200); }

// size is (height << 16) | width, as in the MDP4's DMA_P and RGB pipe registers
static int use_fb(uint32_t addr, uint32_t size, uint32_t stride) {
    uint32_t w = size & 0xffff, h = size >> 16;
    if (w == 0 || w > 2048 || h == 0 || h > 4096 || stride < w * 2 || !in_ram(addr, stride * h))
        return 0;
    uint32_t bpp = stride >= w * 4 ? 4 : stride >= w * 3 ? 3 : 2;   // no division instruction needed
    fb = (uint8_t*)addr; fb_w = w; fb_h = h; fb_stride = stride; fb_bpp = bpp;
    return 1;
}

static void report(void);

void probe_main(void) {
    wdt_arm(25 * HZ_SLEEP);                 // whatever happens below, the phone restarts
    wr(KPSS_TMR0 + GPT_EN, 1);              // the GPT times the buzzes
    uint32_t mmfr0 = CP15(0, c0, c1, 4), sctlr = entry_sctlr;
    if (vib_init() < 0) restart();
    buzz(1000, 1200);
    buzzes((mmfr0 & 15) >= 5 ? 2 : 1);
    buzzes((sctlr & 1) ? 2 : 1);
    wdt_arm(25 * HZ_SLEEP);
    report();
    restart();
}

static void report(void) {
    // the display first: without it nothing below is visible
    uint32_t dcfg = rd(MDP + 0x90000), dsize = rd(MDP + 0x90004);
    uint32_t daddr = rd(MDP + 0x90008), dstride = rd(MDP + 0x9000c);
    // DMA_P reads the frame buffer directly, or the overlay feeds it from RGB pipe 1
    if (!use_fb(daddr, dsize, dstride) &&
        !use_fb(rd(MDP + 0x40010), rd(MDP + 0x40000), rd(MDP + 0x40040) & 0xffff))
        return;   // no usable scan-out buffer (the display is off in fastboot mode)
    for (uint32_t y = 0; y < fb_h; y++)
        for (uint32_t x = 0; x < fb_w * fb_bpp; x++) fb[y * fb_stride + x] = 0;

    puts_("MOS LT29I PROBE\n\n");
    kv("R0", boot_regs[0]); kv("R1", boot_regs[1]); nl();
    kv("R2", boot_regs[2]); kv("CPSR", boot_regs[3]); nl();
    kv("SCTLR", CP15(0, c1, c0, 0)); kv("AT ENTRY", entry_sctlr); nl();
    kv("MIDR", CP15(0, c0, c0, 0)); kv("MPIDR", CP15(0, c0, c0, 5)); nl();
    uint32_t pfr1 = CP15(0, c0, c1, 1), mmfr0 = CP15(0, c0, c1, 4);
    kv("PFR0", CP15(0, c0, c1, 0)); kv("PFR1", pfr1); nl();
    kv("MMFR0", mmfr0); kv("MMFR3", CP15(0, c0, c1, 7)); nl();
    kv("ISAR0", CP15(0, c0, c2, 0)); kv("CLIDR", CP15(1, c0, c0, 1)); nl();
    puts_((mmfr0 & 15) >= 5 ? "LPAE: YES  " : "LPAE: NO  ");
    puts_(((pfr1 >> 16) & 15) ? "GENERIC TIMER: YES\n" : "GENERIC TIMER: NO\n");
    if ((pfr1 >> 16) & 15) { kv("CNTFRQ", CP15(0, c14, c0, 0)); nl(); }
    kv("TTBCR", CP15(0, c2, c0, 2)); kv("TTBR0", CP15(0, c2, c0, 0)); nl();
    kv("VBAR", CP15(0, c12, c0, 0)); nl();
    nl();

    kv("FB", (uint32_t)fb); kv("BPP", fb_bpp); nl();
    kv("DMAP CFG", dcfg); kv("SIZE", dsize); nl();
    kv("DMAP ADDR", daddr); kv("STRIDE", dstride); nl();
    kv("DMAP XY", rd(MDP + 0x90010)); kv("DSI VID", rd(MDP + 0xe0000)); nl();
    kv("RGB1 ADDR", rd(MDP + 0x40010)); kv("STRIDE", rd(MDP + 0x40040)); nl();
    kv("RGB1 SIZE", rd(MDP + 0x40000)); kv("FMT", rd(MDP + 0x40050)); nl();
    kv("OV0 CFG", rd(MDP + 0x10004)); kv("MDP 0", rd(MDP)); nl();
    nl();

#ifdef TEST_R2                 // the QEMU test passes a fake ATAG list
    boot_regs[2] = TEST_R2;
#endif
    atags(boot_regs[2]);
    nl();

    // last, in case the timer block is not clocked and the read never completes
    uint32_t g0 = rd(KPSS_TMR + 0x08), d0 = rd(KPSS_TMR + 0x28);
    delay(10000000);
    uint32_t g1 = rd(KPSS_TMR + 0x08), d1 = rd(KPSS_TMR + 0x28);
    kv("GPT", g0); kv("->", g1); nl();
    kv("DGT", d0); kv("->", d1); nl();
    kv("DGT EN", rd(KPSS_TMR + 0x2c)); kv("CLK CTL", rd(KPSS_TMR + 0x34)); nl();
    puts_("\nDONE. RESTARTING IN 20 S.\n");
    wdt_arm(25 * HZ_SLEEP);
    wait_ms(20000);
}
