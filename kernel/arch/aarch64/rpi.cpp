// Raspberry Pi 3 (BCM2837): interrupt controllers, VideoCore mailbox (framebuffer, clocks,
// power), GPIO function select, and reset / power-off through the PM watchdog.
//
// Interrupt numbering follows the GIC so the rest of the kernel does not care:
//   SGI 0-15  -> BCM2836 per-core mailbox 0 bits (inter-processor interrupts)
//   PPI 26/27/29/30 -> the per-core generic timer lines (CNTHP, CNTV, CNTPS, CNTPNS)
//   32-63     -> BCM2835 GPU interrupts 0-31 (bank 1)
//   64-95     -> BCM2835 GPU interrupts 32-63 (bank 2)
//   96-103    -> BCM2835 ARM basic interrupts 0-7 (bank 0)
#include "arch/aarch64/platform.h"
#include "arch/aarch64/fdt.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "mm/mm.h"
#include "drivers/display.h"
#include "mos_common.h"

namespace arch {

uint64_t bcm_periph_base() { return 0x3F000000ull; }

// ---------------------------------------------------------------- interrupt controllers
namespace {

volatile uint32_t* g_local;   // BCM2836 local peripherals (0x40000000)
volatile uint32_t* g_armctl;  // BCM2835 ARM interrupt controller (0x7E00B200 bus)
uint32_t g_enabled[3];        // bank 1, bank 2, basic: what we enabled (pending bits are raw)

enum : uint32_t {
    L_TIMER_CTL = 0x40, L_MBOX_CTL = 0x50, L_IRQ_SRC = 0x60, L_MBOX_SET = 0x80, L_MBOX_CLR = 0xC0,
    A_BASIC_PEND = 0x00, A_PEND1 = 0x04, A_PEND2 = 0x08, A_EN1 = 0x10, A_EN2 = 0x14, A_EN_BASIC = 0x18,
    A_DIS1 = 0x1C, A_DIS2 = 0x20, A_DIS_BASIC = 0x24,
};

inline uint32_t core_id() { return (uint32_t)(MOS_SYSREG_READ(mpidr_el1) & 3); }
inline uint32_t lrd(uint32_t off) { return g_local[off / 4]; }
inline void lwr(uint32_t off, uint32_t v) { g_local[off / 4] = v; }
inline uint32_t ard(uint32_t off) { return g_armctl[off / 4]; }
inline void awr(uint32_t off, uint32_t v) { g_armctl[off / 4] = v; }

// local timer source bit <-> PPI number
constexpr int k_timer_ppi[4] = {29, 30, 26, 27};

void bcm_init_cpu(int) {
    uint32_t c = core_id();
    lwr(L_MBOX_CLR + 16 * c, 0xFFFFFFFFu);   // stale IPIs
    lwr(L_MBOX_CTL + 4 * c, 1);              // mailbox 0 -> IRQ
}

uint32_t bcm_ack() {
    uint32_t c = core_id();
    uint32_t src = lrd(L_IRQ_SRC + 4 * c);
    if (src & 0x8) return 27;                // CNTV first: the scheduler tick
    for (int b = 0; b < 3; b++)
        if (src & (1u << b)) return (uint32_t)k_timer_ppi[b];
    if (src & 0x10) {
        uint32_t m = lrd(L_MBOX_CLR + 16 * c);
        if (m) {
            int bit = __builtin_ctz(m);
            lwr(L_MBOX_CLR + 16 * c, 1u << bit);
            return (uint32_t)bit;
        }
    }
    if (src & 0x100 && g_armctl) {
        uint32_t p = ard(A_PEND1) & g_enabled[0];
        if (p) return 32 + (uint32_t)__builtin_ctz(p);
        p = ard(A_PEND2) & g_enabled[1];
        if (p) return 64 + (uint32_t)__builtin_ctz(p);
        p = ard(A_BASIC_PEND) & 0xFF & g_enabled[2];
        if (p) return 96 + (uint32_t)__builtin_ctz(p);
    }
    return 1023;
}

int bcm_irq_of(uint32_t ack) { return ack >= 1020 ? -1 : (int)ack; }
void bcm_eoi(uint32_t) {}   // level-triggered sources are cleared at the device

void bcm_enable(int irq) {
    if (irq < 16) return;    // mailbox bits are always on
    if (irq < 32) {
        for (int b = 0; b < 4; b++)
            if (k_timer_ppi[b] == irq) {
                uint32_t off = L_TIMER_CTL + 4 * core_id();
                lwr(off, lrd(off) | (1u << b));
            }
        return;
    }
    if (!g_armctl) return;
    if (irq < 64) {
        g_enabled[0] |= 1u << (irq - 32);
        awr(A_EN1, 1u << (irq - 32));
    } else if (irq < 96) {
        g_enabled[1] |= 1u << (irq - 64);
        awr(A_EN2, 1u << (irq - 64));
    } else if (irq < 104) {
        g_enabled[2] |= 1u << (irq - 96);
        awr(A_EN_BASIC, 1u << (irq - 96));
    }
}

void bcm_send_ipi(int cpu, int irq) {
    asm volatile("dsb ishst" ::: "memory");
    uint32_t c = (uint32_t)(g_cpus[cpu].mpidr & 3);
    lwr(L_MBOX_SET + 16 * c, 1u << (irq & 31));
}

const IrqChip k_bcm = {"BCM2836", bcm_init_cpu, bcm_ack, bcm_irq_of, bcm_eoi, bcm_enable, bcm_send_ipi};

} // namespace

bool bcm_intc_probe() {
    fdt::Node n;
    uint64_t base, size;
    if (!fdt::find_compatible("brcm,bcm2836-l1-intc", 0, &n) || !fdt::reg(n, 0, &base, &size)) return false;
    g_local = (volatile uint32_t*)mm::map_mmio(base, 0x100);
    uint64_t abase = 0;
    if ((fdt::find_compatible("brcm,bcm2836-armctrl-ic", 0, &n) || fdt::find_compatible("brcm,bcm2835-armctrl-ic", 0, &n)) &&
        fdt::reg(n, 0, &abase, &size)) {
        g_armctl = (volatile uint32_t*)mm::map_mmio(abase, 0x200);
        awr(A_DIS1, 0xFFFFFFFFu);
        awr(A_DIS2, 0xFFFFFFFFu);
        awr(A_DIS_BASIC, 0xFFFFFFFFu);
    }
    lwr(0x0C, 0);   // GPU interrupts -> core 0
    g_irqchip = &k_bcm;
    bcm_init_cpu(0);
    LOG("irq", "BCM2836 local controller at %lx, BCM2835 ARM controller at %lx", base, abase);
    return true;
}

// <irq flags> on the local controller, <bank irq> on the ARM controller.
int bcm_dt_irq(const fdt::Node& parent, const uint32_t* cells, int n) {
    if (n < 2) return -1;
    if (fdt::is_compatible(parent, "brcm,bcm2836-l1-intc")) {
        if (cells[0] < 4) return k_timer_ppi[cells[0]];
        if (cells[0] == 9) return 23;   // PMU
        return -1;                      // 8 = the ARM controller itself
    }
    uint32_t bank = cells[0], irq = cells[1];
    if (bank == 0 && irq < 8) return 96 + (int)irq;
    if (bank == 1 && irq < 32) return 32 + (int)irq;
    if (bank == 2 && irq < 32) return 64 + (int)irq;
    return -1;
}

// ---------------------------------------------------------------- mailbox
namespace {

constexpr uint32_t MBOX_READ = 0x00, MBOX_STATUS = 0x18, MBOX_WRITE = 0x20;
constexpr uint32_t MBOX_FULL = 1u << 31, MBOX_EMPTY = 1u << 30, CH_PROP = 8;

alignas(64) uint32_t g_mbox_buf[64];
volatile uint32_t* g_mbox;   // after vmm_init
kern::IrqSpinlock g_mbox_lock;

void dcache_civac(const void* p, size_t n) {
    for (uint64_t a = (uint64_t)p & ~63ull; a < (uint64_t)p + n; a += 64) asm volatile("dc civac, %0" ::"r"(a) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

// Run the property request in g_mbox_buf through the mailbox registers at `regs`.
bool mbox_call(volatile uint32_t* regs) {
    uint32_t bus = (uint32_t)mm::kernel_virt_to_phys(g_mbox_buf) | 0xC0000000u;   // uncached alias
    dcache_civac(g_mbox_buf, sizeof g_mbox_buf);
    for (int i = 0; i < 1000000 && (regs[MBOX_STATUS / 4] & MBOX_FULL); i++) pause();
    regs[MBOX_WRITE / 4] = bus | CH_PROP;
    for (int i = 0; i < 10000000; i++) {
        if (regs[MBOX_STATUS / 4] & MBOX_EMPTY) {
            pause();
            continue;
        }
        uint32_t r = regs[MBOX_READ / 4];
        if ((r & 0xF) == CH_PROP && (r & ~0xFu) == (bus & ~0xFu)) {
            dcache_civac(g_mbox_buf, sizeof g_mbox_buf);
            return g_mbox_buf[1] == 0x80000000u;
        }
    }
    return false;
}

} // namespace

bool rpi_mailbox_property(uint32_t* buf, uint32_t size) {
    if (size > sizeof g_mbox_buf) return false;
    kern::IrqLockGuard g(g_mbox_lock);
    if (!g_mbox) g_mbox = (volatile uint32_t*)mm::map_mmio(bcm_periph_base() + 0xB880, 0x40);
    memcpy(g_mbox_buf, buf, size);
    bool ok = mbox_call(g_mbox);
    memcpy(buf, g_mbox_buf, size);
    return ok;
}

uint32_t rpi_clock_rate(uint32_t clock_id) {
    alignas(16) uint32_t m[8] = {8 * 4, 0, 0x30002, 8, 0, clock_id, 0, 0};   // GET_CLOCK_RATE
    return rpi_mailbox_property(m, sizeof m) ? m[6] : 0;
}

bool rpi_set_power(uint32_t device, bool on) {
    alignas(16) uint32_t m[8] = {8 * 4, 0, 0x28001, 8, 0, device, on ? 3u : 2u, 0};   // SET_POWER_STATE, wait
    return rpi_mailbox_property(m, sizeof m) && (m[6] & 1) == (on ? 1u : 0u);
}

// The display, set up through the firmware before the kernel proper starts.
void rpi_boot_info(mos_bootinfo* bi) {
    volatile uint32_t* regs = (volatile uint32_t*)early_scratch_map(bcm_periph_base() + 0xB880);
    uint32_t* m = g_mbox_buf;
    // the attached display's size, unless the command line asks for one
    uint32_t w = 0, h = 0;
    const char* p = strstr(boot_args(), "video=");
    if (p) {
        p += 6;
        while (*p >= '0' && *p <= '9') w = w * 10 + (uint32_t)(*p++ - '0');
        if (*p++ == 'x')
            while (*p >= '0' && *p <= '9') h = h * 10 + (uint32_t)(*p++ - '0');
    }
    if (w < 320 || h < 200 || w > 3840 || h > 2160) {
        const uint32_t q[] = {8 * 4, 0, 0x40003, 8, 0, 0, 0, 0};   // GET_PHYSICAL_SIZE
        memcpy(m, q, sizeof q);
        w = h = 0;
        if (mbox_call(regs)) w = m[5], h = m[6];
        if (w < 800 || h < 600) w = 1024, h = 768;   // QEMU reports 640x480; no display: pick one
        if (w > 1920) h = h * 1920 / w, w = 1920;
    }
    const uint32_t req[] = {
        35 * 4, 0,
        0x48003, 8, 0, w, h,     // set physical size
        0x48004, 8, 0, w, h,     // set virtual size
        0x48009, 8, 0, 0, 0,     // set virtual offset
        0x48005, 4, 0, 32,       // set depth
        0x48006, 4, 0, 1,        // set pixel order: RGB (0x00RRGGBB words, like a UEFI GOP)
        0x40001, 8, 0, 4096, 0,  // allocate buffer -> base, size
        0x40008, 4, 0, 0,        // get pitch
        0,
    };
    memcpy(m, req, sizeof req);
    if (!mbox_call(regs) || m[20] != 32 || !m[28] || !m[33]) {
        bi->fb_addr = 0;
        return;
    }
    bi->fb_addr = m[28] & 0x3FFFFFFFu;   // bus -> ARM physical
    bi->fb_width = m[5];
    bi->fb_height = m[6];
    bi->fb_pitch = m[33];
    bi->fb_bpp = 32;
}

// A new mode at run time: the firmware gives the old buffer back and allocates one of the
// new size (the mailbox may move it).
bool rpi_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out) {
    alignas(16) uint32_t rel[6] = {6 * 4, 0, 0x48001, 0, 0, 0};   // release buffer
    rpi_mailbox_property(rel, sizeof rel);
    alignas(16) uint32_t m[35] = {
        35 * 4, 0,
        0x48003, 8, 0, w, h,
        0x48004, 8, 0, w, h,
        0x48009, 8, 0, 0, 0,
        0x48005, 4, 0, 32,
        0x48006, 4, 0, 1,
        0x40001, 8, 0, 4096, 0,
        0x40008, 4, 0, 0,
        0,
    };
    if (!rpi_mailbox_property(m, sizeof m) || m[20] != 32 || !m[28] || !m[33]) return false;
    out->phys = m[28] & 0x3FFFFFFFu;
    out->width = m[5];
    out->height = m[6];
    out->pitch = m[33];
    out->cache_bits = mm::framebuffer_cache_bits();
    out->kernel = (uint32_t*)mm::map_framebuffer(out->phys, (uint64_t)out->pitch * out->height);
    return out->width == w && out->height == h;
}

// ---------------------------------------------------------------- GPIO
void rpi_gpio_function(int pin, int fn) {
    static volatile uint32_t* gpio;
    if (!gpio) gpio = (volatile uint32_t*)mm::map_mmio(bcm_periph_base() + 0x200000, 0x100);
    volatile uint32_t* sel = gpio + pin / 10;
    int shift = (pin % 10) * 3;
    *sel = (*sel & ~(7u << shift)) | ((uint32_t)fn << shift);
}

// ---------------------------------------------------------------- reset, power off
namespace {
constexpr uint32_t PM_RSTC = 0x1C, PM_RSTS = 0x20, PM_WDOG = 0x24, PM_PASSWORD = 0x5A000000u;
volatile uint32_t* pm() { return (volatile uint32_t*)mm::map_mmio(bcm_periph_base() + 0x100000, 0x100); }

[[noreturn]] void watchdog_reset(volatile uint32_t* r) {
    r[PM_WDOG / 4] = PM_PASSWORD | 10;   // ~150 us
    r[PM_RSTC / 4] = PM_PASSWORD | (r[PM_RSTC / 4] & ~0x30u) | 0x20;   // full reset
    halt_forever();
}
} // namespace

// The firmware treats "boot partition 63" as halt: it stops instead of booting again.
void rpi_power_off() {
    volatile uint32_t* r = pm();
    uint32_t rsts = r[PM_RSTS / 4];
    r[PM_RSTS / 4] = PM_PASSWORD | (rsts & ~0xFFFFFAAAu) | 0x555;
    watchdog_reset(r);
}

[[noreturn]] void rpi_reboot() { watchdog_reset(pm()); }

} // namespace arch
