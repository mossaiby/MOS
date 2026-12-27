// The AML namespace on the PC (acpi_aml.cpp): it loaded, it routes the interrupts of the PCI
// devices found, and repeated method calls leak nothing.
#include "core/ktest.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "drivers/pci.h"
#include "core/log.h"

static bool under_hypervisor() {
    uint32_t a, b, c, d;
    arch::cpuid(1, 0, a, b, c, d);
    return c & (1u << 31);
}

KTEST("late", acpi_aml_pci_routing) {
    if (!arch::acpi_aml_ready()) {
        KEXPECT(!under_hypervisor());   // QEMU always has a DSDT
        kern::kprintf("  no AML namespace: skipped\n");
        return true;
    }
    int routed = 0;
    for (int i = 0; i < dev::pci::count(); i++) {
        const dev::pci::Device* d = dev::pci::get(i);
        if (!d->irq_pin) continue;
        uint32_t gsi;
        bool level, low;
        bool ok = arch::acpi_pci_irq(d->bus, d->slot, d->irq_pin, &gsi, &level, &low);
        if (!ok) continue;
        KEXPECT(level);                 // PCI interrupts are level-triggered
        if (gsi < 24) KEXPECT(d->irq == (int)gsi);
        routed++;
    }
    kern::kprintf("  %d PCI function(s) routed through _PRT\n", routed);
    KEXPECT(routed > 0);
    uint8_t ta, tb;
    KEXPECT(arch::acpi_s5_type(&ta, &tb));
    char why[96];
    bool ok = arch::acpi_aml_selftest(why, sizeof why);
    if (!ok) kern::kprintf("  %s\n", why);
    KEXPECT(ok);
    return true;
}
