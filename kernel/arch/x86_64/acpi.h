// ACPI: the static tables (RSDP -> RSDT/XSDT -> MADT, FADT) and, in acpi_aml.cpp, the AML
// namespace (kernel/acpi): PCI interrupt routing, general-purpose events, the sleep types.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace arch {

constexpr int MAX_CPUS = 64; // one bit each in sched::Thread::affinity

struct IsoOverride {
    uint8_t source;  // ISA IRQ
    uint32_t gsi;
    uint16_t flags;  // MPS INTI flags (polarity bits 0-1, trigger bits 2-3)
};

struct AcpiInfo {
    bool found;
    uint64_t lapic_phys;
    int cpu_count;
    uint32_t cpu_apic_ids[MAX_CPUS];
    uint64_t ioapic_phys;
    uint32_t ioapic_gsi_base;
    int iso_count;
    IsoOverride iso[16];
    uint64_t fadt_phys;
    uint16_t pm_timer_port;   // ACPI PM timer (3.579545 MHz), 0 if absent
    bool pm_timer_32bit;
    bool has_8042;            // FADT IAPC_BOOT_ARCH (ACPI 2+); true when unknown
    int ioapic_count;
};

extern AcpiInfo g_acpi;
void acpi_init();
// Look up a table by signature ("APIC", "FACP", "MCFG"...). Returns direct-mapped pointer.
void* acpi_find_table(const char sig[4]);
// The n-th table (0-based) with this signature (there are often several SSDTs).
void* acpi_find_table_n(const char sig[4], int n);
// ACPI power-off via the PM1a control register (S5). Best effort; QEMU supports it.
void acpi_poweroff();
// Reset the machine: FADT reset register, then the 8042, then port 0xCF9, then a triple fault.
[[noreturn]] void acpi_reboot();
// Enable the power button (an SCI): switches to ACPI mode where the firmware has not (only
// under a hypervisor: on real hardware MOS leaves legacy mode alone) and calls `on_press`
// from a kernel thread when the button is pressed. Returns false if unavailable.
bool acpi_power_button_init(void (*on_press)());

// ---- the AML namespace (acpi_aml.cpp)
// Loads the DSDT and SSDTs, selects the I/O APIC interrupt model (\_PIC(1)) and runs the
// devices' _INI methods. Once; false if there are no tables.
bool acpi_aml_init();
bool acpi_aml_ready();
// The interrupt of PCI function's pin (1 = INTA) from the _PRT methods (behind bridges without
// one, the pin is swizzled to the bridge's own). False if the firmware does not say.
bool acpi_pci_irq(uint8_t bus, uint8_t dev, uint8_t pin, uint32_t* gsi, bool* level, bool* active_low);
// SLP_TYPa/b of S5 from \_S5; false without the namespace.
bool acpi_s5_type(uint8_t* typa, uint8_t* typb);
// Called when a method notifies the power button device (PNP0C0C) with 0x80.
void acpi_set_button_handler(void (*fn)());
// Enables the general-purpose events that have a \_GPE._Lxx or _Exx method (every other one
// is disabled); returns how many. From the power button setup, after the switch to ACPI mode.
int acpi_gpe_init(uint16_t gpe0_blk, int blk_len);
// From the SCI handler: hands the events that fired to the event thread. True if any did.
bool acpi_gpe_sci();
// A kernel test: routing every root-bus slot repeatedly must not leak objects.
bool acpi_aml_selftest(char* why, size_t len);

// PCI configuration space through mechanism #1 (pci_host.cpp), 8, 16 or 32 bits at `off`.
uint32_t pci_cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, int bits);
void pci_cfg_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, int bits, uint32_t v);

} // namespace arch
