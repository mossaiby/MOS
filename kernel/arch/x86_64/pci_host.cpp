// PC PCI host bridge: configuration mechanism #1, BARs assigned by the firmware, INTx on the
// I/O APIC (the ISA line from the Interrupt Line register), MSI to the boot CPU's local APIC.
#include "drivers/pci_host.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"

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
constexpr int INTX_LINES = 16;   // ISA lines 0..15  -> VEC_PCI_BASE + line
constexpr int MSI_VECTORS = 16;  // VEC_PCI_BASE + 16 + n
Slot g_intx[INTX_LINES];
Slot g_msi[MSI_VECTORS];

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
using Entries = Table<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15>;

} // namespace

int pci_host_init() { return 256; }

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    outl(0xCF8, cfg_addr(bus, slot, func, off));
    return inl(0xCFC);
}

void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    outl(0xCF8, cfg_addr(bus, slot, func, off));
    outl(0xCFC, v);
}

void pci_host_setup(uint8_t, uint8_t, uint8_t) {}   // the BIOS or UEFI firmware did it

int pci_intx_irq(uint8_t, uint8_t, uint8_t, uint8_t irq_line, uint8_t) {
    return irq_line && irq_line < INTX_LINES ? irq_line : -1;
}

bool pci_intx_attach(int irq, void (*fn)(void*), void* ctx) {
    if (irq <= 0 || irq >= INTX_LINES) return false;
    g_intx[irq].ctx = ctx;
    __atomic_store_n(&g_intx[irq].fn, fn, __ATOMIC_RELEASE);
    set_handler(VEC_PCI_BASE + irq, Entries::intx[irq]);
    // ISA routing honours the ACPI interrupt source overrides (level/polarity of PCI links)
    ioapic_route_isa((uint8_t)irq, (uint8_t)(VEC_PCI_BASE + irq), 0);
    return true;
}

// MSI needs no routing information (on ACPI machines INTx pins reach the I/O APIC through _PRT
// methods, which MOS does not evaluate), so drivers prefer it when the device offers it.
bool pci_msi_alloc(int n, void (*fn)(void*), void* ctx, uint64_t* addr, uint32_t* data) {
    if (n < 0 || n >= MSI_VECTORS) return false;
    g_msi[n] = {fn, ctx};
    uint8_t vec = (uint8_t)(VEC_PCI_BASE + 16 + n);
    set_handler(vec, Entries::msi[n]);
    *addr = 0xFEE00000u | (g_cpus[0].apic_id & 0xFF) << 12;   // boot CPU, physical destination
    *data = vec;                                              // fixed delivery, edge
    return true;
}

int pci_msi_max() { return MSI_VECTORS; }

} // namespace arch
