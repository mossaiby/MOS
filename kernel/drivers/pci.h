// PCI configuration space access and device enumeration (the host bridge: drivers/pci_host.h).
#pragma once
#include <stdint.h>

namespace dev::pci {

struct Device {
    uint8_t bus, slot, func;
    uint16_t vendor, device;
    uint8_t class_code, subclass, prog_if;
    uint8_t irq_line, irq_pin;   // Interrupt Line / Pin registers
    int16_t irq;                 // INTx interrupt number (arch), -1 if none
    uint32_t bar[6];
};

uint32_t read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v);
uint16_t read16(const Device& d, uint8_t off);
void write16(const Device& d, uint8_t off, uint16_t v);
void enumerate();                 // scans bus 0..255 once, logs devices
int count();
const Device* get(int i);
const Device* find(uint16_t vendor, uint16_t device);
const Device* find_class(uint8_t cls, uint8_t sub, uint8_t prog_if);
void enable_bus_master(const Device& d);
void set_power_d0(const Device& d);   // power-management capability: leave D1..D3hot
uint64_t bar_address(const Device& d, int i);   // memory BAR base (handles 64-bit BARs)
uint8_t read8(const Device& d, uint8_t off);
uint32_t read32(const Device& d, uint8_t off);
// Walk the capability list: offset of the first capability with this id at or after `start`
// (0 = from the beginning of the list); 0 if none.
uint8_t find_capability(const Device& d, uint8_t id, uint8_t start = 0);

// Legacy INTx interrupts, shared between devices on the same line: the handler is called for
// every interrupt on the line and must check its device's interrupt status itself.
using IrqHandler = void (*)(void* ctx);
bool register_irq(const Device& d, IrqHandler h, void* ctx);
// Message-signalled interrupt (MSI capability) instead of INTx; false if the device has none.
bool register_msi(const Device& d, IrqHandler h, void* ctx);
// MSI-X capability: one vector (table entry 0) for the whole function; false if none.
bool register_msix(const Device& d, IrqHandler h, void* ctx);
int msix_vectors(const Device& d);                                 // table size, 0 = no MSI-X
bool register_irq_msi(const Device& d, IrqHandler h, void* ctx); // MSI-X, else MSI, else INTx
int msi_count();    // message vectors in use (MSI and MSI-X)
int msix_count();   // functions using MSI-X

} // namespace dev::pci
