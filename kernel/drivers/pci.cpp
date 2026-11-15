#include "drivers/pci.h"
#include "arch/x86_64/cpu.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"

namespace dev::pci {

static Device g_devs[64];
static int g_n;

uint32_t read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    arch::outl(0xCF8, 0x80000000u | (bus << 16) | (slot << 11) | (func << 8) | (off & 0xFC));
    return arch::inl(0xCFC);
}

void write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    arch::outl(0xCF8, 0x80000000u | (bus << 16) | (slot << 11) | (func << 8) | (off & 0xFC));
    arch::outl(0xCFC, v);
}

uint16_t read16(const Device& d, uint8_t off) {
    return (uint16_t)(read32(d.bus, d.slot, d.func, off) >> ((off & 2) * 8));
}

void write16(const Device& d, uint8_t off, uint16_t v) {
    uint32_t old = read32(d.bus, d.slot, d.func, off);
    int sh = (off & 2) * 8;
    old = (old & ~(0xFFFFu << sh)) | ((uint32_t)v << sh);
    write32(d.bus, d.slot, d.func, off, old);
}

static void probe(uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t id = read32(bus, slot, func, 0);
    if ((id & 0xFFFF) == 0xFFFF || g_n >= 64) return;
    Device& d = g_devs[g_n++];
    d.bus = bus;
    d.slot = slot;
    d.func = func;
    d.vendor = id & 0xFFFF;
    d.device = id >> 16;
    uint32_t cls = read32(bus, slot, func, 8);
    d.class_code = cls >> 24;
    d.subclass = (cls >> 16) & 0xFF;
    d.prog_if = (cls >> 8) & 0xFF;
    d.irq_line = read32(bus, slot, func, 0x3C) & 0xFF;
    for (int i = 0; i < 6; i++) d.bar[i] = read32(bus, slot, func, 0x10 + i * 4);
    LOG("pci", "%02x:%02x.%u %04x:%04x class %02x.%02x.%02x irq %u", bus, slot, func, d.vendor, d.device,
        d.class_code, d.subclass, d.prog_if, d.irq_line);
}

void enumerate() {
    if (g_n) return;
    for (int bus = 0; bus < 256; bus++)
        for (int slot = 0; slot < 32; slot++) {
            uint32_t id = read32(bus, slot, 0, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            bool multi = (read32(bus, slot, 0, 0x0C) >> 16) & 0x80;
            for (int f = 0; f < (multi ? 8 : 1); f++) probe(bus, slot, f);
        }
}

int count() { return g_n; }
const Device* get(int i) { return i < g_n ? &g_devs[i] : nullptr; }

const Device* find(uint16_t vendor, uint16_t device) {
    for (int i = 0; i < g_n; i++)
        if (g_devs[i].vendor == vendor && g_devs[i].device == device) return &g_devs[i];
    return nullptr;
}

const Device* find_class(uint8_t cls, uint8_t sub, uint8_t prog_if) {
    for (int i = 0; i < g_n; i++)
        if (g_devs[i].class_code == cls && g_devs[i].subclass == sub && g_devs[i].prog_if == prog_if) return &g_devs[i];
    return nullptr;
}

void enable_bus_master(const Device& d) {
    write16(d, 0x04, read16(d, 0x04) | 0x0006); // memory space + bus master
}

uint64_t bar_address(const Device& d, int i) {
    uint32_t b = d.bar[i];
    if (b & 1) return b & ~3u; // I/O BAR
    uint64_t a = b & ~0xFu;
    if (((b >> 1) & 3) == 2 && i < 5) a |= (uint64_t)d.bar[i + 1] << 32;
    return a;
}

uint8_t read8(const Device& d, uint8_t off) {
    return (uint8_t)(read32(d.bus, d.slot, d.func, off) >> ((off & 3) * 8));
}

uint32_t read32(const Device& d, uint8_t off) { return read32(d.bus, d.slot, d.func, off); }

uint8_t find_capability(const Device& d, uint8_t id, uint8_t start) {
    if (!(read16(d, 0x06) & 0x10)) return 0; // status: capabilities list present
    uint8_t p = start ? read8(d, start + 1) : (uint8_t)(read8(d, 0x34) & 0xFC);
    for (int guard = 0; p && guard < 48; guard++) {
        if (read8(d, p) == id) return p;
        p = read8(d, p + 1) & 0xFC;
    }
    return 0;
}

// INTx lines 0..15 map to vectors VEC_PCI_BASE + line; each line has a small handler chain.
struct IrqSlot {
    IrqHandler h;
    void* ctx;
};
static constexpr int MAX_SHARED = 6;
static IrqSlot g_irq[16][MAX_SHARED];
static bool g_routed[16];
static kern::IrqSpinlock g_irq_lock;

template <int LINE>
static void irq_entry(arch::InterruptFrame*) {
    for (int i = 0; i < MAX_SHARED; i++) {
        IrqSlot s = g_irq[LINE][i];
        if (s.h) s.h(s.ctx);
    }
}

template <int... L>
struct IrqTable {
    static constexpr arch::InterruptHandler entries[] = {irq_entry<L>...};
};
using Lines = IrqTable<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15>;

bool register_irq(const Device& d, IrqHandler h, void* ctx) {
    uint8_t line = d.irq_line;
    if (!line || line >= 16) return false;
    kern::IrqLockGuard g(g_irq_lock);
    int slot = -1;
    for (int i = 0; i < MAX_SHARED; i++)
        if (!g_irq[line][i].h) { slot = i; break; }
    if (slot < 0) return false;
    g_irq[line][slot].ctx = ctx;
    __atomic_store_n(&g_irq[line][slot].h, h, __ATOMIC_RELEASE);
    if (!g_routed[line]) {
        g_routed[line] = true;
        arch::set_handler(arch::VEC_PCI_BASE + line, Lines::entries[line]);
        // ISA routing honours the ACPI interrupt source overrides (level/polarity of PCI links)
        arch::ioapic_route_isa(line, arch::VEC_PCI_BASE + line, 0);
    }
    return true;
}

} // namespace dev::pci
