#include "arch/x86_64/apic.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "mm/mm.h"
#include "core/log.h"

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

static inline uint32_t lr(uint32_t reg) { return g_lapic[reg / 4]; }
static inline void lw(uint32_t reg, uint32_t v) { g_lapic[reg / 4] = v; }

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

void lapic_init() {
    if (!g_lapic) g_lapic = (volatile uint32_t*)mm::map_mmio(g_acpi.lapic_phys, 4096);
    wrmsr(MSR_APIC_BASE, rdmsr(MSR_APIC_BASE) | (1 << 11));
    lw(LAPIC_TPR, 0);
    lw(LAPIC_LVT_LINT0, 1 << 16);
    lw(LAPIC_LVT_LINT1, (1 << 16));
    lw(LAPIC_LVT_ERROR, 0xFE);
    lw(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lw(LAPIC_EOI, 0);
}

uint32_t lapic_id() { return g_lapic ? lr(LAPIC_ID) >> 24 : 0; }
void lapic_eoi() { lw(LAPIC_EOI, 0); }

static void icr_wait() {
    while (lr(LAPIC_ICR_LO) & (1 << 12)) pause();
}

void lapic_send_ipi(uint32_t apic_id, uint8_t vector) {
    uint64_t f = irq_save();
    icr_wait();
    lw(LAPIC_ICR_HI, apic_id << 24);
    lw(LAPIC_ICR_LO, vector | (1 << 14));
    icr_wait();
    irq_restore(f);
}

void lapic_send_ipi_all_but_self(uint8_t vector) {
    uint64_t f = irq_save();
    icr_wait();
    lw(LAPIC_ICR_HI, 0);
    lw(LAPIC_ICR_LO, vector | (1 << 14) | (3 << 18));
    icr_wait();
    irq_restore(f);
}

void lapic_send_init(uint32_t apic_id) {
    icr_wait();
    lw(LAPIC_ICR_HI, apic_id << 24);
    lw(LAPIC_ICR_LO, 0x4500); // INIT, assert
    icr_wait();
}

void lapic_send_sipi(uint32_t apic_id, uint8_t page) {
    icr_wait();
    lw(LAPIC_ICR_HI, apic_id << 24);
    lw(LAPIC_ICR_LO, 0x4600 | page);
    icr_wait();
}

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
void timer_calibrate() {
    constexpr uint32_t PIT_HZ = 1193182;
    constexpr uint32_t MS = 20;
    uint16_t count = PIT_HZ * MS / 1000;
    outb(0x61, (inb(0x61) & ~0x02) | 0x01);
    outb(0x43, 0xB0); // channel 2, lo/hi, mode 0
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);
    uint8_t v = inb(0x61) & ~1;
    outb(0x61, v);
    lw(LAPIC_TIMER_DIV, 0x3); // divide by 16
    lw(LAPIC_LVT_TIMER, 1 << 16);
    outb(0x61, v | 1);        // start PIT count
    lw(LAPIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    while (!(inb(0x61) & 0x20)) pause();
    uint64_t t1 = rdtsc();
    uint32_t elapsed = 0xFFFFFFFF - lr(LAPIC_TIMER_CUR);
    lw(LAPIC_TIMER_INIT, 0);
    g_lapic_ticks_per_ms = elapsed / MS;
    g_tsc_per_us = (t1 - t0) / (MS * 1000);
    if (!g_tsc_per_us) g_tsc_per_us = 1;
    LOG("timer", "LAPIC %u ticks/ms (div 16), TSC %lu MHz", g_lapic_ticks_per_ms, g_tsc_per_us);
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
