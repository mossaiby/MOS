// PC PCI host bridge: configuration mechanism #1, BARs assigned by the firmware, INTx on the
// I/O APIC (the GSI from the ACPI _PRT methods, else the ISA line from the Interrupt Line
// register), MSI to the boot CPU's local APIC.
#include "drivers/pci_host.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"
#include "core/spinlock.h"

namespace arch {

namespace {

uint32_t cfg_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    return 0x80000000u | (bus << 16) | (slot << 11) | (func << 8) | (off & 0xFC);
}

// One handler per vector, with a context pointer: the IDT handlers take a frame only.
struct Slot {
    void (*fn)(void*);
    void* ctx;
};
constexpr int INTX_LINES = 24;   // GSIs 0..23 (the first I/O APIC) -> VEC_PCI_BASE + gsi
constexpr int MSI_VECTORS = 16;  // VEC_PCI_BASE + INTX_LINES + n
Slot g_intx[INTX_LINES];
Slot g_msi[MSI_VECTORS];
// How the _PRT said a GSI is triggered (an ISA line goes through the MADT's overrides instead).
struct Mode {
    bool known, level, active_low;
};
Mode g_mode[INTX_LINES];
kern::IrqSpinlock g_cfg_lock;   // the 0xCF8 address and 0xCFC data accesses are a pair

template <int N>
void intx_entry(InterruptFrame*) {
    Slot s = g_intx[N];
    if (s.fn) s.fn(s.ctx);
}
template <int N>
void msi_entry(InterruptFrame*) {
    Slot s = g_msi[N];
    if (s.fn) s.fn(s.ctx);
}
template <int... N>
struct Table {
    static constexpr InterruptHandler intx[] = {intx_entry<N>...};
    static constexpr InterruptHandler msi[] = {msi_entry<N>...};
};
using Entries = Table<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23>;

} // namespace

// The AML namespace first: its _PRT methods route the interrupts of the devices found.
int pci_host_init() {
    acpi_aml_init();
    return 256;
}

uint32_t pci_cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, int bits) {
    kern::IrqLockGuard g(g_cfg_lock);
    outl(0xCF8, cfg_addr(bus, slot, func, off));
    uint16_t data = (uint16_t)(0xCFC + (off & 3));
    return bits == 8 ? inb(data) : bits == 16 ? inw(data) : inl(0xCFC);
}

// Narrow writes use their own byte lanes: a neighbouring register may be write-1-to-clear.
void pci_cfg_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, int bits, uint32_t v) {
    kern::IrqLockGuard g(g_cfg_lock);
    outl(0xCF8, cfg_addr(bus, slot, func, off));
    uint16_t data = (uint16_t)(0xCFC + (off & 3));
    if (bits == 8) outb(data, (uint8_t)v);
    else if (bits == 16) outw(data, (uint16_t)v);
    else outl(0xCFC, v);
}

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) { return pci_cfg_read(bus, slot, func, off, 32); }

void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    pci_cfg_write(bus, slot, func, off, 32, v);
}

void pci_host_setup(uint8_t, uint8_t, uint8_t) {}   // the BIOS or UEFI firmware did it

int pci_intx_irq(uint8_t bus, uint8_t slot, uint8_t, uint8_t irq_line, uint8_t pin) {
    uint32_t gsi;
    bool level, low;
    if (acpi_pci_irq(bus, slot, pin, &gsi, &level, &low) && gsi && gsi < (uint32_t)INTX_LINES) {
        g_mode[gsi] = {true, level, low};
        return (int)gsi;
    }
    return irq_line && irq_line < 16 ? irq_line : -1;
}

bool pci_intx_attach(int irq, void (*fn)(void*), void* ctx) {
    if (irq <= 0 || irq >= INTX_LINES) return false;
    g_intx[irq].ctx = ctx;
    __atomic_store_n(&g_intx[irq].fn, fn, __ATOMIC_RELEASE);
    set_handler(VEC_PCI_BASE + irq, Entries::intx[irq]);
    if (g_mode[irq].known) ioapic_route_gsi((uint32_t)irq, (uint8_t)(VEC_PCI_BASE + irq), 0, g_mode[irq].level, g_mode[irq].active_low);
    // ISA routing honours the ACPI interrupt source overrides (level/polarity of PCI links)
    else ioapic_route_isa((uint8_t)irq, (uint8_t)(VEC_PCI_BASE + irq), 0);
    return true;
}

// MSI needs no routing information, so drivers prefer it when the device offers it.
bool pci_msi_alloc(int n, void (*fn)(void*), void* ctx, uint64_t* addr, uint32_t* data) {
    if (n < 0 || n >= MSI_VECTORS) return false;
    g_msi[n] = {fn, ctx};
    uint8_t vec = (uint8_t)(VEC_PCI_BASE + INTX_LINES + n);
    set_handler(vec, Entries::msi[n]);
    *addr = 0xFEE00000u | (g_cpus[0].apic_id & 0xFF) << 12;   // boot CPU, physical destination
    *data = vec;                                              // fixed delivery, edge
    return true;
}

int pci_msi_max() { return MSI_VECTORS; }

} // namespace arch
