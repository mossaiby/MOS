#include "arch/x86_64/apic.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "mm/mm.h"
#include "core/log.h"
#include "core/kernel.h"

namespace arch {

static volatile uint32_t* g_lapic;
static volatile uint32_t* g_ioapic;
static uint32_t g_ioapic_max;
static uint32_t g_lapic_ticks_per_ms;
static uint64_t g_tsc_per_us;

enum : uint32_t {
    LAPIC_ID = 0x20,
    LAPIC_TPR = 0x80,
    LAPIC_EOI = 0xB0,
    LAPIC_SVR = 0xF0,
    LAPIC_ICR_LO = 0x300,
    LAPIC_ICR_HI = 0x310,
    LAPIC_LVT_TIMER = 0x320,
    LAPIC_LVT_LINT0 = 0x350,
    LAPIC_LVT_LINT1 = 0x360,
    LAPIC_LVT_ERROR = 0x370,
    LAPIC_TIMER_INIT = 0x380,
    LAPIC_TIMER_CUR = 0x390,
    LAPIC_TIMER_DIV = 0x3E0,
};

// xAPIC: memory-mapped registers. x2APIC (used whenever the CPU has it, and required when the
// firmware already switched to it): the same registers as MSRs 0x800 + reg/16, with a 64-bit
// ICR (destination in the high half) and a 32-bit APIC ID.
static bool g_x2apic;

static inline uint32_t lr(uint32_t reg) { return g_x2apic ? (uint32_t)rdmsr(0x800 + reg / 16) : g_lapic[reg / 4]; }
static inline void lw(uint32_t reg, uint32_t v) {
    if (g_x2apic) wrmsr(0x800 + reg / 16, v);
    else g_lapic[reg / 4] = v;
}

void pic_disable() {
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait(); // master -> 0x20 (never used, all masked)
    outb(0xA1, 0x28); io_wait();
    outb(0x21, 4); io_wait();
    outb(0xA1, 2); io_wait();
    outb(0x21, 1); io_wait();
    outb(0xA1, 1); io_wait();
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
}

static bool cpu_has_x2apic() {
    uint32_t a, b, c, d;
    cpuid(1, 0, a, b, c, d);
    return c & (1u << 21);
}

void lapic_init() {
    uint64_t base = rdmsr(MSR_APIC_BASE);
    bool x2 = (base & (1u << 10)) || cpu_has_x2apic();
    if (x2) wrmsr(MSR_APIC_BASE, base | (1u << 11) | (1u << 10)); // xAPIC -> x2APIC (both enable bits)
    else wrmsr(MSR_APIC_BASE, base | (1u << 11));
    g_x2apic = x2; // every CPU of a machine makes the same choice
    if (!x2 && !g_lapic) g_lapic = (volatile uint32_t*)mm::map_mmio(g_acpi.lapic_phys, 4096);
    lw(LAPIC_TPR, 0);
    lw(LAPIC_LVT_LINT0, 1 << 16);
    lw(LAPIC_LVT_LINT1, (1 << 16));
    lw(LAPIC_LVT_ERROR, 0xFE);
    lw(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lw(LAPIC_EOI, 0);
}

bool lapic_x2apic() { return g_x2apic; }

uint32_t lapic_id() {
    if (g_x2apic) return (uint32_t)rdmsr(0x802);
    return g_lapic ? lr(LAPIC_ID) >> 24 : 0;
}
void lapic_eoi() { lw(LAPIC_EOI, 0); }

static void icr_wait() {
    if (g_x2apic) return; // no delivery-status bit: x2APIC ICR writes are not blocking
    while (lr(LAPIC_ICR_LO) & (1 << 12)) pause();
}

static void icr_send(uint32_t dest, uint32_t lo) {
    icr_wait();
    if (g_x2apic) {
        wrmsr(0x830, (uint64_t)dest << 32 | lo);
    } else {
        lw(LAPIC_ICR_HI, dest << 24);
        lw(LAPIC_ICR_LO, lo);
    }
    icr_wait();
}

void lapic_send_ipi(uint32_t apic_id, uint8_t vector) {
    uint64_t f = irq_save();
    icr_send(apic_id, vector | (1 << 14));
    irq_restore(f);
}

void lapic_send_ipi_all_but_self(uint8_t vector) {
    uint64_t f = irq_save();
    icr_send(0, vector | (1 << 14) | (3 << 18));
    irq_restore(f);
}

void lapic_send_init(uint32_t apic_id) { icr_send(apic_id, 0x4500); } // INIT, assert

void lapic_send_sipi(uint32_t apic_id, uint8_t page) { icr_send(apic_id, 0x4600 | page); }

// ---- IOAPIC
static uint32_t io_read(uint32_t reg) {
    g_ioapic[0] = reg;
    return g_ioapic[4];
}
static void io_write(uint32_t reg, uint32_t v) {
    g_ioapic[0] = reg;
    g_ioapic[4] = v;
}

void ioapic_init() {
    g_ioapic = (volatile uint32_t*)mm::map_mmio(g_acpi.ioapic_phys, 4096);
    g_ioapic_max = (io_read(1) >> 16) & 0xFF;
    for (uint32_t i = 0; i <= g_ioapic_max; i++) {
        io_write(0x10 + i * 2, 1 << 16); // masked
        io_write(0x11 + i * 2, 0);
    }
    LOG("apic", "IOAPIC with %u redirection entries", g_ioapic_max + 1);
}

void ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest, bool level, bool active_low) {
    uint32_t pin = gsi - g_acpi.ioapic_gsi_base;
    if (pin > g_ioapic_max) return;
    uint32_t lo = vector | (level ? (1 << 15) : 0) | (active_low ? (1 << 13) : 0);
    io_write(0x11 + pin * 2, dest << 24);
    io_write(0x10 + pin * 2, lo);
}

void ioapic_route_isa(uint8_t irq, uint8_t vector, uint32_t dest) {
    uint32_t gsi = irq;
    bool level = false, low = false;
    for (int i = 0; i < g_acpi.iso_count; i++) {
        if (g_acpi.iso[i].source == irq) {
            gsi = g_acpi.iso[i].gsi;
            uint16_t fl = g_acpi.iso[i].flags;
            low = (fl & 3) == 3;
            level = ((fl >> 2) & 3) == 3;
        }
    }
    ioapic_route_gsi(gsi, vector, dest, level, low);
}

void ioapic_mask(uint32_t gsi, bool masked) {
    uint32_t pin = gsi - g_acpi.ioapic_gsi_base;
    if (pin > g_ioapic_max) return;
    uint32_t lo = io_read(0x10 + pin * 2);
    io_write(0x10 + pin * 2, masked ? (lo | (1 << 16)) : (lo & ~(1u << 16)));
}

// ---- timer
// Calibrate the LAPIC timer and the TSC against a fixed-frequency reference: the ACPI PM timer
// (3.579545 MHz; present on every ACPI PC, also where the 8254 PIT is gated off), else PIT
// channel 2. Both waits are bounded so a missing timer cannot hang the boot.
static bool calibrate_pm(uint32_t ms, uint64_t* tsc, uint32_t* lapic) {
    uint16_t port = g_acpi.pm_timer_port;
    if (!port) return false;
    uint32_t mask = g_acpi.pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
    uint32_t need = (uint32_t)(3579545ull * ms / 1000);
    uint32_t p0 = inl(port) & mask;
    lw(LAPIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    uint32_t p, spins = 0;
    while ((((p = inl(port) & mask) - p0) & mask) < need) {
        if (++spins > 50000000) return false; // ~ seconds of port reads: the timer is not counting
        pause();
    }
    *tsc = rdtsc() - t0;
    *lapic = 0xFFFFFFFF - lr(LAPIC_TIMER_CUR);
    // scale to exactly `ms` (the loop overshoots by one port read)
    uint32_t got = (p - p0) & mask;
    *tsc = *tsc * need / got;
    *lapic = (uint32_t)((uint64_t)*lapic * need / got);
    return true;
}

static bool calibrate_pit(uint32_t ms, uint64_t* tsc, uint32_t* lapic) {
    constexpr uint32_t PIT_HZ = 1193182;
    uint16_t count = (uint16_t)(PIT_HZ * ms / 1000);
    outb(0x61, (inb(0x61) & ~0x02) | 0x01);
    outb(0x43, 0xB0); // channel 2, lo/hi, mode 0
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);
    uint8_t v = inb(0x61) & ~1;
    outb(0x61, v);
    outb(0x61, v | 1);        // start PIT count
    lw(LAPIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    for (uint32_t spins = 0; !(inb(0x61) & 0x20); spins++) {
        if (spins > 50000000) return false;
        pause();
    }
    *tsc = rdtsc() - t0;
    *lapic = 0xFFFFFFFF - lr(LAPIC_TIMER_CUR);
    return true;
}

void timer_calibrate() {
    constexpr uint32_t MS = 20;
    lw(LAPIC_TIMER_DIV, 0x3); // divide by 16
    lw(LAPIC_LVT_TIMER, 1 << 16);
    uint64_t tsc = 0;
    uint32_t elapsed = 0;
    const char* src = "ACPI PM timer";
    if (!calibrate_pm(MS, &tsc, &elapsed)) {
        src = "PIT";
        if (!calibrate_pit(MS, &tsc, &elapsed)) kern::panic("timer: neither the ACPI PM timer nor the PIT counts");
    }
    lw(LAPIC_TIMER_INIT, 0);
    g_lapic_ticks_per_ms = elapsed / MS;
    g_tsc_per_us = tsc / (MS * 1000);
    if (!g_tsc_per_us) g_tsc_per_us = 1;
    LOG("timer", "LAPIC %u ticks/ms (div 16), TSC %lu MHz (%s), %s", g_lapic_ticks_per_ms, g_tsc_per_us, src,
        g_x2apic ? "x2APIC" : "xAPIC");
}

void timer_start(uint32_t hz) {
    lw(LAPIC_TIMER_DIV, 0x3);
    lw(LAPIC_LVT_TIMER, VEC_LAPIC_TIMER | (1 << 17)); // periodic
    lw(LAPIC_TIMER_INIT, g_lapic_ticks_per_ms * 1000 / hz);
}

uint64_t tsc_per_us() { return g_tsc_per_us; }

void udelay(uint64_t us) {
    uint64_t end = rdtsc() + us * (g_tsc_per_us ? g_tsc_per_us : 1000);
    while (rdtsc() < end) pause();
}

} // namespace arch
