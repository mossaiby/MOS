// The PCI host bridge: what drivers/pci.cpp needs from the architecture. Each architecture
// implements it (arch/<arch>/pci_host.cpp):
//   x86_64:  configuration mechanism #1 (ports 0xCF8/0xCFC), firmware-assigned BARs, INTx
//            through the I/O APIC (GSIs from the ACPI _PRT, else ISA lines), MSI to the local APIC
//   aarch64: ECAM ("pci-host-ecam-generic" in the device tree), BARs assigned from the host's
//            "ranges" windows, INTx through "interrupt-map" to GIC SPIs, MSI through a GICv2m frame
#pragma once
#include <stdint.h>

namespace arch {

// Find the configuration space; returns how many buses to scan from bus 0 (0: no PCI). A PC
// scans all 256 (the firmware numbered the bridges); firmware-less hosts scan the root bus.
int pci_host_init();
uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v);
// Called for every function found, before its BARs are read: firmware-less hosts assign the
// BARs and enable decoding here.
void pci_host_setup(uint8_t bus, uint8_t slot, uint8_t func);
// The interrupt number of a function's INTx pin (1..4): on a PC the GSI the ACPI namespace
// gives, else its Interrupt Line register; -1 if it is not routed.
int pci_intx_irq(uint8_t bus, uint8_t slot, uint8_t func, uint8_t irq_line, uint8_t pin);
// Install the handler of an INTx interrupt (one per interrupt: drivers/pci.cpp chains the
// devices sharing it) and unmask it. Level-triggered.
bool pci_intx_attach(int irq, void (*fn)(void* ctx), void* ctx);
// MSI message n (0-based, at most pci_msi_max()): the address/data pair a device writes to
// raise it; installs the handler. False if the host has no MSI.
bool pci_msi_alloc(int n, void (*fn)(void* ctx), void* ctx, uint64_t* addr, uint32_t* data);
int pci_msi_max();

} // namespace arch
